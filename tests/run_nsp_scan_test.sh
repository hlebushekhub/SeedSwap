#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-format-truncation -ffunction-sections -fdata-sections \
    -I"$ROOT/seedswap/source" "$ROOT/tests/nsp_scan_test.c" "$ROOT/seedswap/source/nsp.c" \
    -Wl,--gc-sections -o "$TMP/nsp_scan_test"
"$TMP/nsp_scan_test"
