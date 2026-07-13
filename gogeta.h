#ifndef __GOGETA_H
#define __GOGETA_H

#include <linux/rhashtable.h>

#include "fingerprint.h"

struct gogeta_owner_key {
	u32 ino;
	u32 nid;
	unsigned int nofs;
	unsigned short ofs_in_node;
};

struct gogeta_owner {
	struct hlist_node node;
	struct gogeta_owner_key key;
};

// FP to PBN mapping
struct gogeta_rht_entry {
	struct rhash_head node;
	struct gogeta_fp fp;
	__le64 blocknr;
	atomic64_t refcount;
    // TODO: prefetch
	// Lowest 3 bits are unsigned trust degree (<= 7). Initially 4.
	// For each result matching the hint, the trust degree += 1
	// For each result mismatching the hint, the trust degree -= 2.
	// If the resulting trust degree < 0, then the offset is updated.
	// If the trust degree < 4, then the hint is not taken.
	atomic64_t next_hint;
	spinlock_t owner_lock;
	struct gogeta_owner first_owner;
	struct hlist_head extra_owners;
	unsigned int owner_count;
	bool first_owner_valid;
	bool relocating;
};

struct gogeta_revmap_entry {
	// struct rb_node node;
	__le64 blocknr;
	struct gogeta_fp fp;
};

#ifdef GOGETA_DEBUG_TRACE
#define gogeta_dbg_track_block(blkaddr) \
	((blkaddr) == 528387 || (blkaddr) == 20931)
#define gogeta_dbg_track_fp(fp) \
	((fp).value == 0x1ccd96e66c724bcfULL || \
	 (fp).value == 0xba37060990eb4b60ULL)
#define gogeta_dbg_track_entry(entry) \
	((entry) && (gogeta_dbg_track_fp((entry)->fp) || \
		     gogeta_dbg_track_block(le64_to_cpu((entry)->blocknr))))
#define gogeta_dbg_warn(sbi, fmt, ...) \
	f2fs_warn(sbi, fmt, ##__VA_ARGS__)
#define gogeta_dbg_info(sbi, fmt, ...) \
	f2fs_info(sbi, fmt, ##__VA_ARGS__)
#define gogeta_dbg_stack() dump_stack()
#else
#define gogeta_dbg_track_block(blkaddr) false
#define gogeta_dbg_track_fp(fp) false
#define gogeta_dbg_track_entry(entry) false
#define gogeta_dbg_warn(sbi, fmt, ...) do { } while (0)
#define gogeta_dbg_info(sbi, fmt, ...) do { } while (0)
#define gogeta_dbg_stack() do { } while (0)
#endif

extern const struct rhashtable_params gogeta_rht_params;

#endif
