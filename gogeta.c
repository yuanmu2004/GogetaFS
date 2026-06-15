/*
 * Deduplication metadata table.
 *
 * Copyright (c) 2020-2023 Jiansheng Qiu <jianshengqiu.cs@gmail.com>
 *
 * This file is licensed under the terms of the GNU General Public
 * License version 2. This program is licensed "as is" without any
 * warranty of any kind, whether express or implied.
 */

#include <linux/atomic.h>
#include <linux/rhashtable.h>
#include <linux/string.h>

#include "f2fs.h"
#include "fingerprint.h"
#include "gogeta.h"
#include "node.h"
#include "segment.h"

#define TRUST_DEGREE_BITS           3
#define HINT_TRUST_DEGREE_THRESHOLD (1 << (TRUST_DEGREE_BITS - 1))
#define TRUST_DEGREE_MASK           ((1 << TRUST_DEGREE_BITS) - 1)
#define HINT_ADDR_MASK              (~TRUST_DEGREE_MASK)
#define TRUST_DEGREE_MAX            ((1 << TRUST_DEGREE_BITS) - 1)
#define TRUST_DEGREE_MIN            0

DEFINE_PER_CPU(uint8_t, stream_trust_degree_per_cpu);
DEFINE_PER_CPU(struct gogeta_rht_entry *, last_accessed_fpentry_per_cpu);

DECLARE_PER_CPU(uint8_t, stream_trust_degree_per_cpu);
DECLARE_PER_CPU(struct gogeta_rht_entry *, last_accessed_fpentry_per_cpu);

static void __gogeta_init_hint_stream_per_cpu(struct super_block *sb, int cpu)
{
    per_cpu(stream_trust_degree_per_cpu, cpu) = HINT_TRUST_DEGREE_THRESHOLD;
    per_cpu(last_accessed_fpentry_per_cpu, cpu) = NULL;
}

void gogeta_init_hint_stream(struct super_block *sb)
{
    int cpu;
    for_each_possible_cpu(cpu)
        __gogeta_init_hint_stream_per_cpu(sb, cpu);
}

static inline bool hint_trustable(uint8_t trust_degree)
{
    return trust_degree >= HINT_TRUST_DEGREE_THRESHOLD;
}

static inline unsigned long ceil_log_2(unsigned long x)
{
    unsigned long i = 0;
    while ((1UL << i) < x)
        ++i;
    return i;
}

static inline struct gogeta_rht_entry *rht_entry_alloc(
    struct gogeta_meta *meta)
{
    struct gogeta_rht_entry *entry = kmem_cache_zalloc(meta->rht_entry_cache, GFP_ATOMIC);
    return entry;
}

static void gogeta_rht_entry_free(void *entry, void *arg)
{
    struct kmem_cache *c = (struct kmem_cache *)arg;
    kmem_cache_free(c, entry);
}

static inline struct gogeta_revmap_entry *revmap_entry_alloc(struct gogeta_meta *meta)
{
    return kmem_cache_alloc(meta->revmap_entry_cache, GFP_ATOMIC);
}

static void gogeta_revmap_entry_free(struct gogeta_meta *meta, void *entry)
{
    kmem_cache_free(meta->revmap_entry_cache, entry);
}

static void gogeta_rht_and_rev_entry_free(void *entry, void *arg)
{
    struct gogeta_rht_entry *rht_entry = (struct gogeta_rht_entry *)entry;
    struct gogeta_meta *meta = (struct gogeta_meta *)arg;
    struct kmem_cache *c = (struct kmem_cache *)meta->rht_entry_cache;
    struct gogeta_revmap_entry *rev_entry;

    rev_entry = xa_load(&meta->revmap, rht_entry->blocknr);
    if (rev_entry) {
        gogeta_revmap_entry_free(meta, rev_entry);
    }
    kmem_cache_free(c, entry);
}

static u32 gogeta_rht_entry_key_hashfn(const void *data, u32 len, u32 seed)
{
    struct gogeta_fp *fp = (struct gogeta_fp *)data;
    return fp->index;
}

static u32 gogeta_rht_entry_hashfn(const void *data, u32 len, u32 seed)
{
    struct gogeta_rht_entry *entry = (struct gogeta_rht_entry *)data;
    return entry->fp.index;
}

static int gogeta_rht_key_entry_cmp(struct rhashtable_compare_arg *arg,
                                    const void *obj)
{
    const struct gogeta_fp *fp = (const struct gogeta_fp *)arg->key;
    struct gogeta_rht_entry *entry = (struct gogeta_rht_entry *)obj;
    return fp->value != entry->fp.value;
}

const struct rhashtable_params gogeta_rht_params = {
    .key_len = sizeof(struct gogeta_fp),
    .head_offset = offsetof(struct gogeta_rht_entry, node),
    .automatic_shrinking = true,
    .hashfn = gogeta_rht_entry_key_hashfn,
    .obj_hashfn = gogeta_rht_entry_hashfn,
    .obj_cmpfn = gogeta_rht_key_entry_cmp,
};

static void gogeta_defer_rht_entry_free(struct gogeta_meta *meta,
                                        struct gogeta_rht_entry *entry)
{
    (void)meta;
    (void)entry;

    /*
     * LightDedup keeps rht_entry pointers in per-CPU hint state without holder
     * accounting. Removing an entry from the rhashtable prevents new lookups;
     * refcount==0 makes stale hints reject it. Freeing here would risk a
     * use-after-free until the hint path grows real holder/RCU lifetime rules.
     */
}

