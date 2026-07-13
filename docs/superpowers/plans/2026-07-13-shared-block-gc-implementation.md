# GogetaFS Shared-Block GC Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Allow Gogeta-managed data blocks to be relocated by F2FS GC at any positive refcount while preserving every LFP owner, refcount, revmap, rht, extent-cache, SIT, and remount invariant.

**Architecture:** Add a runtime owner index to each FP-to-PBN entry, rebuild it from persistent LFP metadata, and serialize multi-owner relocation against ordinary LFP changes with a Gogeta mapping rwsem. Shared GC resolves live owners independently of the original F2FS summary, writes one replacement block, updates every owner, commits runtime indexes, and invalidates the old PBN once. Recovery groups all owners by FP and repairs mixed-PBN states left by interrupted relocation.

**Tech Stack:** Linux 5.4 F2FS kernel module, rhashtable, xarray/xatable, hlist, slab cache, rwsem/spinlock, debugfs, Bash/Python DevTests, local x86 FEMU, 5.4.0-216-generic guest kernel.

---

## Repository And File Map

GogetaFS implementation repository: `/home/sean/codexproj/GogetaFS`, branch `main-dev`.

- `gogeta.h`: owner key, owner object, rht-entry owner fields, debug/test compile switches.
- `f2fs.h`: `gogeta_meta` locks/caches/counters and exported Gogeta APIs.
- `gogeta_owner.c`: owner-set allocation, add/remove/snapshot/validation helpers.
- `gogeta.c`: refcount transitions, metadata rebuild, revmap/rht/xatable relocation commit.
- `data.c`: LFP snapshot helper and mapping-lock boundary around data writeback.
- `segment.c`: normal OPU owner transition and delayed old-block release.
- `file.c`, `recovery.c`: truncate, range operation, and recovery owner removal/update calls.
- `gc.c`: Gogeta-aware victim owner resolution and shared-block relocation.
- `gogeta_debug.c`: owner invariants, GC counters, and test-only fault injection endpoint.
- `Makefile`: compile `gogeta_owner.o`; add optional `GOGETA_TEST_CFLAGS`.

Development test repository: `/home/sean/GogetaFS-DevTests`, branch `main`.

- `lib/gc_workload.sh`: Gogeta stats snapshots and shared-move assertions.
- `cases/gc/002_dense_gc_shared.sh`: existing dense shared-block regression.
- `cases/gc/003_cross_inode_shared_move.sh`: deterministic cross-inode relocation.
- `cases/gc/004_stale_summary_owner.sh`: delete original summary owner before GC.
- `cases/gc/005_shared_move_rollback.sh`: test-only relocation fault and rollback.
- `cases/remount_rebuild/003_shared_owner_rebuild.sh`: owner index rebuild after remount.
- `cases/remount_rebuild/004_prepare_multi_pbn.sh`: prepare a test-only persisted mixed-PBN state.
- `host/run_multi_pbn_recovery.sh`: terminate and restart FEMU around the prepared mixed-PBN state.
- `cases/stress/002_concurrent_shared_gc.sh`: owner churn concurrent with GC.
- `cases/replay_gc/003_shared_anchor_replay_gc.sh`: trace replay with known shared anchors.
- `invariants/check_gogeta_debugfs.sh`: require owner/refcount checks in reports.
- `docs/gogetafs-debugfs-contract.md`: document new fields and test-only control.

Do not modify `/home/sean/codexproj/GogetaFS-Tests`.

### Task 1: Add Failing Shared-Move Observability Tests

**Files:**
- Modify: `/home/sean/GogetaFS-DevTests/lib/gc_workload.sh`
- Modify: `/home/sean/GogetaFS-DevTests/cases/gc/002_dense_gc_shared.sh`
- Create: `/home/sean/GogetaFS-DevTests/cases/gc/003_cross_inode_shared_move.sh`
- Modify: `/home/sean/GogetaFS-DevTests/docs/gogetafs-debugfs-contract.md`

- [ ] **Step 1: Add a Gogeta stats snapshot helper**

Append these interfaces to `lib/gc_workload.sh`:

```bash
gogeta_meta_stat_snapshot() {
    local endpoints=()
    local endpoint

    mapfile -t endpoints < <(
        find /sys/kernel/debug/gogetafs -maxdepth 2 -type f -name stats 2>/dev/null | sort
    )
    [[ ${#endpoints[@]} -gt 0 ]] || return 77

    for endpoint in "${endpoints[@]}"; do
        awk -F= '
            $1 ~ /^(gc_singleton_moves|gc_shared_moves|gc_shared_owners_moved|gc_shared_retries|gc_shared_rollbacks|gc_stale_summary_fallbacks|rebuild_multi_pbn_repairs)$/ {
                totals[$1] += $2
            }
            END {
                for (key in totals)
                    printf "%s=%d\n", key, totals[key]
            }
        ' "$endpoint"
    done | awk -F= '{ totals[$1] += $2 } END { for (key in totals) printf "%s=%d\n", key, totals[key] }' | sort
}

gogeta_assert_stat_increased() {
    local before="$1"
    local after="$2"
    local key="$3"
    local old new

    old="$(gogeta_gc_stat_value "$before" "$key")"
    new="$(gogeta_gc_stat_value "$after" "$key")"
    if (( new <= old )); then
        echo "$key did not increase: before=$old after=$new" >&2
        return 1
    fi
}
```

