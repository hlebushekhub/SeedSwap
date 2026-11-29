#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-format-truncation \
    -ffunction-sections -fdata-sections -I"$ROOT/seedswap/source" \
    "$ROOT/tests/packed_lz4_test.c" "$ROOT/seedswap/source/stage.c" \
    -Wl,--gc-sections -o "$TMP/packed_lz4_test"
"$TMP/packed_lz4_test"