static int update_fp2p_refcount(struct gogeta_meta *meta,
                                struct gogeta_rht_entry *rht_entry,
                                u64 refcount);

// nelem_hint: If 0 then use default
// entry_allocator is left for the caller to initialize
int gogeta_meta_alloc(struct gogeta_meta *meta,
                      struct super_block *sb, size_t nelem_hint)
{
    int ret;

    meta->sb = sb;
    meta->cpus = num_online_cpus();
    ret = rhashtable_init(&meta->rht, &gogeta_rht_params);
    if (ret < 0)
        goto err_out1;

    meta->rht_entry_cache = kmem_cache_create("rht_entry_cache",
                                              sizeof(struct gogeta_rht_entry), 0, 0, NULL);
    if (meta->rht_entry_cache == NULL) {
        ret = -ENOMEM;
        goto err_out2;
    }

    xa_init(&meta->revmap);
    meta->revmap_entry_cache = kmem_cache_create("revmap_entry_cache",
                                                 sizeof(struct gogeta_revmap_entry), 0, 0, NULL);
    if (meta->revmap_entry_cache == NULL) {
        ret = -ENOMEM;
        goto err_out3;
    }
    atomic64_set(&meta->thread_num, 0);

    ret = xatable_init(&meta->map_blocknr_to_pentry, ceil_log_2(meta->cpus) + 1);
    if (ret < 0)
        goto err_out4;

    meta->fp_store = filp_open("/mnt/nvme0n1/smartmeta", O_CREAT | O_RDWR | O_SYNC, 0644);
    if (IS_ERR(meta->fp_store)) {
        ret = PTR_ERR(meta->fp_store);
        goto err_out5;
    }

    return 0;

err_out5:
    xatable_destroy(&meta->map_blocknr_to_pentry);
err_out4:
    kmem_cache_destroy(meta->revmap_entry_cache);
err_out3:
    kmem_cache_destroy(meta->rht_entry_cache);
err_out2:
    rhashtable_free_and_destroy(&meta->rht, gogeta_rht_entry_free,
                                meta->rht_entry_cache);
err_out1:
    return ret;
}

int gogeta_meta_init(struct gogeta_meta *meta, struct super_block *sb)
{
    int ret;

    ret = gogeta_meta_alloc(meta, sb, 0);
    if (ret < 0)
        return ret;

    gogeta_init_hint_stream(sb);

    return 0;
}

// Free everything except entry_allocator
void gogeta_meta_free(struct gogeta_meta *meta)
{
    rhashtable_free_and_destroy(&meta->rht,
                                gogeta_rht_and_rev_entry_free, meta);
    kmem_cache_destroy(meta->rht_entry_cache);
    kmem_cache_destroy(meta->revmap_entry_cache);

    xa_destroy(&meta->revmap);
    xatable_destroy(&meta->map_blocknr_to_pentry);

    filp_close(meta->fp_store, NULL);
}

void gogeta_init_entry(struct gogeta_rht_entry *pentry, struct gogeta_fp fp, unsigned long blocknr, unsigned long f_ofs)
{
    pentry->fp = fp;
    pentry->blocknr = cpu_to_le64(blocknr);
    atomic64_set(&pentry->next_hint,
                 cpu_to_le64(HINT_TRUST_DEGREE_THRESHOLD));
    pentry->f_ofs = f_ofs;
}

static bool gogeta_rebuild_entry_empty(block_t blocknr)
{
    return blocknr == NULL_ADDR || blocknr == NEW_ADDR;
}