- [ ] **Step 2: Strengthen the existing dense shared case**

In `cases/gc/002_dense_gc_shared.sh`, capture Gogeta stats before pressure and after `gogeta_assert_gc_happened`, then assert both `gc_shared_moves` and `gc_shared_owners_moved` increased. Preserve the Python content model and remount checks.

```bash
meta_before="$(mktemp)"
meta_after="$(mktemp)"
trap 'rm -f "$gc_before" "$meta_before" "$meta_after"' EXIT
gogeta_meta_stat_snapshot > "$meta_before"

gogeta_gc_pressure_cycle "$work/fill" "$GOGETA_GC_MIN_FREE_MB" 2 \
    "$GOGETA_GC_FILL_FILES" "$GOGETA_GC_FILL_FILE_MB" "$((GOGETA_GC_SEED + 1000))"
gogeta_assert_gc_happened "$gc_before"
gogeta_meta_stat_snapshot > "$meta_after"
gogeta_assert_stat_increased "$meta_before" "$meta_after" gc_shared_moves
gogeta_assert_stat_increased "$meta_before" "$meta_after" gc_shared_owners_moved
```

- [ ] **Step 3: Add a deterministic cross-inode shared case**

Create `cases/gc/003_cross_inode_shared_move.sh`. It must create at least 64 files containing the same 16 deterministic 4 KiB blocks, delete one quarter of the files, trigger two GC pressure cycles, compare every survivor against a saved SHA-256 manifest, require `gc_shared_moves` to increase, remount, and compare the manifest again. Use the existing `gogeta_check_invariants`, `gogeta_gc_pressure_cycle`, and `gogeta_remount_smoke` helpers.

The case metadata must be:

```bash
export GOGETA_CASE_NAME=gc_cross_inode_shared_move
export GOGETA_CASE_TIER=gc
export GOGETA_CASE_TAGS="gc shared cross-inode refcount sit remount"
export GOGETA_CASE_EXPECTED_STATUS=pass
```

- [ ] **Step 4: Document the required counters**

Add the seven counter names from `gogeta_meta_stat_snapshot()` to `docs/gogetafs-debugfs-contract.md`, with the rule that GC cases fail if the expected counter is absent or unchanged.

- [ ] **Step 5: Run the tests and verify the expected failure**

Run inside the existing FEMU workflow:

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_case.sh cases/gc/002_dense_gc_shared.sh
./host/run_case.sh cases/gc/003_cross_inode_shared_move.sh
```

Expected: both cases fail because current `stats` lacks `gc_shared_moves`, or because shared blocks are skipped by `refcount != 1`. Content and existing invariant checks must not fail before the new assertion.

- [ ] **Step 6: Commit the red tests in DevTests**

```bash
git -C /home/sean/GogetaFS-DevTests add lib/gc_workload.sh cases/gc/002_dense_gc_shared.sh cases/gc/003_cross_inode_shared_move.sh docs/gogetafs-debugfs-contract.md
git -C /home/sean/GogetaFS-DevTests commit -m "test: require observable shared-block GC moves"
```

### Task 2: Implement The Owner-Set Primitive

**Files:**
- Modify: `gogeta.h`
- Modify: `f2fs.h`
- Create: `gogeta_owner.c`
- Modify: `gogeta.c`
- Modify: `Makefile`

- [ ] **Step 1: Define owner identity and storage**

Add these types to `gogeta.h`, preserving the user's existing comment-only change in that file:

```c
struct gogeta_owner_key {
	nid_t ino;
	nid_t nid;
	unsigned int nofs;
	unsigned short ofs_in_node;
};

struct gogeta_owner {
	struct hlist_node node;
	struct gogeta_owner_key key;
};
```

Extend `struct gogeta_rht_entry` with:

```c
	spinlock_t owner_lock;
	struct gogeta_owner first_owner;
	struct hlist_head extra_owners;
	unsigned int owner_count;
	bool first_owner_valid;
	bool relocating;
```

- [ ] **Step 2: Add owner cache, serialization, and counters**

Extend `struct gogeta_meta` in `f2fs.h` with:

```c
	struct kmem_cache *owner_cache;
	struct rw_semaphore mapping_rwsem;
	atomic64_t gc_singleton_moves;
	atomic64_t gc_shared_moves;
	atomic64_t gc_shared_owners_moved;
	atomic64_t gc_shared_retries;
	atomic64_t gc_shared_rollbacks;
	atomic64_t gc_stale_summary_fallbacks;
	atomic64_t rebuild_multi_pbn_repairs;
```

- [ ] **Step 3: Declare focused owner APIs**

Declare these functions in `f2fs.h`:

```c
bool gogeta_owner_key_equal(const struct gogeta_owner_key *a,
			    const struct gogeta_owner_key *b);
void gogeta_owner_entry_init(struct gogeta_rht_entry *entry);
void gogeta_owner_entry_destroy(struct gogeta_meta *meta,
				struct gogeta_rht_entry *entry);
