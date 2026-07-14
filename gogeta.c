/*
 * Deduplication metadata table.
 *
 * Copyright (c) 2024-2025 Yanqi Pan <wadepan.cs@foxmail.com>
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

    if (entry)
        gogeta_owner_entry_init(entry);
    return entry;
}

static void gogeta_rht_entry_free(void *entry, void *arg)
{
    struct gogeta_meta *meta = (struct gogeta_meta *)arg;
    struct gogeta_rht_entry *rht_entry = entry;

    gogeta_owner_entry_destroy(meta, rht_entry);
    kmem_cache_free(meta->rht_entry_cache, entry);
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
    gogeta_owner_entry_destroy(meta, rht_entry);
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
     * The main branch keeps rht_entry pointers in per-CPU hint state without
     * a holder count.  Removing the entry from rhashtable makes future lookups
     * miss it, and refcount==0 makes stale hints reject it; freeing it here
     * would risk a use-after-free.  A later pass should port PM's holder
     * accounting and turn this into real deferred freeing.
     */
}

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

    meta->owner_cache = kmem_cache_create("gogeta_owner_cache",
                                          sizeof(struct gogeta_owner),
                                          0, 0, NULL);
    if (meta->owner_cache == NULL) {
        ret = -ENOMEM;
        goto err_out4;
    }

    init_rwsem(&meta->mapping_rwsem);
    atomic64_set(&meta->thread_num, 0);
    atomic64_set(&meta->gc_singleton_moves, 0);
    atomic64_set(&meta->gc_shared_moves, 0);
    atomic64_set(&meta->gc_shared_owners_moved, 0);
    atomic64_set(&meta->gc_shared_retries, 0);
    atomic64_set(&meta->gc_owner_resolve_misses, 0);
    atomic64_set(&meta->gc_mapping_lock_retries, 0);
    atomic64_set(&meta->gc_prepare_retries, 0);
    atomic64_set(&meta->gc_shared_rollbacks, 0);
    atomic64_set(&meta->gc_stale_summary_fallbacks, 0);
    atomic64_set(&meta->rebuild_multi_pbn_repairs, 0);

    ret = xatable_init(&meta->map_blocknr_to_pentry, ceil_log_2(meta->cpus) + 1);
    if (ret < 0)
        goto err_out5;

    return 0;

err_out5:
    kmem_cache_destroy(meta->owner_cache);
err_out4:
    kmem_cache_destroy(meta->revmap_entry_cache);
err_out3:
    kmem_cache_destroy(meta->rht_entry_cache);
err_out2:
    rhashtable_destroy(&meta->rht);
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

void gogeta_init_entry(struct gogeta_rht_entry *pentry, struct gogeta_fp fp, unsigned long blocknr)
{
    pentry->fp = fp;
    pentry->blocknr = cpu_to_le64(blocknr);
    atomic64_set(&pentry->next_hint,
                 cpu_to_le64(HINT_TRUST_DEGREE_THRESHOLD));
}

static bool gogeta_rebuild_entry_empty(block_t blocknr, struct gogeta_fp fp)
{
    return blocknr == NULL_ADDR || blocknr == NEW_ADDR || fp.value == 0;
}

static struct gogeta_owner_key gogeta_owner_key_from_node(
    struct page *node_page, unsigned int ofs_in_node)
{
    return (struct gogeta_owner_key) {
        .ino = ino_of_node(node_page),
        .nid = nid_of_node(node_page),
        .nofs = ofs_of_node(node_page),
        .ofs_in_node = ofs_in_node,
    };
}

static int gogeta_rebuild_add_owner(struct gogeta_meta *meta,
                                    struct gogeta_rht_entry *rht_entry,
                                    const struct gogeta_owner_key *owner)
{
    s64 refcount;
    int ret;

    ret = gogeta_owner_add(meta, rht_entry, owner, GFP_NOFS);
    if (ret == -EEXIST)
        return -EUCLEAN;
    if (ret)
        return ret;

    refcount = atomic64_inc_return(&rht_entry->refcount);
    if (refcount != READ_ONCE(rht_entry->owner_count))
        return -EUCLEAN;
    return 0;
}

