# SeedSwap tests

## Switch 2 ACID RSA-3072 PSS verifier

Run from the repository root on a POSIX shell with `gcc`, `openssl`, `python3`, and `sed` available:

```sh
sh tests/run_rsa3072_test.sh
```

The test generates a temporary RSA-3072 key pair, verifies a valid PSS/SHA-256 signature with SeedSwap's implementation, then confirms that a modified message is rejected. Temporary key material is removed when the script exits.


## Convert-tab dump discovery

Run `sh tests/run_nsp_scan_test.sh` from the repository root. The mock-VFS test checks that `.nsp` files in `SD:/games/` are discovered alongside `.nup` files, and that existing dump folders continue to work.

## Platform-specific Convert donor selection

Run `sh tests/run_convert_host_selection_test.sh` from the repository root. The test confirms that a Switch 1 dump selects the preferred Switch 1 donor even when the UI currently shows a Switch 2 donor, that native Switch 2 dumps select the Switch 2 donor, and that Switch 2 Editions use the documented cross-platform route.

## Packed RomFS LZ4 decoder

Run `sh tests/run_packed_lz4_test.sh` from the repository root. The test exercises literal-only blocks, overlapping back-references, extended literal and match lengths, and malformed/truncated blocks against `stage_lz4_block()` in `stage.c`.

## Per-game language override / long dynamic tables

Run `sh tests/run_language_override_test.sh` from the repository root. The synthetic AArch64 NSO test places `DT_SYMTAB` and `DT_STRTAB` after 150 `DT_NEEDED` entries, verifies that SeedSwap detects the 64-bit module and patches `nn::oe::GetDesiredLanguage`, and checks 32-bit detection with a similarly long dynamic table.