int gogeta_owner_add(struct gogeta_meta *meta,
		     struct gogeta_rht_entry *entry,
		     const struct gogeta_owner_key *key, gfp_t gfp);
int gogeta_owner_remove(struct gogeta_meta *meta,
			struct gogeta_rht_entry *entry,
			const struct gogeta_owner_key *key);
int gogeta_owner_snapshot(struct gogeta_rht_entry *entry,
			  struct gogeta_owner_key **owners,
			  unsigned int *owner_count);
void gogeta_owner_snapshot_free(struct gogeta_owner_key *owners);
```

- [ ] **Step 4: Implement owner operations in `gogeta_owner.c`**

Implement the declared operations with these exact rules:

- Reject a duplicate key with `-EEXIST`.
- Keep the first owner in `entry->first_owner`.
- Allocate only the second and later owners from `meta->owner_cache`.
- On removal of the first owner, promote one extra owner into the inline slot.
- Return `-ENOENT` when removing an unknown key.
- `gogeta_owner_snapshot()` allocates a flat key array with `kvmalloc_array(..., GFP_NOFS)` and verifies the copied count equals `entry->owner_count`; return `-EUCLEAN` on mismatch.
- Hold `entry->owner_lock` only while inspecting or changing the hlist; do not allocate with the spinlock held.
- Require snapshot callers to hold `meta->mapping_rwsem` for write or to execute during single-threaded mount rebuild, so `owner_count` cannot change between allocation and copy.

- [ ] **Step 5: Initialize and destroy owner state**

In `gogeta_meta_alloc()`, create `owner_cache`, initialize `mapping_rwsem`, and zero all seven counters. In every rht-entry constructor, call `gogeta_owner_entry_init()`. In every final rht-entry destruction path, call `gogeta_owner_entry_destroy()` before freeing the entry. Destroy `owner_cache` after all rht entries have been drained.

- [ ] **Step 6: Compile on the target guest kernel**

```bash
cd /home/ubuntu/GogetaFS
make clean
make -C /lib/modules/5.4.0-216-generic/build M="$PWD" modules -j"$(nproc)" > ~/gogeta-owner-build.log 2>&1
tail -80 ~/gogeta-owner-build.log
```

Expected: `f2fs.ko` is produced and the build log contains no error. The shared-GC tests remain red because no mapping path has added owners yet.

- [ ] **Step 7: Commit the owner primitive**

```bash
git add Makefile gogeta.h f2fs.h gogeta.c gogeta_owner.c
git commit -m "gogeta: add runtime owner-set primitive"
```

### Task 3: Rebuild Owners And Expose Invariants

**Files:**
- Modify: `gogeta.c`
- Modify: `gogeta_debug.c`
- Modify: `/home/sean/GogetaFS-DevTests/cases/remount_rebuild/001_runtime_metadata_rebuild.sh`
- Create: `/home/sean/GogetaFS-DevTests/cases/remount_rebuild/003_shared_owner_rebuild.sh`

- [ ] **Step 1: Add a key constructor for node entries**

Add this helper to `gogeta.c`:

```c
static struct gogeta_owner_key gogeta_owner_key_from_node(struct page *node_page,
						   unsigned int ofs_in_node)
{
	return (struct gogeta_owner_key) {
		.ino = ino_of_node(node_page),
		.nid = nid_of_node(node_page),
		.nofs = ofs_of_node(node_page),
		.ofs_in_node = ofs_in_node,
	};
}
```

- [ ] **Step 2: Make rebuild count every owner of the canonical PBN**

Change `gogeta_rebuild_upsert_block()` to accept `const struct gogeta_owner_key *owner`. For a repeated `(FP, PBN)`, add the owner and increment refcount exactly once. For the first `(FP, PBN)`, initialize rht/revmap/xatable, add the owner, then set refcount to 1. Keep the existing non-canonical-PBN behavior temporarily, but do not count a skipped PBN as an owner in this task.

Use this invariant before returning success:

```c
if (atomic64_read(&rht_entry->refcount) != rht_entry->owner_count)
	return -EUCLEAN;
```

- [ ] **Step 3: Pass owner keys from `gogeta_rebuild_node_page()`**

For each valid LFP entry, construct the owner key using `i - base` as `ofs_in_node`, then pass it to `gogeta_rebuild_upsert_block()`.

- [ ] **Step 4: Extend debugfs invariant output**

Add `owner_entries`, `refcount_total`, and `owner_errors` to `struct gogeta_check_result`. During rht walk, snapshot owners and verify:

```text
owner_count == refcount
every owner node page exists
owner offset is in range
node blocknr == rht blocknr
node fp == rht fp
```

Print these stable keys from both `check_invariants` and `stats`:

```text
owner_entries=<number>
refcount_total=<number>
owner_errors=<number>
gc_singleton_moves=<number>
gc_shared_moves=<number>
gc_shared_owners_moved=<number>
gc_shared_retries=<number>
gc_shared_rollbacks=<number>
gc_stale_summary_fallbacks=<number>
rebuild_multi_pbn_repairs=<number>
```

Take `down_write(&meta->mapping_rwsem)` around the complete invariant snapshot and release it before returning from debugfs. This prevents the checker from reporting the temporary interval between a normal node update and its owner/refcount update.

- [ ] **Step 5: Add the owner rebuild test**

Create `cases/remount_rebuild/003_shared_owner_rebuild.sh`. Write 32 identical files and perform one remount so the new rebuild path constructs owner state. Read `refcount_total` and `owner_entries`, perform a second remount with `mode=lfs`, and require both totals to remain equal and nonzero. Verify all file contents after both remounts. Owner deletion transitions remain covered by the existing unit_ext cases after Task 4.

- [ ] **Step 6: Run focused rebuild tests**

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_case.sh cases/remount_rebuild/001_runtime_metadata_rebuild.sh
./host/run_case.sh cases/remount_rebuild/003_shared_owner_rebuild.sh
```