static int gogeta_rebuild_upsert_block(struct f2fs_sb_info *sbi,
                                       block_t blocknr, struct gogeta_fp fp,
                                       unsigned long f_ofs)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_rht_entry *rht_entry, *existing_rht;
    struct gogeta_revmap_entry *rev_entry, *old_rev;
    void *old_slot;
    s64 refcount;
    int ret;

    rht_entry = xatable_load(&meta->map_blocknr_to_pentry, blocknr);
    if (rht_entry) {
        if (rht_entry->fp.value != fp.value) {
            f2fs_warn(sbi,
                      "GogetaFS rebuild: block %u has conflicting fp %llx/%llx",
                      blocknr, rht_entry->fp.value, fp.value);
            return -EFSCORRUPTED;
        }
        refcount = atomic64_add_return(1, &rht_entry->refcount);
        return update_fp2p_refcount(meta, rht_entry, refcount);
    }

    existing_rht = rhashtable_lookup(&meta->rht, &fp, gogeta_rht_params);
    if (existing_rht) {
        gogeta_dbg(sbi,
                   "GogetaFS rebuild: skip non-canonical fp %llx block %u canonical %llu",
                   fp.value, blocknr,
                   (unsigned long long)le64_to_cpu(existing_rht->blocknr));
        return 0;
    }

    rht_entry = rht_entry_alloc(meta);
    if (!rht_entry)
        return -ENOMEM;

    rev_entry = revmap_entry_alloc(meta);
    if (!rev_entry) {
        gogeta_rht_entry_free(rht_entry, meta->rht_entry_cache);
        return -ENOMEM;
    }

    gogeta_init_entry(rht_entry, fp, blocknr, f_ofs);
    rev_entry->blocknr = blocknr;
    rev_entry->fp = fp;

    old_slot = xatable_cmpxchg(&meta->map_blocknr_to_pentry, blocknr, NULL,
                               rht_entry, GFP_NOFS);
    if (xa_is_err(old_slot)) {
        ret = xa_err(old_slot);
        goto free_entries;
    }
    if (old_slot) {
        gogeta_rht_entry_free(rht_entry, meta->rht_entry_cache);
        rht_entry = old_slot;
        gogeta_revmap_entry_free(meta, rev_entry);
        if (rht_entry->fp.value != fp.value)
            return -EFSCORRUPTED;
        refcount = atomic64_add_return(1, &rht_entry->refcount);
        return update_fp2p_refcount(meta, rht_entry, refcount);
    }

    old_rev = xa_store(&meta->revmap, blocknr, rev_entry, GFP_NOFS);
    if (xa_is_err(old_rev)) {
        ret = xa_err(old_rev);
        xatable_erase(&meta->map_blocknr_to_pentry, blocknr);
        goto free_entries;
    }
    if (old_rev) {
        xa_store(&meta->revmap, blocknr, old_rev, GFP_NOFS);
        xatable_erase(&meta->map_blocknr_to_pentry, blocknr);
        ret = -EEXIST;
        goto free_entries;
    }

    ret = rhashtable_lookup_insert_key(&meta->rht, &fp, &rht_entry->node,
                                       gogeta_rht_params);
    if (ret) {
        xa_erase(&meta->revmap, blocknr);
        xatable_erase(&meta->map_blocknr_to_pentry, blocknr);
        goto free_entries;
    }

    refcount = atomic64_add_return(1, &rht_entry->refcount);
    ret = update_fp2p_refcount(meta, rht_entry, refcount);
    if (ret)
        return ret;
    return 0;

free_entries:
    gogeta_revmap_entry_free(meta, rev_entry);
    gogeta_rht_entry_free(rht_entry, meta->rht_entry_cache);
    return ret;
}

static bool gogeta_rebuild_is_direct_node(unsigned int nofs)
{
    unsigned int ind1_parent = 3;
    unsigned int ind2_parent = 4 + NIDS_PER_BLOCK;
    unsigned int dind_parent = 5 + 2 * NIDS_PER_BLOCK;
    unsigned int dind_indirect_base = dind_parent + 1;

    if (nofs == 0)
        return true;
    if (nofs == ind1_parent || nofs == ind2_parent ||
        nofs == dind_parent)
        return false;
    if (nofs >= dind_indirect_base &&
        (nofs - dind_indirect_base) % (NIDS_PER_BLOCK + 1) == 0)
        return false;
    return true;
}

static int gogeta_raw_inline_xattr_addrs(struct f2fs_inode *raw_inode)
{
    if (!(raw_inode->i_inline & F2FS_INLINE_XATTR))
        return 0;
    if (raw_inode->i_inline & F2FS_EXTRA_ATTR)
        return le16_to_cpu(raw_inode->i_inline_xattr_size);
    return DEFAULT_INLINE_XATTR_ADDRS;
}

static int gogeta_rebuild_cache_inode_mode(struct xarray *inode_modes,
                                           nid_t ino, umode_t mode)
{
    void *old;

    old = xa_store(inode_modes, ino,
                   xa_mk_value((unsigned long)mode + 1), GFP_NOFS);
    if (xa_is_err(old))
        return xa_err(old);
    return 0;
}

static int gogeta_rebuild_get_inode_mode(struct f2fs_sb_info *sbi,
                                         struct xarray *inode_modes,
                                         nid_t ino, umode_t *mode)
{
    struct page *inode_page;
    struct f2fs_node *raw_node;
    void *slot;
    int ret;

    slot = xa_load(inode_modes, ino);
    if (slot) {
        *mode = (umode_t)(xa_to_value(slot) - 1);
        return 0;
    }

    inode_page = f2fs_get_node_page(sbi, ino);
    if (IS_ERR(inode_page))
        return PTR_ERR(inode_page);

    raw_node = F2FS_NODE(inode_page);
    if (!RAW_IS_INODE(raw_node)) {
        f2fs_put_page(inode_page, 1);
        return -EFSCORRUPTED;
    }

    *mode = le16_to_cpu(raw_node->i.i_mode);
    ret = gogeta_rebuild_cache_inode_mode(inode_modes, ino, *mode);
    f2fs_put_page(inode_page, 1);
    return ret;
}

static int gogeta_calc_block_fp(struct f2fs_sb_info *sbi, block_t blocknr,
                                struct gogeta_fp *fp, unsigned long *f_ofs)
{
    struct buffer_head *bh;

    bh = sb_bread(sbi->sb, blocknr);
    if (!bh)
        return -EIO;

    gogeta_fp_calc(bh->b_data, fp, f_ofs);
    brelse(bh);
    return 0;
}

static int gogeta_rebuild_node_page(struct f2fs_sb_info *sbi,
                                    struct page *node_page,
                                    struct xarray *inode_modes)
{
    struct f2fs_node *raw_node = F2FS_NODE(node_page);
    struct f2fs_entry *addr_array = blkaddr_in_node(raw_node);
    bool is_inode = RAW_IS_INODE(raw_node);
    unsigned int nofs = ofs_of_node(node_page);
    umode_t mode;
    int base = is_inode ? offset_in_addr(&raw_node->i) : 0;
    int end = is_inode ? DEF_ADDRS_PER_INODE -
              gogeta_raw_inline_xattr_addrs(&raw_node->i) :
              DEF_ADDRS_PER_BLOCK;
    int i;
    int ret;

