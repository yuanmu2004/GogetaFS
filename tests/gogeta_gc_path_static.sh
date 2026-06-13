#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

require_pattern() {
    local pattern="$1"
    local path="$2"
    local message="$3"

    if ! rg -q "$pattern" "$root/$path"; then
        echo "$message" >&2
        exit 1
    fi
}

require_pattern "move_gogeta_data_page" \
    "gc.c" \
    "gc.c must define a Gogeta-aware GC data migration path"

require_pattern "gogeta_block_owned\\(sbi, start_addr \\+ off\\)" \
    "gc.c" \
    "gc.c must dispatch Gogeta-owned victim blocks away from the generic write path"

require_pattern "gogeta_gc_prepare_move" \
    "gogeta.c" \
    "gogeta.c must validate Gogeta GC migration preconditions"

require_pattern "gogeta_gc_commit_move" \
    "gogeta.c" \
    "gogeta.c must commit fp->p and p->fp metadata during GC migration"

require_pattern "atomic64_read\\(&rht_entry->refcount\\) != 1" \
    "gogeta.c" \
    "Gogeta GC migration must skip shared blocks until owner-list migration exists"

if rg -n "move_gogeta_data_page[[:space:][:cntrl:][:print:]]*gogeta_dedup_one_page" \
    "$root/gc.c" >/dev/null; then
    echo "move_gogeta_data_page must not call Gogeta deduplication" >&2
    exit 1
fi