static int gogeta_rebuild_upsert_block(struct f2fs_sb_info *sbi,
                                       block_t blocknr, struct gogeta_fp fp,
                                       const struct gogeta_owner_key *owner)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_rht_entry *rht_entry, *existing_rht;
    struct gogeta_revmap_entry *rev_entry, *old_rev;
    void *old_slot;
    int ret;

    rht_entry = xatable_load(&meta->map_blocknr_to_pentry, blocknr);
    if (rht_entry) {
        if (rht_entry->fp.value != fp.value) {
            f2fs_warn(sbi,
                      "GogetaFS rebuild: block %u has conflicting fp %llx/%llx",
                      blocknr, rht_entry->fp.value, fp.value);
            return -EFSCORRUPTED;
        }
        return gogeta_rebuild_add_owner(meta, rht_entry, owner);
    }

    existing_rht = rhashtable_lookup(&meta->rht, &fp, gogeta_rht_params);
    if (existing_rht) {
        /*
         * Runtime metadata tracks one canonical physical block per
         * fingerprint.  Older writes can leave another physical copy with the
         * same fingerprint in node entries, so rebuild must not count that copy
         * as another owner of the canonical block.
         */
        f2fs_info(sbi,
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
        gogeta_rht_entry_free(rht_entry, meta);
        return -ENOMEM;
    }

    gogeta_init_entry(rht_entry, fp, blocknr);
    rev_entry->blocknr = blocknr;
    rev_entry->fp = fp;

    ret = gogeta_rebuild_add_owner(meta, rht_entry, owner);
    if (ret)
        goto free_entries;

    old_slot = xatable_cmpxchg(&meta->map_blocknr_to_pentry, blocknr, NULL,
                               rht_entry, GFP_NOFS);
    if (xa_is_err(old_slot)) {
        ret = xa_err(old_slot);
        goto free_entries;
    }
    if (old_slot) {
        gogeta_rht_entry_free(rht_entry, meta);
        rht_entry = old_slot;
        gogeta_revmap_entry_free(meta, rev_entry);
        if (rht_entry->fp.value != fp.value)
            return -EFSCORRUPTED;
        return gogeta_rebuild_add_owner(meta, rht_entry, owner);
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

    return 0;

free_entries:
    gogeta_revmap_entry_free(meta, rev_entry);
    gogeta_rht_entry_free(rht_entry, meta);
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

static int gogeta_rebuild_node_page(struct f2fs_sb_info *sbi,
                                    struct page *node_page)
{
    struct f2fs_node *raw_node = F2FS_NODE(node_page);
    struct f2fs_entry *addr_array = blkaddr_in_node(raw_node);
    bool is_inode = RAW_IS_INODE(raw_node);
    unsigned int nofs = ofs_of_node(node_page);
    int base = is_inode ? offset_in_addr(&raw_node->i) : 0;
    int end = is_inode ? DEF_ADDRS_PER_INODE -
              gogeta_raw_inline_xattr_addrs(&raw_node->i) :
              DEF_ADDRS_PER_BLOCK;
    int i;
    int ret;

    if (!gogeta_rebuild_is_direct_node(nofs))
        return 0;
    if (is_inode && (raw_node->i.i_inline &
        (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY)))
        return 0;

    if (base > end)
        return -EFSCORRUPTED;

    for (i = base; i < end; i++) {
        block_t blocknr = le32_to_cpu(addr_array[i].blocknr);
        struct gogeta_fp fp = addr_array[i].fp;
        struct gogeta_owner_key owner;

        if (gogeta_rebuild_entry_empty(blocknr, fp))
            continue;
        if (!__is_valid_data_blkaddr(blocknr) ||
            !f2fs_is_valid_blkaddr(sbi, blocknr, DATA_GENERIC_ENHANCE)) {
            f2fs_warn(sbi,
                      "GogetaFS rebuild: invalid data block nid=%u off=%d block=%u fp=%llx",
                      nid_of_node(node_page), i - base, blocknr, fp.value);
            return -EFSCORRUPTED;
        }

        owner = gogeta_owner_key_from_node(node_page, i - base);
        ret = gogeta_rebuild_upsert_block(sbi, blocknr, fp, &owner);
        if (ret)
            return ret;
    }

    return 0;
}

int gogeta_rebuild_meta(struct f2fs_sb_info *sbi)
{
    struct f2fs_nm_info *nm_i = NM_I(sbi);
    nid_t nid;
    unsigned long restored = 0;
    int ret;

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

        ret = gogeta_rebuild_node_page(sbi, page);
        f2fs_put_page(page, 1);
        if (ret)
            return ret;
        restored++;
        cond_resched();
    }

    f2fs_info(sbi, "GogetaFS rebuild: scanned %lu node pages", restored);
    return 0;
}

// Free everything except entry_allocator
void gogeta_meta_free(struct gogeta_meta *meta)
{
    rhashtable_free_and_destroy(&meta->rht,
                                gogeta_rht_and_rev_entry_free, meta);
    kmem_cache_destroy(meta->rht_entry_cache);
    kmem_cache_destroy(meta->revmap_entry_cache);
    kmem_cache_destroy(meta->owner_cache);

    xa_destroy(&meta->revmap);
    xatable_destroy(&meta->map_blocknr_to_pentry);
}

bool gogeta_block_owned(struct f2fs_sb_info *sbi, block_t blkaddr)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    bool owned;

    owned = xa_load(&meta->revmap, blkaddr) != NULL;

    return owned;
}

