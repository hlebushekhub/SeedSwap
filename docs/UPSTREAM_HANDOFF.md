# Upstream handoff and porting status

## What this branch is

`hleb/switch2-native-nup` began as a source handoff of the SeedSwap 0.12.16 build tested on the user's Switch 2 and now includes the 0.12.18 follow-up fixes. Its source baseline is upstream commit `b43bf6f` (the 0.12.0-era tree), with the native Switch 2 host, Switch 2 Edition, NUP v1, donor-unload, and split-RomFS work added on top.

The fork's upstream `main` has since advanced to `ed2cb3e` (SeedSwap 1.0.1), 22 commits beyond that baseline. That version adds substantial changes outside `seedswap/`, including a new boot/route workflow, `home.c`, and `vfs_split.c`, and it changes several of the same core C files touched by this branch.

## Why this branch is separate

A trial merge of 1.0.1 into this branch produced conflicts in `Makefile`, `aoc.c`, `dlc_game.c`, `hosts.c`, `model.c`, `nsp.c`, `nsp.h`, `plat_host.c`, `plat_switch.c`, `platform.h`, `stb_cfg.h`, `ui.c`, `ui.h`, and `users.h`. The merge was aborted; neither the upstream checkout nor this tested snapshot was changed by that attempt.

Keep this branch as a reproducible reference for the working 0.12.18 implementation (the initial console-tested baseline was 0.12.16). Convert now selects the preferred donor by the dump's platform rather than using whichever Host is currently shown; the platform-selection regression test covers Switch 1, native Switch 2, and Switch 2 Edition routing. Port the features into 1.0.1 deliberately rather than replacing the newer tree with this snapshot. In particular, preserve the 1.0.1 boot/route workflow and its new VFS implementation while integrating the native Switch 2 host model and NUP installer.

## Build verification

- Built 0.12.18 with `ounce-devkit:latest` using `make clean && make -j2` in `seedswap/`.
- The previous 0.12.17 `seedswap.nro` SHA-256 was `84983C9D42615DA8BAD32FB11ABA8514DB01B7ADBAB90FA6817697BC35F56F1E`.
- The 0.12.18 `seedswap.nro` SHA-256 is `A34B387378FE6A2FC0921BE08ED0CA836CDFB96713867A0B2DE1E01111CE5D3F`; the deterministic save ZIP SHA-256 is `7333E385E3E6C52DAF15CE1648DCFF5AAF228A8294F11D39F9C88E167E39279D`. `SHA256SUMS.txt` is updated for both outputs and the SD NRO.
- The original 0.12.16 NRO SHA-256 was `2FF5F422B0B1409B61EC20D938B24081060CD04758704893EE52FB43470828D6`, matching the build installed before these follow-up fixes.
- `sh tests/run_nsp_scan_test.sh` passed: `.nsp` files in `/nups` are discovered alongside `.nup` files and existing dump locations.
- `sh tests/run_convert_host_selection_test.sh` passed: Convert selects the preferred donor by platform even when the other platform's Host is currently shown; Switch 2 Edition routing is preserved.
- `sh tests/run_rsa3072_test.sh` passed: valid RSA-3072 PSS/SHA-256 signature accepted; modified message rejected.
- No NRO, game dump, NUP package, `prod.keys`, or device-specific install-image data is committed.

## Before making a release

1. Port the source changes into upstream 1.0.1 and resolve the overlapping UI/model/host/platform changes.
2. Carry the `/kaihen-seedsow/ml/install` namespace through the SD stage, save hooks, and image-generation scripts. The C source in this branch expects that path, but the bundled 0.12.x boot assets still refer to `/kaihen`.
3. Rebuild the install image from generic source inputs; do not reuse the user's readback `context.bin`, `hosts.ini`, `image.lua`, or `runtime.bin`.
4. Test on both native Switch 2 and Switch 1 donors, verify save restoration, and test NUP installs/updates on a clean library before publishing a release.