    if (!gogeta_rebuild_is_direct_node(nofs))
        return 0;
    if (is_inode) {
        mode = le16_to_cpu(raw_node->i.i_mode);
        ret = gogeta_rebuild_cache_inode_mode(inode_modes,
                                              nid_of_node(node_page), mode);
        if (ret)
            return ret;
        if (raw_node->i.i_inline & (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY))
            return 0;
    } else {
        ret = gogeta_rebuild_get_inode_mode(sbi, inode_modes,
                                            ino_of_node(node_page), &mode);
        if (ret)
            return ret;
    }
    if (!S_ISREG(mode))
        return 0;

    if (base > end)
        return -EFSCORRUPTED;

    for (i = base; i < end; i++) {
        block_t blocknr = le32_to_cpu(addr_array[i].blocknr);
        struct gogeta_fp fp;
        unsigned long f_ofs;

        if (gogeta_rebuild_entry_empty(blocknr))
            continue;
        if (!__is_valid_data_blkaddr(blocknr) ||
            !f2fs_is_valid_blkaddr(sbi, blocknr, DATA_GENERIC_ENHANCE)) {
            f2fs_warn(sbi,
                      "GogetaFS rebuild: invalid data block nid=%u off=%d block=%u",
                      nid_of_node(node_page), i - base, blocknr);
            return -EFSCORRUPTED;
        }

        ret = gogeta_calc_block_fp(sbi, blocknr, &fp, &f_ofs);
        if (ret)
            return ret;

        ret = gogeta_rebuild_upsert_block(sbi, blocknr, fp, f_ofs);
        if (ret)
            return ret;
    }

    return 0;
}

int gogeta_rebuild_meta(struct f2fs_sb_info *sbi)
{
    struct f2fs_nm_info *nm_i = NM_I(sbi);
    struct xarray inode_modes;
    nid_t nid;
    unsigned long restored = 0;
    int ret;

    xa_init(&inode_modes);

    for (nid = F2FS_ROOT_INO(sbi); nid < nm_i->max_nid; nid++) {
        struct node_info ni;
        struct page *page;

        ret = f2fs_get_node_info(sbi, nid, &ni);
        if (ret)
            return ret;
        if (ni.blk_addr == NULL_ADDR || ni.blk_addr == NEW_ADDR)
            continue;

        page = f2fs_get_node_page(sbi, nid);
        if (IS_ERR(page)) {
            ret = PTR_ERR(page);
            if (ret == -ENOENT)
                continue;
            return ret;
        }

        ret = gogeta_rebuild_node_page(sbi, page, &inode_modes);
        f2fs_put_page(page, 1);
        if (ret) {
            xa_destroy(&inode_modes);
            return ret;
        }
        restored++;
        cond_resched();
    }

    xa_destroy(&inode_modes);
    gogeta_dbg(sbi, "GogetaFS rebuild: scanned %lu node pages", restored);
    return 0;
}

bool gogeta_block_owned(struct f2fs_sb_info *sbi, block_t blkaddr)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;

    if (blkaddr == NULL_ADDR || blkaddr == NEW_ADDR)
        return false;
    if (GET_SEGNO(sbi, blkaddr) == NULL_SEGNO)
        return false;

    return xa_load(&meta->revmap, blkaddr) != NULL;
}

int gogeta_put_block(struct f2fs_sb_info *sbi, block_t blkaddr)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_fp fp;
    s64 refcount;
    int ret;

    if (blkaddr == NULL_ADDR || blkaddr == NEW_ADDR)
        return 0;
    if (GET_SEGNO(sbi, blkaddr) == NULL_SEGNO)
        return 0;

    xa_lock(&meta->revmap);
    rev_entry = xa_load(&meta->revmap, blkaddr);
    if (rev_entry)
        fp = rev_entry->fp;
    xa_unlock(&meta->revmap);

    if (!rev_entry) {
        f2fs_invalidate_blocks(sbi, blkaddr);
        return 0;
    }

    rht_entry = rhashtable_lookup(&meta->rht, &fp, gogeta_rht_params);
    if (!rht_entry) {
        f2fs_warn(sbi, "GogetaFS: missing fp entry for block %u", blkaddr);
        return -EFSCORRUPTED;
    }

    refcount = atomic64_add_return(-1, &rht_entry->refcount);
    BUG_ON(refcount < 0);

    ret = update_fp2p_refcount(meta, rht_entry, refcount);
    if (ret < 0)
        return ret;

    if (refcount != 0)
        return 0;

    ret = rhashtable_remove_fast(&meta->rht, &rht_entry->node,
                                 gogeta_rht_params);
    if (ret < 0)
        return ret;

    xa_lock(&meta->revmap);
    rev_entry = __xa_erase(&meta->revmap, blkaddr);
    xa_unlock(&meta->revmap);
    if (rev_entry)
        gogeta_revmap_entry_free(meta, rev_entry);

    gogeta_defer_rht_entry_free(meta, rht_entry);
    f2fs_invalidate_blocks(sbi, blkaddr);
    return 0;
}