int gogeta_put_block(struct f2fs_sb_info *sbi, block_t blkaddr)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_fp fp;
    int64_t refcount;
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
        if (gogeta_dbg_track_block(blkaddr)) {
            gogeta_dbg_warn(sbi,
                      "GogetaFS DBG: put_no_revmap blkaddr=%u invalidating=1",
                      blkaddr);
            gogeta_dbg_stack();
        }
        f2fs_invalidate_blocks_raw(sbi, blkaddr);
        return 0;
    }

    if (gogeta_dbg_track_block(blkaddr) || gogeta_dbg_track_fp(fp))
        gogeta_dbg_warn(sbi, "GogetaFS DBG: put_start blkaddr=%u fp=%llx",
                  blkaddr, fp.value);

    rht_entry = rhashtable_lookup(&meta->rht, &fp, gogeta_rht_params);
    if (!rht_entry) {
        f2fs_warn(sbi, "GogetaFS: missing fp entry for block %u", blkaddr);
        if (gogeta_dbg_track_block(blkaddr) || gogeta_dbg_track_fp(fp))
            gogeta_dbg_warn(sbi,
                      "GogetaFS DBG: put_missing_rht blkaddr=%u fp=%llx",
                      blkaddr, fp.value);
        return -EFSCORRUPTED;
    }

    refcount = atomic64_add_return(-1, &rht_entry->refcount);
    if (gogeta_dbg_track_block(blkaddr) || gogeta_dbg_track_fp(fp))
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: put_ref_dec blkaddr=%u fp=%llx rht_block=%llu new_ref=%lld",
                  blkaddr, fp.value,
                  (unsigned long long)le64_to_cpu(rht_entry->blocknr),
                  (long long)refcount);

    BUG_ON(refcount < 0);
    if (refcount != 0)
        return 0;

    ret = rhashtable_remove_fast(&meta->rht, &rht_entry->node,
                                 gogeta_rht_params);
    if (ret < 0)
        return ret;

    xa_lock(&meta->revmap);
    rev_entry = __xa_erase(&meta->revmap, blkaddr);
    xa_unlock(&meta->revmap);
    if (gogeta_dbg_track_block(blkaddr) || gogeta_dbg_track_fp(fp))
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: put_ref_zero_erase blkaddr=%u fp=%llx erased=%px",
                  blkaddr, fp.value, rev_entry);
    if (rev_entry)
        gogeta_revmap_entry_free(meta, rev_entry);

    gogeta_defer_rht_entry_free(meta, rht_entry);
    f2fs_invalidate_blocks_raw(sbi, blkaddr);
    return 0;
}

int gogeta_release_old_block(struct dnode_of_data *dn,
                             block_t old_blkaddr,
                             struct gogeta_fp old_fp)
{
    struct inode *inode = dn->inode;
    struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_owner_key owner;
    int ret;

    if (old_blkaddr == NULL_ADDR || old_blkaddr == NEW_ADDR)
        return 0;
    if (GET_SEGNO(sbi, old_blkaddr) == NULL_SEGNO)
        return 0;

    if (!S_ISREG(inode->i_mode)) {
        f2fs_invalidate_blocks_raw(sbi, old_blkaddr);
        return 0;
    }

    rht_entry = rhashtable_lookup(&meta->rht, &old_fp,
                                  gogeta_rht_params);
    if (!rht_entry)
        return -EFSCORRUPTED;
    if (le64_to_cpu(rht_entry->blocknr) != old_blkaddr)
        return -EFSCORRUPTED;

    owner = gogeta_owner_key_from_dnode(dn);
    ret = gogeta_owner_remove(meta, rht_entry, &owner);
    if (ret)
        return ret;

    return gogeta_put_block(sbi, old_blkaddr);
}

