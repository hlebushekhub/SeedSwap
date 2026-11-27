#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

printf '%s' 'Switch 2 ACID RSA-3072 PSS test message' > "$TMP/message.bin"
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:3072 -out "$TMP/private.pem" 2>/dev/null
openssl rsa -in "$TMP/private.pem" -noout -modulus 2>/dev/null | sed 's/^Modulus=//' > "$TMP/modulus.hex"
python3 - "$TMP/modulus.hex" "$TMP/modulus.bin" <<'PY'
from pathlib import Path
import sys
raw = bytes.fromhex(Path(sys.argv[1]).read_text().strip())
if len(raw) != 384:
    raise SystemExit(f'expected a 384-byte RSA-3072 modulus, got {len(raw)}')
Path(sys.argv[2]).write_bytes(raw)
PY
openssl dgst -sha256 -sign "$TMP/private.pem" \
  -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:32 -sigopt rsa_mgf1_md:sha256 \
  -out "$TMP/signature.bin" "$TMP/message.bin"

gcc -O2 -I"$ROOT/seedswap/source" -I"$ROOT/seedswap/source/compat" \
  "$ROOT/tests/rsa3072_test.c" "$ROOT/seedswap/source/dumpcheck.c" \
  "$ROOT/seedswap/source/compat/nsofile.c" -o "$TMP/rsa3072_test"
"$TMP/rsa3072_test" "$TMP/modulus.bin" "$TMP/signature.bin" "$TMP/message.bin"