Expected: runtime metadata rebuild passes. The new owner test passes after remount; it may fail during deletion until Task 4 maintains owners on normal IO.

- [ ] **Step 7: Commit source and tests separately**

```bash
git -C /home/sean/codexproj/GogetaFS add gogeta.c gogeta_debug.c
git -C /home/sean/codexproj/GogetaFS commit -m "gogeta: rebuild and validate LFP owners"

git -C /home/sean/GogetaFS-DevTests add cases/remount_rebuild/001_runtime_metadata_rebuild.sh cases/remount_rebuild/003_shared_owner_rebuild.sh
git -C /home/sean/GogetaFS-DevTests commit -m "test: verify shared owner rebuild"
```

### Task 4: Maintain Owners On Ordinary LFP Changes

**Files:**
- Modify: `f2fs.h`
- Modify: `data.c`
- Modify: `segment.c`
- Modify: `gogeta.c`
- Modify: `file.c`
- Modify: `recovery.c`
- Modify: `/home/sean/GogetaFS-DevTests/invariants/check_gogeta_debugfs.sh`

- [ ] **Step 1: Add LFP and owner-key snapshot helpers**

Declare and implement:

```c
void gogeta_get_lfp(struct dnode_of_data *dn, block_t *blkaddr,
		    struct gogeta_fp *fp);
struct gogeta_owner_key gogeta_owner_key_from_dnode(struct dnode_of_data *dn);
```

`gogeta_get_lfp()` must use the same inode-extra-attribute base calculation as `__set_data_blkaddr()`. `gogeta_owner_key_from_dnode()` records `ino`, `nid`, `ofs_of_node(dn->node_page)`, and `dn->ofs_in_node`.

- [ ] **Step 2: Change release to identify the logical owner**

Replace the old release API with:

```c
int gogeta_release_old_block(struct dnode_of_data *dn,
			     block_t old_blkaddr,
			     struct gogeta_fp old_fp);
```

For regular files, resolve rht by old FP, verify its canonical PBN equals old PBN, remove the exact owner, decrement refcount, and invalidate SIT only when the resulting refcount is zero. If owner removal fails, do not decrement refcount or SIT.

- [ ] **Step 3: Add owners when dedup selects a block**

In both the unique-block and duplicate-hit paths, add `gogeta_owner_key_from_dnode(dn)` to the selected rht entry in the same critical section as refcount creation/increment. If owner addition fails, undo the refcount change and return the error before the node entry is updated.

Add `bool gogeta_same_owner` to `struct f2fs_io_info`. Before incrementing a duplicate-hit refcount, compare the current node entry and owner key with the selected `(PBN, FP)`. When they are identical, set `gogeta_same_owner = true` and perform neither owner addition nor refcount increment. This is a logical rewrite of the same mapping, not a new reference.

- [ ] **Step 4: Serialize the normal OPU transition**

In `f2fs_do_write_data_page()`, acquire `down_read(&sbi->gogeta_meta.mapping_rwsem)` before `f2fs_get_dnode_of_data()` for regular-file OPU, and release it after `f2fs_update_data_blkaddr()` and `gogeta_release_old_block()` complete on every exit path. Do not acquire this lock for non-regular data.

In `f2fs_outplace_write_data()`, snapshot old FP before dedup changes `dn->fp`:

```c
block_t old_blkaddr;
struct gogeta_fp old_fp;

gogeta_get_lfp(dn, &old_blkaddr, &old_fp);
/* dedup and f2fs_update_data_blkaddr() */
if (!fio->gogeta_same_owner)
	gogeta_release_old_block(dn, old_blkaddr, old_fp);
```

- [ ] **Step 5: Convert every release call site**

Update all current callers in `file.c` and `segment.c` to pass the dnode and the FP read from the old node entry before modifying it. Acquire the Gogeta mapping read lock before dnode lookup in truncate, zero-range, atomic revoke, and recovery replacement paths, and release it after owner/refcount/LFP changes.

After conversion, this command must print only the new three-argument calls:

```bash
rg -n 'gogeta_release_old_block\(' file.c segment.c recovery.c gogeta.c
```

- [ ] **Step 6: Run ordinary refcount tests**

