#!/usr/bin/env bash
set -euo pipefail

src="gogeta.c"

hint_match_block="$(
  awk '
    /fio->last_accessed = speculative_pentry;/ { in_block = 1 }
    in_block { print }
    in_block && /return 1;/ { exit }
  ' "$src"
)"

if ! grep -q 'fio->new_blkaddr = speculative_blocknr;' <<<"$hint_match_block"; then
  echo "hint match path must set fio->new_blkaddr to the matched block" >&2
  exit 1
fi

if ! grep -q 'fio->duplicated = true;' <<<"$hint_match_block"; then
  echo "hint match path must mark the write as duplicated" >&2
  exit 1
fi

if ! grep -q 'dn->fp = speculative_pentry->fp;' <<<"$hint_match_block"; then
  echo "hint match path must preserve the matched fingerprint in the node entry" >&2
  exit 1
fi
