// SPDX-License-Identifier: GPL-2.0
/*
 * GogetaFS debugfs invariant checks.
 *
 * These checks are intentionally read-only and only run when a debugfs file is
 * read. They must not add work to the normal read/write/truncate/GC paths.
 */

#include <linux/debugfs.h>
#include <linux/err.h>
#include <linux/rhashtable.h>
#include <linux/seq_file.h>
#include <linux/xarray.h>

#include "f2fs.h"
#include "node.h"
#include "segment.h"

static struct dentry *gogeta_debugfs_root;

struct gogeta_check_result {
	unsigned long rht_entries;
	unsigned long revmap_entries;
	unsigned long owner_entries;
	unsigned long refcount_total;
	unsigned long owner_errors;
	unsigned long sit_checked;
	unsigned long errors;
};

struct gogeta_revmap_snapshot {
	block_t blocknr;
	struct gogeta_fp fp;
};

static bool gogeta_fp_equal(struct gogeta_fp a, struct gogeta_fp b)
{
	return a.value == b.value;
}

static bool gogeta_sit_block_valid(struct f2fs_sb_info *sbi, block_t blkaddr)
{
	struct sit_info *sit_i = SIT_I(sbi);
	struct seg_entry *se;
	unsigned int segno, offset;
	bool valid;

	if (!__is_valid_data_blkaddr(blkaddr))
		return false;

	segno = GET_SEGNO(sbi, blkaddr);
	if (segno == NULL_SEGNO)
		return false;

	offset = GET_BLKOFF_FROM_SEG0(sbi, blkaddr);

	down_read(&sit_i->sentry_lock);
	se = get_seg_entry(sbi, segno);
	valid = f2fs_test_bit(offset, se->cur_valid_map);
	up_read(&sit_i->sentry_lock);

	return valid;
}

static void gogeta_report_error(struct seq_file *seq,
		struct gogeta_check_result *res, const char *kind,
		block_t blocknr, struct gogeta_fp fp)
{
	res->errors++;
	if (!seq)
		return;

	seq_printf(seq, "error[%lu]=%s block=%u fp=%llx\n",
		   res->errors - 1, kind, blocknr,
		   (unsigned long long)fp.value);
}

static void gogeta_report_owner_error(struct seq_file *seq,
		struct gogeta_check_result *res, const char *kind,
		block_t blocknr, struct gogeta_fp fp)
{
	res->owner_errors++;
	gogeta_report_error(seq, res, kind, blocknr, fp);
}

static int gogeta_debug_raw_inline_xattr_addrs(struct f2fs_inode *raw_inode)
{
	if (!(raw_inode->i_inline & F2FS_INLINE_XATTR))
		return 0;
	if (raw_inode->i_inline & F2FS_EXTRA_ATTR)
		return le16_to_cpu(raw_inode->i_inline_xattr_size);
	return DEFAULT_INLINE_XATTR_ADDRS;
}

static void gogeta_check_owner(struct seq_file *seq,
		struct f2fs_sb_info *sbi, struct gogeta_check_result *res,
		const struct gogeta_owner_key *owner, block_t blocknr,
		struct gogeta_fp fp)
{
	struct page *node_page;
	struct f2fs_node *raw_node;
	struct f2fs_entry *addr_array;
	bool is_inode;
	int base, end;
	unsigned int index;

	res->owner_entries++;
	node_page = f2fs_get_node_page(sbi, owner->nid);
	if (IS_ERR(node_page)) {
		gogeta_report_owner_error(seq, res, "owner_node_missing",
					  blocknr, fp);
		return;
	}

	if (ino_of_node(node_page) != owner->ino)
		gogeta_report_owner_error(seq, res, "owner_ino_mismatch",
					  blocknr, fp);
	if (nid_of_node(node_page) != owner->nid)
		gogeta_report_owner_error(seq, res, "owner_nid_mismatch",
					  blocknr, fp);
	if (ofs_of_node(node_page) != owner->nofs)
		gogeta_report_owner_error(seq, res, "owner_nofs_mismatch",
					  blocknr, fp);

