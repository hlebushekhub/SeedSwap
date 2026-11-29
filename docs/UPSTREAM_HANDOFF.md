# Upstream handoff and porting status

## What this branch is

`hleb/switch2-native-nup` began as a source handoff of the SeedSwap 0.12.16 build tested on the user's Switch 2 and now includes the 0.12.23 follow-up: per-game language selection, unified SD:/games scanning, packed-RomFS support, and long dynamic-table parsing for language overrides. Its source baseline is upstream commit `b43bf6f` (the 0.12.0-era tree), with the native Switch 2 host, Switch 2 Edition, NUP v1, donor-unload, and split-RomFS work added on top.

The fork's upstream `main` has since advanced to `ed2cb3e` (SeedSwap 1.0.1), 22 commits beyond that baseline. That version adds substantial changes outside `seedswap/`, including a new boot/route workflow, `home.c`, and `vfs_split.c`, and it changes several of the same core C files touched by this branch.

## Why this branch is separate

A trial merge of 1.0.1 into this branch produced conflicts in `Makefile`, `aoc.c`, `dlc_game.c`, `hosts.c`, `model.c`, `nsp.c`, `nsp.h`, `plat_host.c`, `plat_switch.c`, `platform.h`, `stb_cfg.h`, `ui.c`, `ui.h`, and `users.h`. The merge was aborted; neither the upstream checkout nor this tested snapshot was changed by that attempt.

Keep this branch as a reproducible reference for the working 0.12.23 implementation (the initial console-tested baseline was 0.12.16). Convert now selects the preferred donor by the dump's platform rather than using whichever Host is currently shown; the platform-selection regression test covers Switch 1, native Switch 2, and Switch 2 Edition routing. Port the features into 1.0.1 deliberately rather than replacing the newer tree with this snapshot. In particular, preserve the 1.0.1 boot/route workflow and its new VFS implementation while integrating the native Switch 2 host model and NUP installer.

## Build verification

- Built 0.12.23 with `ounce-devkit:latest` using `make clean && make -j2` in `seedswap/`.
- The 0.12.23 `seedswap.nro` SHA-256 is `6326211344E3B06DE40CD93C3E128E774B6EB693830A38F3889C7335FDE1042B`; the deterministic save ZIP SHA-256 is `88AA3745618C667F1D55BD08A792BC2124C73079E7EB2D3741970A7EFE43F625`.
- Installed 0.12.23 to `SD:/switch/seedswap.nro` and downloaded it back; its SHA-256 matches the local build.
- The per-game `Language` action is retained: it patches `nn::oe::GetDesiredLanguage` in the target main NSO and restores the original ExeFS when set back to Automatic.
- Reproduced the Jamboree 2.3.0 language failure on its original extracted `main.nso`: the dynamic table has 166 entries, with `DT_SYMTAB`/`DT_STRTAB` at entries 153/155, beyond the old 128-entry scan. The import stub itself is valid; after the bounded 4096-entry scan, the production patcher returns `1` for the Russian override.
- `sh tests/run_language_override_test.sh` passed: synthetic long 64-bit dynamic tables patch the language thunk, and long 32-bit dynamic tables are still identified correctly.
- Jamboree's stored title ID is `0100965017338000` (Switch 1) and its `game.ini` has no verified `switch2_edition` metadata. `pkg_control()` prefers an update Control NACP before the base Control NACP, so the `Nintendo Switch 2 Edition + Jamboree TV` suffix is a package title string, not a platform/Host selection.
- Ported upstream's NCA CompressionInfo/BKTR packed-RomFS reader and raw LZ4 block decoder into the Switch 2 fork. The packed data is hash-checked before unpacking; the final RomFS is read back and SHA-256 checked. Console validation of a compressed title is pending.
- The previous 0.12.17 `seedswap.nro` SHA-256 was `84983C9D42615DA8BAD32FB11ABA8514DB01B7ADBAB90FA6817697BC35F56F1E`.
- The 0.12.18 `seedswap.nro` SHA-256 is `A34B387378FE6A2FC0921BE08ED0CA836CDFB96713867A0B2DE1E01111CE5D3F`; the deterministic save ZIP SHA-256 is `7333E385E3E6C52DAF15CE1648DCFF5AAF228A8294F11D39F9C88E167E39279D`.
- The 0.12.19 `seedswap.nro` SHA-256 is `65AC53FF65794771D666487D045BE42414F0410F2A0CC7FDD3E77B059203369B`; the deterministic save ZIP SHA-256 is `DEEAEA8C57DA798FC25FFAD05353F8EA0473212997E684752D50FBC51BD46FC8`. `SHA256SUMS.txt` covers the save package and SD NRO.
- The original 0.12.16 NRO SHA-256 was `2FF5F422B0B1409B61EC20D938B24081060CD04758704893EE52FB43470828D6`, matching the build installed before these follow-up fixes.
- `sh tests/run_nsp_scan_test.sh` passed: `.nsp` files in `/games` are discovered alongside `.nup` files and existing dump locations.
- `sh tests/run_convert_host_selection_test.sh` passed: Convert selects the preferred donor by platform even when the other platform's Host is currently shown; Switch 2 Edition routing is preserved.
- `sh tests/run_rsa3072_test.sh` passed: valid RSA-3072 PSS/SHA-256 signature accepted; modified message rejected.
- `sh tests/run_packed_lz4_test.sh` passed against the production `stage_lz4_block()` implementation: literal blocks, overlapping matches, extended lengths, and malformed inputs.
- No NRO, game dump, NUP package, `prod.keys`, or device-specific install-image data is committed.

## Before making a release

1. Port the source changes into upstream 1.0.1 and resolve the overlapping UI/model/host/platform changes.
2. Carry the `/kaihen-seedsow/ml/install` namespace through the SD stage, save hooks, and image-generation scripts. The C source in this branch expects that path, but the bundled 0.12.x boot assets still refer to `/kaihen`.
3. Rebuild the install image from generic source inputs; do not reuse the user's readback `context.bin`, `hosts.ini`, `image.lua`, or `runtime.bin`.
4. Test on both native Switch 2 and Switch 1 donors, verify save restoration, and test NUP installs/updates on a clean library before publishing a release.
