#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

grep -q "int gogeta_rebuild_meta(struct f2fs_sb_info \\*sbi);" "$ROOT/f2fs.h"
grep -q "gogeta_rebuild_meta(sbi)" "$ROOT/super.c"
grep -q "static int gogeta_rebuild_upsert_block" "$ROOT/gogeta.c"
grep -q "static bool gogeta_rebuild_is_direct_node" "$ROOT/gogeta.c"
grep -q "F2FS_INLINE_DATA | F2FS_INLINE_DENTRY" "$ROOT/gogeta.c"
grep -q "gogeta_raw_inline_xattr_addrs" "$ROOT/gogeta.c"
grep -q "rhashtable_lookup_insert_key(&meta->rht" "$ROOT/gogeta.c"
grep -q "xa_store(&meta->revmap" "$ROOT/gogeta.c"
grep -q "xatable_cmpxchg(&meta->map_blocknr_to_pentry" "$ROOT/gogeta.c"
grep -q "atomic64_add_return(1, &rht_entry->refcount)" "$ROOT/gogeta.c"

python3 - "$ROOT/super.c" <<'PY'
import pathlib
import sys

text = pathlib.Path(sys.argv[1]).read_text()
recover = text.index("f2fs_recover_fsync_data(sbi")
reset = text.index("reset_checkpoint:")
rebuild = text.index("gogeta_rebuild_meta(sbi)", reset)
gc = text.index("f2fs_start_gc_thread(sbi)", reset)
assert recover < rebuild < gc
PY