	raw_node = F2FS_NODE(node_page);
	addr_array = blkaddr_in_node(raw_node);
	is_inode = RAW_IS_INODE(raw_node);
	base = is_inode ? offset_in_addr(&raw_node->i) : 0;
	end = is_inode ? DEF_ADDRS_PER_INODE -
		gogeta_debug_raw_inline_xattr_addrs(&raw_node->i) :
		DEF_ADDRS_PER_BLOCK;
	if (base > end || owner->ofs_in_node >= end - base) {
		gogeta_report_owner_error(seq, res, "owner_offset_invalid",
					  blocknr, fp);
		goto put_page;
	}

	index = base + owner->ofs_in_node;
	if (le32_to_cpu(addr_array[index].blocknr) != blocknr)
		gogeta_report_owner_error(seq, res, "owner_block_mismatch",
					  blocknr, fp);
	if (!gogeta_fp_equal(addr_array[index].fp, fp))
		gogeta_report_owner_error(seq, res, "owner_fp_mismatch",
					  blocknr, fp);

put_page:
	f2fs_put_page(node_page, 1);
}

static void gogeta_check_rht_owners(struct seq_file *seq,
		struct f2fs_sb_info *sbi, struct gogeta_check_result *res,
		struct gogeta_rht_entry *rht_entry, block_t blocknr,
		struct gogeta_fp fp, s64 refcount)
{
	struct gogeta_owner_key *owners;
	unsigned int owner_count;
	unsigned int i;
	int ret;

	if (refcount > 0)
		res->refcount_total += refcount;
	ret = gogeta_owner_snapshot(rht_entry, &owners, &owner_count);
	if (ret) {
		gogeta_report_owner_error(seq, res, "owner_snapshot_failed",
					  blocknr, fp);
		return;
	}
	if (owner_count != refcount)
		gogeta_report_owner_error(seq, res, "owner_refcount_mismatch",
					  blocknr, fp);
	for (i = 0; i < owner_count; i++)
		gogeta_check_owner(seq, sbi, res, &owners[i], blocknr, fp);
	gogeta_owner_snapshot_free(owners);
}

static void gogeta_check_sit_valid(struct seq_file *seq,
		struct f2fs_sb_info *sbi, struct gogeta_check_result *res,
		block_t blocknr, struct gogeta_fp fp)
{
	res->sit_checked++;
	if (!gogeta_sit_block_valid(sbi, blocknr))
		gogeta_report_error(seq, res, "gogeta_block_not_sit_valid",
				    blocknr, fp);
}

static void gogeta_check_revmap_to_rht(struct seq_file *seq,
		struct f2fs_sb_info *sbi, struct gogeta_check_result *res)
{
	struct gogeta_meta *meta = &sbi->gogeta_meta;
	struct gogeta_revmap_entry *rev_entry;
	struct gogeta_revmap_snapshot *snapshot;
	unsigned long count = 0, pos = 0;
	unsigned long index;

	xa_lock(&meta->revmap);
	xa_for_each(&meta->revmap, index, rev_entry)
		count++;
	xa_unlock(&meta->revmap);

	if (!count)
		return;

	snapshot = f2fs_kvzalloc(sbi, array_size(count, sizeof(*snapshot)),
				 GFP_KERNEL);
	if (!snapshot) {
		gogeta_report_error(seq, res, "revmap_snapshot_nomem",
				    0, (struct gogeta_fp){ .value = 0 });
		return;
	}

	xa_lock(&meta->revmap);
	xa_for_each(&meta->revmap, index, rev_entry) {
		if (pos >= count)
			break;
		snapshot[pos].blocknr = (block_t)index;
		snapshot[pos].fp = rev_entry->fp;
		pos++;
	}
	xa_unlock(&meta->revmap);

