# SeedSwap tests

## Switch 2 ACID RSA-3072 PSS verifier

Run from the repository root on a POSIX shell with `gcc`, `openssl`, `python3`, and `sed` available:

```sh
sh tests/run_rsa3072_test.sh
```

The test generates a temporary RSA-3072 key pair, verifies a valid PSS/SHA-256 signature with SeedSwap's implementation, then confirms that a modified message is rejected. Temporary key material is removed when the script exits.


## Convert-tab dump discovery

Run `sh tests/run_nsp_scan_test.sh` from the repository root. The mock-VFS test checks that `.nsp` files in `SD:/nups/` are discovered alongside `.nup` files, and that existing dump folders continue to work.