Before running the suites, update `invariants/check_gogeta_debugfs.sh` so a report fails when `owner_errors` is absent or nonzero, while preserving exit 77 when the endpoint itself is absent. At this point all normal owner transitions are implemented, so the check applies to every case.

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_suite.sh unit
./host/run_suite.sh unit_ext
./host/run_case.sh cases/remount_rebuild/003_shared_owner_rebuild.sh
```

Expected: all existing unit and unit_ext cases pass; `owner_errors=0` after every case and after remount.

- [ ] **Step 7: Commit the ordinary IO lifecycle**

```bash
git add f2fs.h data.c segment.c gogeta.c file.c recovery.c
git commit -m "gogeta: track owners across LFP updates"

git -C /home/sean/GogetaFS-DevTests add invariants/check_gogeta_debugfs.sh
git -C /home/sean/GogetaFS-DevTests commit -m "test: require owner invariants"
```

### Task 5: Resolve Gogeta Owners Before F2FS Summary Validation

**Files:**
- Modify: `f2fs.h`
- Modify: `gogeta.c`
- Modify: `gc.c`
- Create: `/home/sean/GogetaFS-DevTests/cases/gc/004_stale_summary_owner.sh`

- [ ] **Step 1: Export a validated owner resolver**

Add this API:

```c
int gogeta_gc_resolve_owner(struct f2fs_sb_info *sbi, block_t blkaddr,
			    struct gogeta_fp *fp,
			    struct gogeta_owner_key *owner);
```

It must take the Gogeta mapping read lock, resolve revmap and rht, snapshot owners, and inspect candidate node pages until it finds `(blkaddr, fp)` at the recorded offset. It does not alter the owner set during discovery. Return `-ENOENT` when the PBN is not Gogeta-owned, `-EAGAIN` when no current owner validates, and `-EUCLEAN` for rht/revmap conflicts.

- [ ] **Step 2: Branch before `is_alive()` in `gc_data_segment()`**

For every SIT-valid PBN, call `gogeta_block_owned()` before `is_alive()`. A Gogeta-owned block obtains `dni.ino`, `nofs`, and `ofs_in_node` from the validated owner key. Compare it with the summary owner and increment `gc_stale_summary_fallbacks` when the summary no longer identifies the chosen live owner. A non-Gogeta block retains the original summary and `is_alive()` flow.

The selected owner must feed phases 2 through 4, including inode readahead, `f2fs_iget()`, bidx calculation, and `move_gogeta_data_page()`.

- [ ] **Step 3: Add the stale-summary test**

Create `cases/gc/004_stale_summary_owner.sh` with this sequence:

```text
write original.bin and 31 byte-identical aliases
fsync all files
delete original.bin
sync and check invariants
apply GC pressure
require gc_stale_summary_fallbacks and gc_shared_moves to increase
verify aliases
remount and verify aliases again
```

- [ ] **Step 4: Run the new test to isolate the remaining failure**

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_case.sh cases/gc/004_stale_summary_owner.sh
```

Expected before Task 6: owner resolution reaches the Gogeta path and increments the stale-summary counter, but shared relocation still returns `-EAGAIN` at the refcount check.

- [ ] **Step 5: Commit discovery changes and the test separately**

```bash
git -C /home/sean/codexproj/GogetaFS add f2fs.h gogeta.c gc.c
git -C /home/sean/codexproj/GogetaFS commit -m "gogeta: resolve live GC owners without summary"

git -C /home/sean/GogetaFS-DevTests add cases/gc/004_stale_summary_owner.sh
git -C /home/sean/GogetaFS-DevTests commit -m "test: cover stale shared-block summary owners"
```

### Task 6: Relocate Every Owner Of A Shared Block

**Files:**
- Modify: `f2fs.h`
- Modify: `gogeta.c`
- Modify: `gc.c`
- Modify: `segment.c`

- [ ] **Step 1: Replace prepare/commit signatures with a move context**

Define in `f2fs.h`:

```c
struct gogeta_gc_move {
	struct gogeta_rht_entry *entry;
	struct gogeta_owner_key *owners;
	unsigned int owner_count;
	struct gogeta_fp fp;
	block_t old_blkaddr;
	block_t new_blkaddr;
};

int gogeta_gc_prepare_move(struct f2fs_sb_info *sbi, block_t old_blkaddr,
			   struct gogeta_gc_move *move);
int gogeta_gc_commit_move(struct f2fs_sb_info *sbi,
			  struct gogeta_gc_move *move);
void gogeta_gc_abort_move(struct f2fs_sb_info *sbi,
			  struct gogeta_gc_move *move);
```

Prepare requires `refcount > 0`, `owner_count == refcount`, canonical PBN equality, and a validated owner snapshot. Remove both `refcount != 1` checks.

Acquire `down_write(&sbi->gogeta_meta.mapping_rwsem)` before locking the selected data page or fetching its dnode, and hold it through physical copy, all owner changes, runtime-index commit, SIT invalidation, and rollback. Re-resolve the selected owner after acquiring the write lock; a phase-2 discovery result is only a candidate.

- [ ] **Step 2: Preserve old SIT validity during the physical copy**

Set `fio.gogeta_skip_old_blkaddr_release = true` before `do_write_page()` in `move_gogeta_data_page()`. Verify [segment.c](/home/sean/codexproj/GogetaFS/segment.c:3146) therefore performs new `SIT +1` without old `SIT -1`.