int gogeta_release_old_block(struct inode *inode, block_t old_blkaddr)
{
    struct f2fs_sb_info *sbi = F2FS_I_SB(inode);

    if (old_blkaddr == NULL_ADDR || old_blkaddr == NEW_ADDR)
        return 0;
    if (GET_SEGNO(sbi, old_blkaddr) == NULL_SEGNO)
        return 0;

    if (!S_ISREG(inode->i_mode)) {
        f2fs_invalidate_blocks(sbi, old_blkaddr);
        return 0;
    }

    return gogeta_put_block(sbi, old_blkaddr);
}

int gogeta_gc_prepare_move(struct f2fs_sb_info *sbi, block_t old_blkaddr,
                           struct gogeta_fp *fp)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_fp found_fp;
    block_t rht_blkaddr;
    s64 refcount;

    if (old_blkaddr == NULL_ADDR || old_blkaddr == NEW_ADDR)
        return -ENOENT;
    if (GET_SEGNO(sbi, old_blkaddr) == NULL_SEGNO)
        return -ENOENT;

    xa_lock(&meta->revmap);
    rev_entry = xa_load(&meta->revmap, old_blkaddr);
    if (rev_entry)
        found_fp = rev_entry->fp;
    xa_unlock(&meta->revmap);

    if (!rev_entry)
        return -ENOENT;

    rht_entry = rhashtable_lookup(&meta->rht, &found_fp, gogeta_rht_params);
    if (!rht_entry) {
        f2fs_warn(sbi, "GogetaFS GC: missing fp entry for block %u",
                  old_blkaddr);
        return -EFSCORRUPTED;
    }

    rht_blkaddr = le64_to_cpu(rht_entry->blocknr);
    if (rht_blkaddr != old_blkaddr) {
        f2fs_warn(sbi,
                  "GogetaFS GC: revmap/rht mismatch old=%u rht=%u fp=%llx",
                  old_blkaddr, rht_blkaddr, found_fp.value);
        return -EFSCORRUPTED;
    }

    refcount = atomic64_read(&rht_entry->refcount);
    if (refcount != 1)
        return -EAGAIN;

    *fp = found_fp;
    return 0;
}

int gogeta_gc_commit_move(struct f2fs_sb_info *sbi, block_t old_blkaddr,
                          block_t new_blkaddr, struct gogeta_fp fp)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_rht_entry *rht_entry;
    void *old_slot;
    void *erased;
    block_t rht_blkaddr;
    s64 refcount;
    int ret;

    if (old_blkaddr == new_blkaddr)
        return -EAGAIN;

    xa_lock(&meta->revmap);
    rev_entry = xa_load(&meta->revmap, old_blkaddr);
    xa_unlock(&meta->revmap);
    if (!rev_entry)
        return -ENOENT;
    if (rev_entry->fp.value != fp.value)
        return -EFSCORRUPTED;

    rht_entry = rhashtable_lookup(&meta->rht, &fp, gogeta_rht_params);
    if (!rht_entry)
        return -EFSCORRUPTED;

    rht_blkaddr = le64_to_cpu(rht_entry->blocknr);
    if (rht_blkaddr != old_blkaddr)
        return -EFSCORRUPTED;

    refcount = atomic64_read(&rht_entry->refcount);
    if (refcount != 1)
        return -EAGAIN;

    old_slot = xa_store(&meta->revmap, new_blkaddr, rev_entry, GFP_ATOMIC);
    if (xa_is_err(old_slot))
        return xa_err(old_slot);
    if (old_slot) {
        xa_store(&meta->revmap, new_blkaddr, old_slot, GFP_ATOMIC);
        return -EEXIST;
    }

    erased = xa_erase(&meta->revmap, old_blkaddr);
    if (erased != rev_entry) {
        xa_erase(&meta->revmap, new_blkaddr);
        if (erased)
            xa_store(&meta->revmap, old_blkaddr, erased, GFP_ATOMIC);
        else
            xa_store(&meta->revmap, old_blkaddr, rev_entry, GFP_ATOMIC);
        return -EFSCORRUPTED;
    }

    rev_entry->blocknr = new_blkaddr;
    rht_entry->blocknr = cpu_to_le64(new_blkaddr);

    ret = update_fp2p_refcount(meta, rht_entry, refcount);
    if (ret)
        return ret;
    return 0;
}

static void __gogeta_alloc_and_write(struct dnode_of_data *dn, struct f2fs_io_info *fio)
{
    struct f2fs_summary sum;
    struct page *page = fio->page;
    bool skip_old_release = fio->gogeta_skip_old_blkaddr_release;

    set_page_writeback(page);
    ClearPageError(page);

    set_summary(&sum, dn->nid, dn->ofs_in_node, fio->version);
    fio->gogeta_skip_old_blkaddr_release = true;
    do_write_page(&sum, fio);
    fio->gogeta_skip_old_blkaddr_release = skip_old_release;

    // do not drop page too early
    sb_breadahead(fio->sbi->sb, fio->new_blkaddr);
}

static int write_fp2p(struct gogeta_meta *meta,
                      struct gogeta_rht_entry *rht_entry, u64 refcount)
{
    char buf[sizeof(struct fp_entry)];
    struct fp_entry *fp_entry;
    ssize_t ret = 0;
    loff_t pos = rht_entry->f_ofs;

    fp_entry = (struct fp_entry *)buf;
    fp_entry->fp = rht_entry->fp;
    fp_entry->blocknr = rht_entry->blocknr;
    fp_entry->refcount = refcount;

