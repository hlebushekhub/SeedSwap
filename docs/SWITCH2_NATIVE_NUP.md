# Native Switch 2 hosts and NUP v1 support

This branch adds native Switch 2 support to SeedSwap's host model and an on-console installer for decrypted Switch 2 NUP v1 packages. It is experimental work; the original project author should review the implementation and test it on additional hardware and titles before merging or releasing it.

## Host model

- A title's executable Program ID identifies its platform family: `0x01` is Switch 1 and `0x04` is native Switch 2.
- SeedSwap keeps the executable Program ID separate from the NS Application ID. The former identifies the loader's host; the latter is used for the title's account-save context and can differ for some Switch 2 titles.
- The library stores a preferred donor for each platform (`host_s1` and `host_s2` in `state.ini`). Switching a title selects the matching donor automatically. Native Switch 2 titles require a native Switch 2 donor; Switch 1 titles require a Switch 1 donor, except for a prepared Switch 2 Edition.
- Host NPDMs are imported from the loader's host report and checked against the host Program ID, ACID range, and CodeInfo signature. The verifier handles Switch 1 RSA-2048 ACID signatures and Switch 2 RSA-3072 ACID signatures. The running loader remains the final authority when it accepts the served NPDM and code.
- Nintendo's Switch 1 compatibility-patcher checks are skipped for native Switch 2 programs.

## Switching back to the donor

The Library action **Unload from host** finds the built-in entry for the donor that currently contains the selected game and switches that donor back to its own original title. It uses the regular save-backup and switch path; it does not delete the donor, remove the game entry, or delete save slots. NUP replacement is refused while a game is still assigned to a host, and the UI tells the user to unload it first.

## Switch 2 Edition handling

A Switch 2 Edition package may use a Switch 1 base title ID while running under a native Switch 2 donor. The code treats this as an explicit exception, not general cross-platform compatibility. It requires the package metadata to identify the edition, the embedded Upgrade Pack/AOC mount metadata to be consistent, and the preserved original `target.npdm` to match its recorded SHA-256. Locally extracted AOC data is marked unverified unless its original NCA signature provenance is verified; the UI displays a warning rather than silently treating it as signed.

## NSP/NSZ/XCI/XCZ Convert donor selection

- A new conversion chooses the preferred donor from the package's application-ID platform family (`0x01` for Switch 1, `0x04` for native Switch 2), independently of the Host currently shown in the UI.
- Updating an existing library entry keeps its assigned donor. A Switch 2 Edition entry retains the explicit Switch 2 Edition routing exception.
- The normal NPDM compatibility checks remain enabled; Convert does not bypass host/target validation.

## NUP v1 installer

- Place decrypted `.nup` packages directly in `SD:/games/`. SeedSwap scans this folder; it does not require a `games` subfolder.
- Ordinary `.nsp`, `.nsz`, `.xci`, and `.xcz` dumps are also scanned in `SD:/games/` and appear in Convert alongside files from `SD:/seedswap/nsp/` and the SD root.
- The reader validates the `NUP` superblock, TOC SHA-256, package and directory records, file extents, package identity UUID, and each file's SHA-256. Zstandard-compressed payloads are decompressed while installing.
- NUP is already decrypted input, so this installer does not need `prod.keys` and does not decrypt Nintendo NCA/NSP files.
- The current installer accepts native Switch 2 packages containing a base game and optionally the newest full update in the same NUP. An update-only package can be inspected but cannot be installed by itself.
- DLC/add-on packages are detected and shown in the UI, but are not merged by this installer yet. It does not replace existing AOC images; the UI asks the user to remove existing DLC/AOC data first.
- The installer rehosts the game's ExeFS under the selected native Switch 2 donor, builds the merged RomFS, verifies output hashes, and uses staged files plus backups/rollback when replacing a library entry.
- The installed game is stored in SeedSwap's normal game library under `SD:/seedswap/games/<program-id>/`.

## Large RomFS images

The branch supports a split RomFS representation using `romfs.parts/partNNN.bin` and a `parts.ini` manifest. The library validates the manifest, part sequence, individual sizes, and total size before treating the image as usable. Split RomFS DLC editing is not supported yet.

## kaiHEN path isolation

The install-image directory is `/kaihen-seedsow/ml/install`, rather than `/kaihen/ml/install`. This keeps SeedSwap's image, host-slot metadata, and save-guard configuration separate from other kaiHEN/CivSwitch installations that use the generic path.

**Integration note:** this is the path expected by the original console-tested 0.12.16 C-source snapshot and the 0.12.23 follow-up build. The bundled 0.12.x `sd/`, `save/`, and loader build assets in the original repository still contain `/kaihen` references. A complete installable release must port the same namespace into the SD-stage scripts and image-generation tools. The local console readback used to verify the path is not committed: its generated host list and install image are device-specific.

## Per-game language override

- Active or parked Library entries expose a `Language: ...` action in their game-management menu.
- `Automatic (game/system)` restores the original ExeFS and leaves the title's normal language selection unchanged.
- A selected language patches `nn::oe::GetDesiredLanguage` in that game's main NSO; it does not change the console language or the donor's language.
- The language list is filtered by the target game's NACP `supported_language_flag`. The selection and verified original-ExeFS backup are kept with that game.
- Relaunch the host game after applying a language change.

## Build and test

Build the NRO from `seedswap/` with the project's `ounce-devkit` image:

```sh
make clean && make -j2
```

Run the RSA-3072 PSS/SHA-256 regression test from the repository root on a POSIX environment with `gcc`, `openssl`, `python3`, and `sed`:

```sh
sh tests/run_rsa3072_test.sh
```

The test generates temporary key material, checks that a valid signature is accepted, and checks that a modified message is rejected. No game dumps, NUP packages, or console keys belong in the repository.
