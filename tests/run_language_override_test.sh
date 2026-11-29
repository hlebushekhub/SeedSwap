set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

gcc -O2 -I"$ROOT/seedswap/source" -I"$ROOT/seedswap/source/compat" \
  "$ROOT/tests/language_override_test.c" "$ROOT/seedswap/source/fixes.c" \
  "$ROOT/seedswap/source/compat/nsofile.c" -o "$TMP/language_override_test"
"$TMP/language_override_test"