	for (index = 0; index < pos; index++) {
		struct gogeta_rht_entry *rht_entry;
		struct gogeta_fp fp = snapshot[index].fp;
		block_t rev_block = snapshot[index].blocknr;
		block_t rht_block;
		s64 refcount;

		res->revmap_entries++;

		rcu_read_lock();
		rht_entry = rhashtable_lookup(&meta->rht, &fp,
					      gogeta_rht_params);
		if (!rht_entry) {
			rcu_read_unlock();
			gogeta_report_error(seq, res, "revmap_without_rht",
					    rev_block, fp);
			gogeta_check_sit_valid(seq, sbi, res, rev_block, fp);
			continue;
		}

		rht_block = le64_to_cpu(rht_entry->blocknr);
		refcount = atomic64_read(&rht_entry->refcount);
		rcu_read_unlock();

		if (rht_block != rev_block)
			gogeta_report_error(seq, res, "rht_block_mismatch",
					    rev_block, fp);
		if (refcount <= 0)
			gogeta_report_error(seq, res, "visible_nonpositive_refcount",
					    rev_block, fp);
		gogeta_check_sit_valid(seq, sbi, res, rev_block, fp);
	}

	kvfree(snapshot);
}

static void gogeta_check_rht_to_revmap(struct seq_file *seq,
		struct f2fs_sb_info *sbi, struct gogeta_check_result *res)
{
	struct gogeta_meta *meta = &sbi->gogeta_meta;
	struct rhashtable_iter iter;
	struct gogeta_rht_entry *rht_entry;

	rhashtable_walk_enter(&meta->rht, &iter);
	rhashtable_walk_start(&iter);
	while ((rht_entry = rhashtable_walk_next(&iter))) {
		struct gogeta_revmap_entry *rev_entry;
		struct gogeta_fp fp;
		block_t blocknr;
		s64 refcount;
		bool fp_mismatch = false;

		if (IS_ERR(rht_entry)) {
			if (PTR_ERR(rht_entry) == -EAGAIN)
				continue;
			gogeta_report_error(seq, res, "rht_walk_error",
					    0, (struct gogeta_fp){ .value = 0 });
			break;
		}

		fp = rht_entry->fp;
		blocknr = le64_to_cpu(rht_entry->blocknr);
		refcount = atomic64_read(&rht_entry->refcount);
		res->rht_entries++;

		if (refcount <= 0)
			gogeta_report_error(seq, res, "rht_nonpositive_refcount",
					    blocknr, fp);
		gogeta_check_rht_owners(seq, sbi, res, rht_entry, blocknr,
					fp, refcount);

		xa_lock(&meta->revmap);
		rev_entry = xa_load(&meta->revmap, blocknr);
		if (!rev_entry) {
			xa_unlock(&meta->revmap);
			gogeta_report_error(seq, res, "rht_without_revmap",
					    blocknr, fp);
			gogeta_check_sit_valid(seq, sbi, res, blocknr, fp);
			continue;
		}

		fp_mismatch = !gogeta_fp_equal(rev_entry->fp, fp);
		xa_unlock(&meta->revmap);

		if (fp_mismatch)
			gogeta_report_error(seq, res, "revmap_fp_mismatch",
					    blocknr, fp);
		gogeta_check_sit_valid(seq, sbi, res, blocknr, fp);
	}
	rhashtable_walk_stop(&iter);
	rhashtable_walk_exit(&iter);
}

static void gogeta_run_invariant_check(struct seq_file *seq,
		struct f2fs_sb_info *sbi, struct gogeta_check_result *res)
{
	memset(res, 0, sizeof(*res));

	down_write(&sbi->gogeta_meta.mapping_rwsem);
	gogeta_check_revmap_to_rht(seq, sbi, res);
	gogeta_check_rht_to_revmap(seq, sbi, res);
	up_write(&sbi->gogeta_meta.mapping_rwsem);
}

static void gogeta_print_common_stats(struct seq_file *seq,
		struct f2fs_sb_info *sbi, const struct gogeta_check_result *res)
{
	struct gogeta_meta *meta = &sbi->gogeta_meta;