static bool gogeta_owner_points_to(struct f2fs_sb_info *sbi,
                                   const struct gogeta_owner_key *owner,
                                   block_t blkaddr, struct gogeta_fp fp)
{
    struct page *node_page;
    struct f2fs_node *raw_node;
    struct f2fs_entry *addr_array;
    bool is_inode;
    bool matches = false;
    int base, end;
    unsigned int index;

    node_page = f2fs_get_node_page(sbi, owner->nid);
    if (IS_ERR(node_page))
        return false;
    if (ino_of_node(node_page) != owner->ino ||
            nid_of_node(node_page) != owner->nid ||
            ofs_of_node(node_page) != owner->nofs)
        goto out;

    raw_node = F2FS_NODE(node_page);
    addr_array = blkaddr_in_node(raw_node);
    is_inode = RAW_IS_INODE(raw_node);
    base = is_inode ? offset_in_addr(&raw_node->i) : 0;
    end = is_inode ? DEF_ADDRS_PER_INODE -
          gogeta_raw_inline_xattr_addrs(&raw_node->i) :
          DEF_ADDRS_PER_BLOCK;
    if (base > end || owner->ofs_in_node >= end - base)
        goto out;

    index = base + owner->ofs_in_node;
    matches = le32_to_cpu(addr_array[index].blocknr) == blkaddr &&
              addr_array[index].fp.value == fp.value;
out:
    f2fs_put_page(node_page, 1);
    return matches;
}

int gogeta_gc_resolve_owner(struct f2fs_sb_info *sbi, block_t blkaddr,
                            struct gogeta_fp *fp,
                            struct gogeta_owner_key *owner)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_owner_key *owners = NULL;
    struct gogeta_fp found_fp;
    unsigned int owner_count = 0;
    unsigned int i;
    int ret = -EAGAIN;

    down_read(&meta->mapping_rwsem);
    rev_entry = xa_load(&meta->revmap, blkaddr);
    if (!rev_entry) {
        ret = -ENOENT;
        goto out_unlock;
    }
    found_fp = rev_entry->fp;
    rht_entry = rhashtable_lookup(&meta->rht, &found_fp,
                                  gogeta_rht_params);
    if (!rht_entry || le64_to_cpu(rht_entry->blocknr) != blkaddr) {
        ret = -EUCLEAN;
        goto out_unlock;
    }

    ret = gogeta_owner_snapshot(rht_entry, &owners, &owner_count);
    if (ret)
        goto out_unlock;
    ret = -EAGAIN;
    for (i = 0; i < owner_count; i++) {
        if (!gogeta_owner_points_to(sbi, &owners[i], blkaddr, found_fp))
            continue;
        *fp = found_fp;
        *owner = owners[i];
        ret = 0;
        break;
    }

    gogeta_owner_snapshot_free(owners);
out_unlock:
    up_read(&meta->mapping_rwsem);
    return ret;
}

int gogeta_gc_prepare_move(struct f2fs_sb_info *sbi, block_t old_blkaddr,
                           struct gogeta_gc_move *move)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_fp found_fp;
    unsigned int i;
    s64 refcount;
    int ret;

    memset(move, 0, sizeof(*move));

    if (old_blkaddr == NULL_ADDR || old_blkaddr == NEW_ADDR)
        return -ENOENT;
    if (GET_SEGNO(sbi, old_blkaddr) == NULL_SEGNO)
        return -ENOENT;

    rev_entry = xa_load(&meta->revmap, old_blkaddr);
    if (rev_entry)
        found_fp = rev_entry->fp;

    if (!rev_entry)
        return -ENOENT;

    if (gogeta_dbg_track_block(old_blkaddr)) {
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_prepare_target old=%u fp=%llx",
                  old_blkaddr, found_fp.value);
        gogeta_dbg_stack();
    }

    rht_entry = rhashtable_lookup(&meta->rht, &found_fp, gogeta_rht_params);
    if (!rht_entry) {
        f2fs_warn(sbi, "GogetaFS GC: missing fp entry for block %u",
                  old_blkaddr);
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_prepare_missing_rht old=%u fp=%llx",
                  old_blkaddr, found_fp.value);
        return -EFSCORRUPTED;
    }

    if (le64_to_cpu(rht_entry->blocknr) != old_blkaddr) {
        f2fs_warn(sbi,
                  "GogetaFS GC: revmap/rht mismatch old=%u rht=%u fp=%llx",
                  old_blkaddr,
                  (block_t)le64_to_cpu(rht_entry->blocknr),
                  found_fp.value);
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_prepare_mismatch old=%u rht=%u fp=%llx",
                  old_blkaddr,
                  (block_t)le64_to_cpu(rht_entry->blocknr),
                  found_fp.value);
        return -EFSCORRUPTED;
    }

    refcount = atomic64_read(&rht_entry->refcount);
    if (refcount <= 0)
        return -EUCLEAN;

    ret = gogeta_owner_snapshot(rht_entry, &move->owners,
                                &move->owner_count);
    if (ret)
        return ret;
    if (move->owner_count != refcount) {
        gogeta_owner_snapshot_free(move->owners);
        move->owners = NULL;
        return -EUCLEAN;
    }
    for (i = 0; i < move->owner_count; i++) {
        if (!gogeta_owner_points_to(sbi, &move->owners[i], old_blkaddr,
                                    found_fp)) {
            gogeta_owner_snapshot_free(move->owners);
            move->owners = NULL;
            move->owner_count = 0;
            return -EAGAIN;
        }
    }

    spin_lock(&rht_entry->owner_lock);
    if (rht_entry->relocating) {
        spin_unlock(&rht_entry->owner_lock);
        gogeta_owner_snapshot_free(move->owners);
        move->owners = NULL;
        move->owner_count = 0;
        return -EAGAIN;
    }
    rht_entry->relocating = true;
    spin_unlock(&rht_entry->owner_lock);

    move->entry = rht_entry;
    move->fp = found_fp;
    move->old_blkaddr = old_blkaddr;
    move->new_blkaddr = NULL_ADDR;
    return 0;
}