    ret = kernel_write(meta->fp_store, buf, sizeof(struct fp_entry), &pos);
    if (ret < 0) {
        return ret;
    }
    if (ret != sizeof(struct fp_entry))
        return -EIO;

    return 0;
}

static int new_fp2p(struct gogeta_meta *meta, struct gogeta_rht_entry *rht_entry)
{
    return write_fp2p(meta, rht_entry, 1);
}

static int update_fp2p_refcount(struct gogeta_meta *meta,
                                struct gogeta_rht_entry *rht_entry,
                                u64 refcount)
{
    return write_fp2p(meta, rht_entry, refcount);
}

static int __gogeta_handle_new_block(struct dnode_of_data *dn, struct f2fs_io_info *fio, struct gogeta_fp fp, unsigned long f_ofs)
{
    struct gogeta_meta *meta = &fio->sbi->gogeta_meta;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_revmap_entry *rev_entry;
    int64_t refcount;
    unsigned long blocknr;
    int ret;

    rht_entry = rht_entry_alloc(meta);
    if (rht_entry == NULL) {
        ret = -ENOMEM;
        goto fail0;
    }

    rev_entry = revmap_entry_alloc(meta);
    if (rev_entry == NULL) {
        ret = -ENOMEM;
        goto fail1;
    }

    __gogeta_alloc_and_write(dn, fio);

    blocknr = fio->new_blkaddr;

    gogeta_init_entry(rht_entry, fp, blocknr, f_ofs);

    rev_entry->blocknr = blocknr;
    rev_entry->fp = fp;

    // insert revmap unless the entry is inserted into rhashtable
    xa_store(&meta->revmap, blocknr, rev_entry, GFP_ATOMIC);

    ret = rhashtable_lookup_insert_key(&meta->rht, &fp, &rht_entry->node,
                                       gogeta_rht_params);
    if (ret < 0) {
        printk("Block %lu with fp %llx fail to insert into rhashtable "
               "with error code %d\n",
               blocknr, fp.value, ret);
        xa_erase(&meta->revmap, rev_entry->blocknr);
        goto fail2;
    }

    ret = new_fp2p(meta, rht_entry);
    if (ret < 0) {
        rhashtable_remove_fast(&meta->rht, &rht_entry->node,
                               gogeta_rht_params);
        xa_erase(&meta->revmap, rev_entry->blocknr);
        goto fail2;
    }

    refcount = atomic64_cmpxchg(&rht_entry->refcount, 0, 1);
    BUG_ON(refcount != 0);

    return 0;

fail2:
    gogeta_revmap_entry_free(meta, rev_entry);
fail1:
    gogeta_rht_entry_free(rht_entry, meta->rht_entry_cache);
fail0:
    return ret;
}

int gogeta_dedup_one_page(struct dnode_of_data *dn, struct f2fs_io_info *fio)
{
    struct f2fs_sb_info *sbi = fio->sbi;
    struct super_block *sb = sbi->sb;
    struct inode *inode = fio->page->mapping->host;
    struct rhashtable *rht = &sbi->gogeta_meta.rht;
    struct gogeta_rht_entry *rht_entry;
    void *kaddr;
    struct gogeta_fp fp;
    unsigned long blocknr, f_ofs;
    struct buffer_head *bh;
    int ret;

    /* wait for GCed page writeback via META_MAPPING */
    f2fs_wait_on_block_writeback(inode, fio->old_blkaddr);

    // calc fp
    kaddr = kmap_atomic(fio->page);
    if (!kaddr)
        return -ENOMEM;
    gogeta_fp_calc(kaddr, &fp, &f_ofs);
    kunmap_atomic(kaddr);

    dn->fp = fp;

retry:
    rcu_read_lock();
    rht_entry = rhashtable_lookup(rht, &fp, gogeta_rht_params);
    if (rht_entry == NULL) {
        rcu_read_unlock();
        fio->duplicated = false;
        ret = __gogeta_handle_new_block(dn, fio, fp, f_ofs);
        if (ret == -EEXIST)
            goto retry;
        return 0;
    }

    blocknr = rht_entry->blocknr;

    BUG_ON(blocknr == 0);
    BUG_ON(sb->s_blocksize != PAGE_SIZE);

    // content cmp
    bh = sb_bread(sb, blocknr);
    if (!bh) {
        f2fs_err(sbi, "fail to read block %lu\n", blocknr);
        rcu_read_unlock();
        return -EIO;
    }
    kaddr = kmap_atomic(fio->page);
    if (!memcmp(bh->b_data, kaddr, sb->s_blocksize)) {
        // f2fs_debug(sbi, "%s: duplicated\n", __func__);
        // the same
        fio->new_blkaddr = blocknr;
        fio->duplicated = true;
    } else {
        // f2fs_debug(sbi, "%s: collision\n", __func__);
        // different
        fio->duplicated = false;
    }
    kunmap_atomic(kaddr);
    brelse(bh);

    // refcount
    if (fio->duplicated) {
        if (!atomic64_fetch_add_unless(&rht_entry->refcount, 1, 0)) {
            rcu_read_unlock();
            return -ENOENT;
        }
        ret = update_fp2p_refcount(&sbi->gogeta_meta, rht_entry,
                                   atomic64_read(&rht_entry->refcount));
        if (ret < 0) {
            atomic64_add_return(-1, &rht_entry->refcount);
            rcu_read_unlock();
            return ret;
        }
        fio->last_accessed = rht_entry;
    } else {
        __gogeta_alloc_and_write(dn, fio);
        fio->last_accessed = NULL;
    }

    rcu_read_unlock();
    return 0;
}