	seq_printf(seq, "rht_entries=%lu\n", res->rht_entries);
	seq_printf(seq, "revmap_entries=%lu\n", res->revmap_entries);
	seq_printf(seq, "owner_entries=%lu\n", res->owner_entries);
	seq_printf(seq, "refcount_total=%lu\n", res->refcount_total);
	seq_printf(seq, "owner_errors=%lu\n", res->owner_errors);
	seq_printf(seq, "checked_sit_valid=%lu\n", res->sit_checked);
	seq_printf(seq, "errors=%lu\n", res->errors);
	seq_printf(seq, "gc_singleton_moves=%lld\n",
		   atomic64_read(&meta->gc_singleton_moves));
	seq_printf(seq, "gc_shared_moves=%lld\n",
		   atomic64_read(&meta->gc_shared_moves));
	seq_printf(seq, "gc_shared_owners_moved=%lld\n",
		   atomic64_read(&meta->gc_shared_owners_moved));
	seq_printf(seq, "gc_shared_retries=%lld\n",
		   atomic64_read(&meta->gc_shared_retries));
	seq_printf(seq, "gc_owner_resolve_misses=%lld\n",
		   atomic64_read(&meta->gc_owner_resolve_misses));
	seq_printf(seq, "gc_mapping_lock_retries=%lld\n",
		   atomic64_read(&meta->gc_mapping_lock_retries));
	seq_printf(seq, "gc_prepare_retries=%lld\n",
		   atomic64_read(&meta->gc_prepare_retries));
	seq_printf(seq, "gc_shared_rollbacks=%lld\n",
		   atomic64_read(&meta->gc_shared_rollbacks));
	seq_printf(seq, "gc_stale_summary_fallbacks=%lld\n",
		   atomic64_read(&meta->gc_stale_summary_fallbacks));
	seq_printf(seq, "rebuild_multi_pbn_repairs=%lld\n",
		   atomic64_read(&meta->rebuild_multi_pbn_repairs));
}

static int gogeta_check_invariants_show(struct seq_file *seq, void *v)
{
	struct f2fs_sb_info *sbi = seq->private;
	struct gogeta_check_result res;

	gogeta_run_invariant_check(seq, sbi, &res);

	if (res.errors)
		seq_puts(seq, "FAIL gogetafs invariants\n");
	else
		seq_puts(seq, "OK gogetafs invariants\n");
	gogeta_print_common_stats(seq, sbi, &res);

	return 0;
}

static int gogeta_stats_show(struct seq_file *seq, void *v)
{
	struct f2fs_sb_info *sbi = seq->private;
	struct gogeta_check_result res;

	gogeta_run_invariant_check(NULL, sbi, &res);

	gogeta_print_common_stats(seq, sbi, &res);

	return 0;
}

static int gogeta_check_invariants_open(struct inode *inode, struct file *file)
{
	return single_open(file, gogeta_check_invariants_show,
			   inode->i_private);
}

static int gogeta_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, gogeta_stats_show, inode->i_private);
}

static const struct file_operations gogeta_check_invariants_fops = {
	.owner = THIS_MODULE,
	.open = gogeta_check_invariants_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static const struct file_operations gogeta_stats_fops = {
	.owner = THIS_MODULE,
	.open = gogeta_stats_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

void __init gogeta_debugfs_init(void)
{
	gogeta_debugfs_root = debugfs_create_dir("gogetafs", NULL);
	if (IS_ERR(gogeta_debugfs_root))
		gogeta_debugfs_root = NULL;
}

void gogeta_debugfs_exit(void)
{
	debugfs_remove_recursive(gogeta_debugfs_root);
	gogeta_debugfs_root = NULL;
}

int gogeta_debugfs_register(struct f2fs_sb_info *sbi)
{
	struct dentry *dir;
	char name[32];

	if (!gogeta_debugfs_root)
		return 0;

	snprintf(name, sizeof(name), "%s", sbi->sb->s_id);
	dir = debugfs_create_dir(name, gogeta_debugfs_root);
	if (IS_ERR_OR_NULL(dir)) {
		sbi->gogeta_meta.debugfs_dir = NULL;
		return dir ? PTR_ERR(dir) : -ENOMEM;
	}

	sbi->gogeta_meta.debugfs_dir = dir;
	debugfs_create_file("check_invariants", 0444, dir, sbi,
			    &gogeta_check_invariants_fops);
	debugfs_create_file("stats", 0444, dir, sbi, &gogeta_stats_fops);

	return 0;
}

void gogeta_debugfs_unregister(struct f2fs_sb_info *sbi)
{
	debugfs_remove_recursive(sbi->gogeta_meta.debugfs_dir);
	sbi->gogeta_meta.debugfs_dir = NULL;
}