int gogeta_gc_commit_move(struct f2fs_sb_info *sbi,
                          struct gogeta_gc_move *move)
{
    struct gogeta_meta *meta = &sbi->gogeta_meta;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_rht_entry *rht_entry = move->entry;
    void *old_slot;
    void *erased;
    void *xatable_old;
    block_t old_blkaddr = move->old_blkaddr;
    block_t new_blkaddr = move->new_blkaddr;
    s64 refcount = atomic64_read(&rht_entry->refcount);

    if (old_blkaddr == new_blkaddr) {
        gogeta_dbg_info(sbi,
                  "GogetaFS DBG: gc_commit_same_block old=%u new=%u fp=%llx",
                  old_blkaddr, new_blkaddr, move->fp.value);
        return -EAGAIN;
    }

    if (gogeta_dbg_track_block(old_blkaddr) ||
            gogeta_dbg_track_block(new_blkaddr)) {
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_target_start old=%u new=%u fp=%llx",
                  old_blkaddr, new_blkaddr, move->fp.value);
        gogeta_dbg_stack();
    }

    rev_entry = xa_load(&meta->revmap, old_blkaddr);
    if (!rev_entry) {
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_missing_revmap old=%u new=%u fp=%llx",
                  old_blkaddr, new_blkaddr, move->fp.value);
        return -ENOENT;
    }
    if (rev_entry->fp.value != move->fp.value) {
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_revmap_fp_mismatch old=%u new=%u expected_fp=%llx actual_fp=%llx",
                  old_blkaddr, new_blkaddr, move->fp.value,
                  rev_entry->fp.value);
        return -EFSCORRUPTED;
    }

    if (rhashtable_lookup(&meta->rht, &move->fp,
                          gogeta_rht_params) != rht_entry ||
            le64_to_cpu(rht_entry->blocknr) != old_blkaddr) {
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_rht_mismatch old=%u new=%u rht=%u fp=%llx",
                  old_blkaddr, new_blkaddr,
                  (block_t)le64_to_cpu(rht_entry->blocknr),
                  move->fp.value);
        return -EFSCORRUPTED;
    }

    if (refcount <= 0 || refcount != move->owner_count)
        return -EUCLEAN;

    xatable_old = xatable_load(&meta->map_blocknr_to_pentry,
                               old_blkaddr);
    if (xatable_old == rht_entry) {
        old_slot = xatable_cmpxchg(&meta->map_blocknr_to_pentry,
                                   new_blkaddr, NULL, rht_entry,
                                   GFP_NOFS);
        if (xa_is_err(old_slot))
            return xa_err(old_slot);
        if (old_slot)
            return -EEXIST;
    }

    old_slot = xa_store(&meta->revmap, new_blkaddr, rev_entry, GFP_ATOMIC);
    if (xa_is_err(old_slot)) {
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_store_new_failed old=%u new=%u fp=%llx err=%d",
                  old_blkaddr, new_blkaddr, move->fp.value,
                  xa_err(old_slot));
        if (xatable_old == rht_entry)
            xatable_erase(&meta->map_blocknr_to_pentry, new_blkaddr);
        return xa_err(old_slot);
    }
    if (old_slot) {
        xa_store(&meta->revmap, new_blkaddr, old_slot, GFP_ATOMIC);
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_new_slot_exists old=%u new=%u fp=%llx",
                  old_blkaddr, new_blkaddr, move->fp.value);
        if (xatable_old == rht_entry)
            xatable_erase(&meta->map_blocknr_to_pentry, new_blkaddr);
        return -EEXIST;
    }

    erased = xa_erase(&meta->revmap, old_blkaddr);
    if (erased != rev_entry) {
        xa_erase(&meta->revmap, new_blkaddr);
        if (erased)
            xa_store(&meta->revmap, old_blkaddr, erased, GFP_ATOMIC);
        else
            xa_store(&meta->revmap, old_blkaddr, rev_entry, GFP_ATOMIC);
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_erase_old_mismatch old=%u new=%u fp=%llx erased=%px rev=%px",
                  old_blkaddr, new_blkaddr, move->fp.value, erased,
                  rev_entry);
        if (xatable_old == rht_entry)
            xatable_erase(&meta->map_blocknr_to_pentry, new_blkaddr);
        return -EFSCORRUPTED;
    }

    rev_entry->blocknr = cpu_to_le64(new_blkaddr);
    rht_entry->blocknr = cpu_to_le64(new_blkaddr);
    if (xatable_old == rht_entry)
        xatable_erase(&meta->map_blocknr_to_pentry, old_blkaddr);
    f2fs_invalidate_blocks_raw(sbi, old_blkaddr);
    if (move->owner_count == 1)
        atomic64_inc(&meta->gc_singleton_moves);
    else {
        atomic64_inc(&meta->gc_shared_moves);
        atomic64_add(move->owner_count,
                     &meta->gc_shared_owners_moved);
    }
    spin_lock(&rht_entry->owner_lock);
    rht_entry->relocating = false;
    spin_unlock(&rht_entry->owner_lock);
    gogeta_owner_snapshot_free(move->owners);
    move->owners = NULL;
    if (gogeta_dbg_track_block(old_blkaddr) ||
            gogeta_dbg_track_block(new_blkaddr) ||
            gogeta_dbg_track_fp(move->fp))
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: gc_commit_target_ok old=%u new=%u fp=%llx ref=%lld",
                  old_blkaddr, new_blkaddr, move->fp.value,
                  (long long)refcount);
    gogeta_dbg_info(sbi,
              "GogetaFS DBG: gc_commit_ok old=%u new=%u fp=%llx ref=%lld",
              old_blkaddr, new_blkaddr, move->fp.value,
              (long long)refcount);
    return 0;
}