- [ ] **Step 3: Update all owner node entries**

For each owner snapshot:

1. `f2fs_iget()` the recorded inode.
2. Compute bidx with `f2fs_start_bidx_of_node(owner.nofs, inode) + owner.ofs_in_node`.
3. Fetch the dnode and verify ino, nid, nofs, offset, old PBN, and FP.
4. Set `dn.fp = move->fp` and call `f2fs_update_data_blkaddr(&dn, move->new_blkaddr)`.
5. Let `f2fs_update_extent_cache()` replace the exact logical extent entry.
6. Record the owner as updated for rollback.

Do not mutate owner keys or refcount; only their node PBN changes.

- [ ] **Step 4: Commit all runtime indexes**

Under their existing locks, perform:

```text
revmap[new] = rev_entry
erase revmap[old]
xatable[new] = rht_entry
erase xatable[old]
rev_entry.blocknr = new
rht_entry.blocknr = new
```

Reject a pre-existing new-PBN slot and restore the old slots before returning an error. After all indexes commit, call `f2fs_invalidate_blocks_raw(sbi, old_blkaddr)` exactly once.

- [ ] **Step 5: Implement rollback**

If any owner or index update fails, update every already-changed owner from new PBN back to old PBN, restore extent cache through the same dnode API, restore old runtime-index slots, and invalidate new PBN once. Increment `gc_shared_rollbacks`; leave old PBN SIT-valid.

- [ ] **Step 6: Count successful moves**

On success, increment `gc_singleton_moves` for one owner or `gc_shared_moves` plus `gc_shared_owners_moved += owner_count` for multiple owners. Increment `gc_shared_retries` for transient owner changes and allocation retries.

- [ ] **Step 7: Run deterministic GC tests**

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_case.sh cases/gc/001_dense_gc_singleton.sh
./host/run_case.sh cases/gc/002_dense_gc_shared.sh
./host/run_case.sh cases/gc/003_cross_inode_shared_move.sh
./host/run_case.sh cases/gc/004_stale_summary_owner.sh
```

Expected: all four cases pass, `gc_shared_moves > 0`, `gc_shared_owners_moved > gc_shared_moves`, content survives remount, and `errors=0 owner_errors=0`.

- [ ] **Step 8: Commit shared relocation**

```bash
git add f2fs.h gogeta.c gc.c segment.c
git commit -m "gogeta: relocate shared blocks during GC"
```

### Task 7: Add Controlled Rollback Testing

**Files:**
- Modify: `gogeta.h`
- Modify: `f2fs.h`
- Modify: `gogeta_debug.c`
- Modify: `gc.c`
- Modify: `Makefile`
- Create: `/home/sean/GogetaFS-DevTests/cases/gc/005_shared_move_rollback.sh`

- [ ] **Step 1: Add a test-only compile switch and fault stages**

Add to `Makefile`:

```make
# Enable controlled GC failure points with:
# make GOGETA_TEST_CFLAGS=-DGOGETA_GC_TEST
ccflags-y += $(GOGETA_TEST_CFLAGS)
```

Under `#ifdef GOGETA_GC_TEST`, define stages `GOGETA_GC_FAIL_NONE`, `GOGETA_GC_FAIL_AFTER_WRITE`, `GOGETA_GC_FAIL_AFTER_FIRST_OWNER`, `GOGETA_GC_FAIL_BEFORE_INDEX_COMMIT`, and `GOGETA_GC_LEAVE_MIXED_AFTER_FIRST_OWNER`. Store the selected stage in `gogeta_meta` as an atomic integer.

- [ ] **Step 2: Add a debugfs control available only in test builds**

Create writable `/sys/kernel/debug/gogetafs/<dev>/gc_fail_stage`. Accept only integer stages 0 through 4 and return `-EINVAL` otherwise. A nonzero stage is consumed once with `atomic_xchg(..., GOGETA_GC_FAIL_NONE)` so unrelated future GC blocks are unaffected.

- [ ] **Step 3: Inject failures at three rollback boundaries**

In `move_gogeta_data_page()`, return `-EIO` through the common rollback path after new-block write, after the first owner update, and immediately before runtime-index commit when the selected test stage matches.

Stage 4 is restricted to the recovery test: after the first owner update, leave both old and new PBN SIT-valid, keep runtime rht/revmap canonical at old PBN, set the rht entry's `relocating` flag so later GC attempts skip it, skip rollback, and return `-EINPROGRESS`. This deliberately creates a recoverable mixed-PBN state after the GC call returns, allowing the guest to run `sync` before host-side termination. Production builds contain neither the stage nor the writable endpoint.

- [ ] **Step 4: Add rollback regression coverage**

Create `cases/gc/005_shared_move_rollback.sh`. For each stage 1 through 3, create a fresh shared dataset, write the stage to debugfs, force GC, require `gc_shared_rollbacks` to increase, verify all file hashes, run invariants, remount, and verify hashes again.

- [ ] **Step 5: Run with test flags**

Build the guest module with:

```bash
make clean
make GOGETA_TEST_CFLAGS=-DGOGETA_GC_TEST -j"$(nproc)" > ~/gogeta-gc-test-build.log 2>&1
```