static inline void incr_stream_trust_degree(struct f2fs_io_info *fio)
{
    if (fio->stream_trust_degree < TRUST_DEGREE_MAX)
        fio->stream_trust_degree += 1;
}

static inline void decr_stream_trust_degree(struct f2fs_io_info *fio)
{
    if (fio->stream_trust_degree < TRUST_DEGREE_MIN + 2)
        fio->stream_trust_degree = TRUST_DEGREE_MIN;
    else
        fio->stream_trust_degree -= 2;
}

static u64 __update_hint(struct gogeta_meta *meta, atomic64_t *next_hint, u64 old_hint, u64 new_hint)
{
    return le64_to_cpu(atomic64_cmpxchg_relaxed(
        next_hint,
        cpu_to_le64(old_hint),
        cpu_to_le64(new_hint)));
}

static u64 __incr_trust_degree(struct gogeta_meta *meta, atomic64_t *next_hint, u64 addr_ori,
                               uint8_t trust_degree)
{
    __le64 old_hint = cpu_to_le64(addr_ori | trust_degree);
    __le64 tmp;
    uint64_t hint;

    while (1) {
        if (trust_degree == TRUST_DEGREE_MAX)
            return 0;
        trust_degree += 1;
        hint = addr_ori | trust_degree;
        tmp = __update_hint(meta, next_hint, old_hint, cpu_to_le64(hint));
        if (tmp == old_hint)
            return 0;
        hint = le64_to_cpu(tmp);
        if ((hint & HINT_ADDR_MASK) != addr_ori) {
            // The hinted fpentry has been changed.
            return hint;
        }
        trust_degree = hint & TRUST_DEGREE_MASK;
        old_hint = tmp;
    }
}

static u64 __decr_trust_degree(struct gogeta_meta *meta, atomic64_t *next_hint, u64 addr_ori,
                               u64 addr_new, uint8_t trust_degree)
{
    __le64 old_hint = cpu_to_le64(addr_ori | trust_degree);
    __le64 tmp;
    uint64_t hint;

    while (1) {
        if (trust_degree < TRUST_DEGREE_MIN + 2) {
            trust_degree = TRUST_DEGREE_MIN;
        } else {
            trust_degree -= 2;
        }

        if (!hint_trustable(trust_degree)) {
            hint = addr_new | trust_degree;
        } else {
            hint = addr_ori | trust_degree;
        }

        // tmp = atomic64_cmpxchg_relaxed(next_hint, old_hint,
        // 	cpu_to_le64(hint));
        tmp = __update_hint(meta, next_hint, old_hint, cpu_to_le64(hint));
        if (tmp == old_hint)
            return 0;
        hint = le64_to_cpu(tmp);
        if ((hint & HINT_ADDR_MASK) != addr_ori) {
            // The hinted fpentry has been changed.
            return hint;
        }
        trust_degree = hint & TRUST_DEGREE_MASK;
        old_hint = tmp;
    }
}

static int handle_no_hint(struct dnode_of_data *dn, struct f2fs_io_info *fio, atomic64_t *next_hint,
                          u64 old_hint)
{
    u64 addr;
    uint8_t trust_degree;
    uint64_t hint;
    struct gogeta_meta *meta = &fio->sbi->gogeta_meta;
    int ret = 0;

    ret = gogeta_dedup_one_page(dn, fio);
    if (ret < 0) {
        return ret;
    }
    if (unlikely(fio->last_accessed == NULL)) {
        return ret;
    }

    addr = (u64)fio->last_accessed;

    hint = __update_hint(meta, next_hint, old_hint,
                         addr | HINT_TRUST_DEGREE_THRESHOLD);

    if ((hint & HINT_ADDR_MASK) == addr) {
        trust_degree = hint & TRUST_DEGREE_MASK;
        __incr_trust_degree(meta, next_hint, addr, trust_degree);
    }
    return ret;
}

static int handle_not_trust(struct dnode_of_data *dn, struct f2fs_io_info *fio, atomic64_t *next_hint,
                            u64 addr, uint8_t trust_degree)
{
    u64 addr_new;
    struct gogeta_meta *meta = &fio->sbi->gogeta_meta;
    int ret = 0;

    ret = gogeta_dedup_one_page(dn, fio);
    if (ret < 0)
        return ret;
    if (unlikely(fio->last_accessed == NULL))
        return ret;
    addr_new = (u64)fio->last_accessed;
    if (addr_new == addr) {
        __incr_trust_degree(meta, next_hint, addr, trust_degree);
        incr_stream_trust_degree(fio);
    } else {
        __decr_trust_degree(meta, next_hint, addr, addr_new,
                            trust_degree);
        decr_stream_trust_degree(fio);
    }
    return ret;
}