void gogeta_gc_abort_move(struct f2fs_sb_info *sbi,
                          struct gogeta_gc_move *move)
{
    if (move->new_blkaddr != NULL_ADDR &&
            move->new_blkaddr != NEW_ADDR &&
            GET_SEGNO(sbi, move->new_blkaddr) != NULL_SEGNO)
        f2fs_invalidate_blocks_raw(sbi, move->new_blkaddr);
    if (move->entry) {
        spin_lock(&move->entry->owner_lock);
        move->entry->relocating = false;
        spin_unlock(&move->entry->owner_lock);
    }
    gogeta_owner_snapshot_free(move->owners);
    move->owners = NULL;
    move->owner_count = 0;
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

static int __gogeta_handle_new_block(struct dnode_of_data *dn, struct f2fs_io_info *fio, struct gogeta_fp fp)
{
    struct gogeta_meta *meta = &fio->sbi->gogeta_meta;
    struct super_block *sb = meta->sb;
    struct gogeta_rht_entry *rht_entry;
    struct gogeta_revmap_entry *rev_entry;
    struct gogeta_owner_key owner;
    void *old_rev_entry;
    int cpu, idx;
    unsigned long blocknr;
    int ret;
    bool block_allocated = false;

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
    block_allocated = true;

    if (gogeta_dbg_track_block(blocknr) || gogeta_dbg_track_fp(fp))
        gogeta_dbg_warn(fio->sbi,
                  "GogetaFS DBG: new_block_alloc ino=%lu index=%lu blocknr=%lu fp=%llx old=%u",
                  dn->inode->i_ino, fio->page->index, blocknr, fp.value,
                  fio->old_blkaddr);

    gogeta_init_entry(rht_entry, fp, blocknr);

    owner = gogeta_owner_key_from_dnode(dn);
    ret = gogeta_owner_add(meta, rht_entry, &owner, GFP_NOFS);
    if (ret)
        goto fail2;
    atomic64_set(&rht_entry->refcount, 1);

    rev_entry->blocknr = blocknr;
    rev_entry->fp = fp;

    // insert revmap unless the entry is inserted into rhashtable
    old_rev_entry = xa_store(&meta->revmap, blocknr, rev_entry, GFP_ATOMIC);
    if (xa_is_err(old_rev_entry)) {
        ret = xa_err(old_rev_entry);
        goto fail2;
    }
    if (old_rev_entry) {
        ret = -EEXIST;
        xa_store(&meta->revmap, blocknr, old_rev_entry, GFP_ATOMIC);
        if (gogeta_dbg_track_block(blocknr) || gogeta_dbg_track_fp(fp)) {
            gogeta_dbg_warn(fio->sbi,
                      "GogetaFS DBG: new_block_revmap_slot_exists blocknr=%lu fp=%llx old_slot=%px",
                      blocknr, fp.value, old_rev_entry);
            gogeta_dbg_stack();
        }
        goto fail2;
    }

    if (gogeta_dbg_track_block(blocknr) || gogeta_dbg_track_fp(fp))
        gogeta_dbg_warn(fio->sbi,
                  "GogetaFS DBG: new_block_revmap_store blocknr=%lu fp=%llx rev=%px",
                  blocknr, fp.value, rev_entry);

    ret = rhashtable_lookup_insert_key(&meta->rht, &fp, &rht_entry->node,
                                       gogeta_rht_params);
    if (ret < 0) {
        printk("Block %lu with fp %llx fail to insert into rhashtable "
               "with error code %d\n",
               blocknr, fp.value, ret);
        if (gogeta_dbg_track_block(blocknr) || gogeta_dbg_track_fp(fp)) {
            gogeta_dbg_warn(fio->sbi,
                      "GogetaFS DBG: new_block_rht_insert_fail_erase blocknr=%lu fp=%llx ret=%d rev=%px",
                      blocknr, fp.value, ret, rev_entry);
            gogeta_dbg_stack();
        }
        xa_erase(&meta->revmap, rev_entry->blocknr);
        goto fail2;
    }

    if (gogeta_dbg_track_block(blocknr) || gogeta_dbg_track_fp(fp))
        gogeta_dbg_warn(fio->sbi,
                  "GogetaFS DBG: new_block_rht_insert_ok blocknr=%lu fp=%llx ref=1 rht=%px rev=%px",
                  blocknr, fp.value, rht_entry, rev_entry);

    return 0;

fail2:
    if (block_allocated && GET_SEGNO(fio->sbi, blocknr) != NULL_SEGNO)
        f2fs_invalidate_blocks_raw(fio->sbi, blocknr);
    gogeta_revmap_entry_free(meta, rev_entry);
fail1:
    gogeta_rht_entry_free(rht_entry, meta);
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
    gfp_t gfp_flags = GFP_NOFS;
    void *kaddr;
    struct gogeta_fp fp;
    struct gogeta_fp old_fp;
    struct gogeta_owner_key owner;
    block_t old_blkaddr;
    unsigned long blocknr;
    struct buffer_head *bh;
    s64 old_ref;
    int ret;

    fio->gogeta_same_owner = false;
    gogeta_get_lfp(dn, &old_blkaddr, &old_fp);
    owner = gogeta_owner_key_from_dnode(dn);

    /* wait for GCed page writeback via META_MAPPING */
    f2fs_wait_on_block_writeback(inode, fio->old_blkaddr);

    // calc fp
    kaddr = kmap_atomic(fio->page);
    if (!kaddr)
        return -ENOMEM;
    gogeta_fp_calc(kaddr, &fp);
    kunmap_atomic(kaddr);

    dn->fp = fp;

retry:
    rcu_read_lock();
    rht_entry = rhashtable_lookup(rht, &fp, gogeta_rht_params);
    if (rht_entry == NULL) {
        rcu_read_unlock();
        fio->duplicated = false;
        ret = __gogeta_handle_new_block(dn, fio, fp);
        if (ret == -EEXIST)
            goto retry;
        return ret;
    }

    blocknr = le64_to_cpu(rht_entry->blocknr);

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
        if (old_blkaddr == blocknr && old_fp.value == fp.value) {
            fio->gogeta_same_owner = true;
            fio->last_accessed = rht_entry;
            rcu_read_unlock();
            return 0;
        }

        old_ref = atomic64_fetch_add_unless(&rht_entry->refcount, 1, 0);

        if (gogeta_dbg_track_block(blocknr))
            gogeta_dbg_warn(sbi,
                      "GogetaFS DBG: dedup_ref_inc blocknr=%lu fp=%llx old_ref=%lld new_ref=%lld ino=%lu index=%lu",
                      blocknr, fp.value, (long long)old_ref,
                      (long long)(old_ref ? old_ref + 1 : old_ref),
                      inode->i_ino, fio->page->index);
        if (old_ref == 0) {
            rcu_read_unlock();
            goto retry;
        }
        ret = gogeta_owner_add(&sbi->gogeta_meta, rht_entry, &owner,
                               GFP_ATOMIC);
        if (ret) {
            atomic64_dec(&rht_entry->refcount);
            rcu_read_unlock();
            return ret == -EEXIST ? -EUCLEAN : ret;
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

    addr = fio->last_accessed;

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
    addr_new = fio->last_accessed;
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
    const char *speculative_addr;
    int64_t ret;
    struct buffer_head *bh;
    struct gogeta_owner_key owner;
    struct gogeta_fp old_fp;
    block_t old_blkaddr;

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
    speculative_addr = kmap_atomic(fio->page);
    ret = memcmp(bh->b_data, speculative_addr, sb->s_blocksize);
    kunmap_atomic(speculative_addr);
    brelse(bh);

    if (ret < 0) {
        atomic64_add_return(-1, &speculative_pentry->refcount);
        return -EFAULT;
    }

    if (ret != 0) {
        atomic64_add_return(-1, &speculative_pentry->refcount);
        return 0;
    }

    gogeta_get_lfp(dn, &old_blkaddr, &old_fp);
    if (old_blkaddr == speculative_blocknr &&
            old_fp.value == speculative_pentry->fp.value) {
        atomic64_dec(&speculative_pentry->refcount);
        fio->gogeta_same_owner = true;
    } else {
        owner = gogeta_owner_key_from_dnode(dn);
        ret = gogeta_owner_add(meta, speculative_pentry, &owner,
                               GFP_NOFS);
        if (ret) {
            atomic64_dec(&speculative_pentry->refcount);
            return ret == -EEXIST ? -EUCLEAN : ret;
        }
    }

    fio->last_accessed = speculative_pentry;
    fio->new_blkaddr = speculative_blocknr;
    fio->duplicated = true;
    dn->fp = speculative_pentry->fp;
    if (gogeta_dbg_track_entry(speculative_pentry))
        gogeta_dbg_warn(sbi,
                  "GogetaFS DBG: hint_match ino=%lu index=%lu fp=%llx blocknr=%lu ref=%lld fio_new=%u",
                  dn->inode->i_ino, fio->page->index,
                  speculative_pentry->fp.value, speculative_blocknr,
                  (long long)atomic64_read(&speculative_pentry->refcount),
                  fio->new_blkaddr);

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
        if (gogeta_dbg_track_entry(speculative_pentry))
            gogeta_dbg_warn(fio->sbi,
                      "GogetaFS DBG: hint_return_match ino=%lu index=%lu fp=%llx blocknr=%llu fio_new=%u duplicated=%d",
                      dn->inode->i_ino, fio->page->index,
                      speculative_pentry->fp.value,
                      (unsigned long long)le64_to_cpu(speculative_pentry->blocknr),
                      fio->new_blkaddr, fio->duplicated);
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
                        fio->last_accessed,
                        trust_degree);
    decr_stream_trust_degree(fio);
    return ret;
}

int gogeta_dedup_one_page_acc(struct dnode_of_data *dn, struct f2fs_io_info *fio)
{
    int cpu;
    int ret;

    fio->gogeta_same_owner = false;
    cpu = get_cpu();
    fio->last_accessed = per_cpu(last_accessed_fpentry_per_cpu, cpu);
    fio->stream_trust_degree = per_cpu(stream_trust_degree_per_cpu, cpu);
    put_cpu();

    fio->block_prefetching = 0;
    fio->prefetched_blocknr[0] = fio->prefetched_blocknr[1] = 0;

    if (fio->last_accessed) {
        ret = handle_hint(dn, fio, &fio->last_accessed->next_hint);
    } else {
        ret = gogeta_dedup_one_page(dn, fio);
    }

    if (ret < 0)
        return ret;

    cpu = get_cpu();
    per_cpu(last_accessed_fpentry_per_cpu, cpu) = fio->last_accessed;
    per_cpu(stream_trust_degree_per_cpu, cpu) = fio->stream_trust_degree;
    put_cpu();

    return 0;
}