Then run:

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_case.sh cases/gc/005_shared_move_rollback.sh
```

Expected: three injected failures are observed, all content and invariants pass, and the filesystem remains read-write after each remount.

- [ ] **Step 6: Commit source and test changes separately**

```bash
git -C /home/sean/codexproj/GogetaFS add Makefile gogeta.h f2fs.h gogeta_debug.c gc.c
git -C /home/sean/codexproj/GogetaFS commit -m "test: add controlled shared-GC rollback faults"

git -C /home/sean/GogetaFS-DevTests add cases/gc/005_shared_move_rollback.sh
git -C /home/sean/GogetaFS-DevTests commit -m "test: verify shared-GC rollback"
```

### Task 8: Repair Mixed-PBN Owners During Rebuild

**Files:**
- Modify: `gogeta.c`
- Modify: `gogeta_debug.c`
- Create: `/home/sean/GogetaFS-DevTests/cases/remount_rebuild/004_prepare_multi_pbn.sh`
- Create: `/home/sean/GogetaFS-DevTests/host/run_multi_pbn_recovery.sh`

- [ ] **Step 1: Change rebuild into collect and materialize passes**

During the first node scan, collect every nonempty LFP as:

```c
struct gogeta_rebuild_owner {
	struct list_head list;
	struct gogeta_fp fp;
	block_t blocknr;
	struct gogeta_owner_key owner;
};
```

Group records by FP in a temporary rhashtable. Do not reject or skip an owner only because another PBN already exists for the FP.

- [ ] **Step 2: Select and validate a canonical copy**

For each FP group, choose a PBN that is in range and SIT-valid. If multiple candidates are valid, read each candidate block and recompute the fingerprint; reject a content mismatch with `-EUCLEAN`. Choose the first validated PBN as canonical.

- [ ] **Step 3: Repair non-canonical node entries**

For every owner pointing to another validated PBN, fetch its dnode, confirm the stored FP, update the PBN to canonical, and update its extent cache. Increment `rebuild_multi_pbn_repairs` per repaired owner. Count all group owners into the canonical rht entry's refcount and owner set.

After no owner references an extra PBN, invalidate each extra SIT-valid PBN once. Build only the canonical revmap and xatable entries.

- [ ] **Step 4: Create a guest preparation case**

Create `cases/remount_rebuild/004_prepare_multi_pbn.sh`. Build with `GOGETA_GC_TEST`, create shared data and a hash manifest, select `GOGETA_GC_LEAVE_MIXED_AFTER_FIRST_OWNER`, trigger GC, require the stage to be consumed, then run `sync`. Copy the manifest outside the tested mount before returning. Do not run invariants in this preparation case because its expected output is a deliberately inconsistent runtime mapping.

- [ ] **Step 5: Add host-side crash and restart orchestration**

Create `host/run_multi_pbn_recovery.sh` with this order:

```text
start FEMU and load the GOGETA_GC_TEST main-dev module
run 004_prepare_multi_pbn.sh over SSH
send SIGKILL to the QEMU PID in results/femu.pid without guest unmount
restart FEMU and wait asynchronously for SSH
reload the same main-dev GOGETA_GC_TEST module
mount the existing NVMe image without mkfs
verify the saved manifest
require rebuild_multi_pbn_repairs > 0 and invariant errors == 0
collect serial, dmesg, mount, and debugfs logs
```

The script must refuse to continue if the preparation case did not consume stage 4. It must not call `guest/mkfs_mount.sh` after restart; invoke `guest/remount_fs.sh` against the existing filesystem. The unclean SIGKILL already selects the normal F2FS recovery path, so this test does not switch to `main-failure`.

- [ ] **Step 6: Run remount and failure tests**

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_suite.sh remount_rebuild
./host/run_multi_pbn_recovery.sh
```

Expected: ordinary remount tests pass; the controlled host-side failure run reports a positive repair count, correct content, and zero invariant errors.

- [ ] **Step 7: Commit rebuild repair and its test**

```bash
git -C /home/sean/codexproj/GogetaFS add gogeta.c gogeta_debug.c
git -C /home/sean/codexproj/GogetaFS commit -m "gogeta: repair mixed-PBN owners during rebuild"

git -C /home/sean/GogetaFS-DevTests add cases/remount_rebuild/004_prepare_multi_pbn.sh host/run_multi_pbn_recovery.sh
git -C /home/sean/GogetaFS-DevTests commit -m "test: cover interrupted shared-GC rebuild"
```

### Task 9: Add Concurrent And Replay-GC Regression Coverage

**Files:**
- Create: `/home/sean/GogetaFS-DevTests/cases/stress/002_concurrent_shared_gc.sh`
- Create: `/home/sean/GogetaFS-DevTests/cases/replay_gc/003_shared_anchor_replay_gc.sh`
- Modify: `/home/sean/GogetaFS-DevTests/docs/gc-refcount-sit-testing.md`

- [ ] **Step 1: Add seeded concurrent owner churn**

Create `cases/stress/002_concurrent_shared_gc.sh` with three background workers:

```text
worker A: overwrite deterministic logical blocks with shared/unique content
worker B: create, truncate, and unlink aliases
worker C: run GC pressure cycles and request urgent GC
```

Use seed `20260713`, 64 files, 16 blocks per file, 500 operations per mutation worker, and invariant checks every 50 completed operations. Save a Python content model and verify all surviving files after workers exit and after remount.

- [ ] **Step 2: Add replay with known shared anchors**

Create `cases/replay_gc/003_shared_anchor_replay_gc.sh` by wrapping the existing replay helper. Before replay, write 32 anchor files containing eight shared blocks and save hashes. Run a 50,000-line homes slice, apply GC pressure, require `gc_shared_moves` to increase, verify anchors, remount, verify anchors again, and run invariants.

- [ ] **Step 3: Run stress and replay coverage**

```bash
cd /home/sean/GogetaFS-DevTests
GOGETA_STRESS_OPS=500 ./host/run_case.sh cases/stress/002_concurrent_shared_gc.sh
GOGETA_TRACE_MAX_LINES=50000 ./host/run_case.sh cases/replay_gc/003_shared_anchor_replay_gc.sh
```

Expected: both pass with shared moves observed, no model mismatch, no kernel WARNING/Oops, successful remount, and zero invariant errors.

- [ ] **Step 4: Document the verified workload parameters**

Update `docs/gc-refcount-sit-testing.md` with the exact seed, file/block counts, trace slice size, FEMU device size, mount option, and observed shared move/owner counts from the successful run.

- [ ] **Step 5: Commit the expanded DevTests**

```bash
git -C /home/sean/GogetaFS-DevTests add cases/stress/002_concurrent_shared_gc.sh cases/replay_gc/003_shared_anchor_replay_gc.sh docs/gc-refcount-sit-testing.md
git -C /home/sean/GogetaFS-DevTests commit -m "test: stress shared GC with owner churn and replay"
```

### Task 10: Full x86 FEMU Verification

**Files:**
- Modify only when a verified workflow correction is needed: `/home/sean/GogetaFS-DevTests/docs/verified-femu-flow.zh.md`

- [ ] **Step 1: Build the production module without debug/test switches**

```bash
cd /home/ubuntu/GogetaFS
make clean
make -j"$(nproc)" > ~/gogeta-production-build.log 2>&1
modinfo ./f2fs.ko | head -30
```

Expected: build exit 0, vermagic matches `5.4.0-216-generic`, and neither `GOGETA_DEBUG_TRACE` nor `GOGETA_GC_TEST` is enabled.

- [ ] **Step 2: Run all correctness suites with logs**

Follow `docs/verified-femu-flow.zh.md`: keep FEMU serial output in its configured log, wait asynchronously for SSH, and run guest cases over SSH.

```bash
cd /home/sean/GogetaFS-DevTests
./host/run_suite.sh unit
./host/run_suite.sh unit_ext
./host/run_suite.sh gc
./host/run_suite.sh remount_rebuild
./host/run_suite.sh stress
./host/run_suite.sh replay_gc
```

Expected: every non-manual, non-skip case passes.

- [ ] **Step 3: Inspect kernel and invariant evidence**

```bash
rg -n 'BUG:|WARNING:|Oops:|kernel panic|Inconsistent|EFSCORRUPTED|Structure needs cleaning|refcount|owner_errors=[1-9]|errors=[1-9]' results/
```

Expected: no unexplained kernel failure or nonzero invariant count. Expected fault-injection messages are allowed only in the test-build run directory and must be followed by a successful rollback report.

- [ ] **Step 4: Run the test-build rollback suite separately**

Rebuild with `GOGETA_GC_TEST`, reload the module on a freshly formatted device, run `gc/005_shared_move_rollback.sh` and `host/run_multi_pbn_recovery.sh`, then restore the production build.

- [ ] **Step 5: Record workflow corrections only when observed**

If a command, path, timeout, or mount option differs from `docs/verified-femu-flow.zh.md`, update that document with the command that actually passed. Do not change the workflow document for speculative alternatives.

- [ ] **Step 6: Commit any verified workflow correction**

```bash
git -C /home/sean/GogetaFS-DevTests add docs/verified-femu-flow.zh.md
git -C /home/sean/GogetaFS-DevTests diff --cached --quiet || \
    git -C /home/sean/GogetaFS-DevTests commit -m "docs: update verified shared-GC test flow"
```

## Completion Criteria

- Production x86 build succeeds against `5.4.0-216-generic` without debug/test switches.
- `refcount == 1` and `refcount > 1` Gogeta blocks both move under GC.
- The original summary owner may be deleted without making a shared block immovable.
- Every successful shared move preserves refcount and owner_count, updates all LFP PBNs, moves rht/revmap/xatable, performs one new `SIT +1`, and performs one old `SIT -1`.
- Every injected failure retains readable content and zero invariant errors after remount.
- Rebuild counts every owner and repairs a persisted mixed-PBN state.
- DevTests unit, unit_ext, gc, remount_rebuild, stress, and replay_gc suites pass in local x86 FEMU.
- Each completed stage is committed before the next stage begins; GogetaFS and GogetaFS-DevTests commits remain separate.