static void handle_hint_of_hint(struct dnode_of_data *dn, struct f2fs_io_info *fio, atomic64_t *next_hint)
{
    uint64_t hint = le64_to_cpu(atomic64_read(next_hint));
    u64 addr = hint & HINT_ADDR_MASK;
    uint8_t trust_degree = hint & TRUST_DEGREE_MASK;
    struct gogeta_rht_entry *pentry = (struct gogeta_rht_entry *)addr;
    unsigned long blocknr;

    // Be conservative because prefetching consumes bandwidth.
    if (fio->stream_trust_degree != TRUST_DEGREE_MAX || addr == 0 ||
        !hint_trustable(trust_degree))
        return;
    if (atomic64_read(&pentry->refcount) == 0)
        return;

    blocknr = pentry->blocknr;
    BUG_ON(blocknr == 0);
    fio->block_prefetching = pentry->blocknr;
    fio->prefetched_blocknr[1] = fio->prefetched_blocknr[0];
    fio->prefetched_blocknr[0] = blocknr;
}

static int check_hint(struct dnode_of_data *dn, struct f2fs_io_info *fio, struct gogeta_rht_entry *speculative_pentry)
{
    struct f2fs_sb_info *sbi = fio->sbi;
    struct super_block *sb = sbi->sb;
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    unsigned long speculative_blocknr;
    void *speculative_addr;
    int64_t ret;
    int err;
    struct buffer_head *bh;

    // To make sure that pentry will not be released while we
    // are reading its content.
    rcu_read_lock();
    // NOTE: entry will be valid if there is a holder.
    if (atomic64_read(&speculative_pentry->refcount) == 0) {
        rcu_read_unlock();
        f2fs_warn(sbi, "refcount is 0\n");
        return 0;
    }

    speculative_blocknr = speculative_pentry->blocknr;
    BUG_ON(speculative_blocknr == 0);
    // It is guaranteed that the block will not be freed,
    // because we are holding the RCU read lock.

    handle_hint_of_hint(dn, fio, &speculative_pentry->next_hint);

    // Increase refcount speculatively
    ret = atomic64_add_unless(&speculative_pentry->refcount, 1, 0);
    if (ret == false) {
        rcu_read_unlock();
        return 0;
    }

    // The blocknr will not be released now, because we are referencing it.
    rcu_read_unlock();

    // prefetch next
    if (fio->block_prefetching)
        sb_breadahead(sb, fio->block_prefetching);

    bh = sb_bread(sb, speculative_blocknr);
    if (!bh) {
        atomic64_add_return(-1, &speculative_pentry->refcount);
        return -EIO;
    }
    speculative_addr = kmap_atomic(fio->page);
    ret = memcmp(bh->b_data, speculative_addr, sb->s_blocksize);
    kunmap_atomic(speculative_addr);
    brelse(bh);

    if (ret != 0) {
        atomic64_add_return(-1, &speculative_pentry->refcount);
        return 0;
    }

    err = update_fp2p_refcount(meta, speculative_pentry,
                               atomic64_read(&speculative_pentry->refcount));
    if (err < 0) {
        atomic64_add_return(-1, &speculative_pentry->refcount);
        return err;
    }

    dn->fp = speculative_pentry->fp;
    fio->new_blkaddr = speculative_blocknr;
    fio->duplicated = true;
    fio->last_accessed = speculative_pentry;

    return 1;
}

static int handle_hint(struct dnode_of_data *dn, struct f2fs_io_info *fio, atomic64_t *next_hint)
{
    uint64_t hint = le64_to_cpu(atomic64_read(next_hint));
    u64 addr = hint & HINT_ADDR_MASK;
    uint8_t trust_degree = hint & TRUST_DEGREE_MASK;
    struct gogeta_rht_entry *speculative_pentry = (struct gogeta_rht_entry *)addr;
    struct gogeta_meta *meta = &fio->sbi->gogeta_meta;
    int ret;

    if (addr == 0) {
        // Actually no hint
        return handle_no_hint(dn, fio, next_hint, hint);
    }

    if (!hint_trustable(trust_degree)) {
        return handle_not_trust(dn, fio, next_hint,
                                addr, trust_degree);
    }

    ret = check_hint(dn, fio, speculative_pentry);
    if (ret < 0)
        return ret;

    if (ret == 1) {
        __incr_trust_degree(meta, next_hint, addr, trust_degree);
        incr_stream_trust_degree(fio);
        return 0;
    }

    BUG_ON(ret != 0);

    ret = gogeta_dedup_one_page(dn, fio);
    if (ret < 0)
        return ret;

    if (unlikely(fio->last_accessed == NULL))
        return ret;

    __decr_trust_degree(meta, next_hint, addr,
                        (u64)fio->last_accessed,
                        trust_degree);
    decr_stream_trust_degree(fio);
    return ret;
}

int gogeta_dedup_one_page_acc(struct dnode_of_data *dn, struct f2fs_io_info *fio)
{
    int cpu;
    int ret;

    cpu = get_cpu();
    fio->last_accessed = per_cpu(last_accessed_fpentry_per_cpu, cpu);
    fio->stream_trust_degree = per_cpu(stream_trust_degree_per_cpu, cpu);
    put_cpu();

    fio->block_prefetching = 0;
    fio->prefetched_blocknr[0] = fio->prefetched_blocknr[1] = 0;

    ret = gogeta_dedup_one_page(dn, fio);
    if (ret < 0)
        return ret;

    cpu = get_cpu();
    per_cpu(last_accessed_fpentry_per_cpu, cpu) = fio->last_accessed;
    per_cpu(stream_trust_degree_per_cpu, cpu) = fio->stream_trust_degree;
    put_cpu();

    return 0;
}
