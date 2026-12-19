# NothingOS 2.0.x Port for Nokia 6.1 (`PL2`)

CI-driven ROM porting repository for **Nokia 6.1 (`PL2` / `PL2_sprout`, SDM630/SDM660, Kernel 4.4, A/B)** running **NothingOS 2.0.x (Android 13 / SDK 33)** over a **PixelExperience 13** vendor/boot base.

## Base Components (`base` Release)
- **`boot.img` & `vendor.img`**: Extracted from `PixelExperience_PL2-13.0-20240129-2140-OFFICIAL.zip` (`ota-type=AB`, Kernel 4.4)
- **`system.zip`**: NothingOS 2.0.x Treble/Phh GSI (`ext4`, sparse `2.77 GiB` / raw `2.91 GiB`, fits PL2 `3.00 GiB` `system` partition)

## Repository Layout
- `device/pl2/config.json` — Partition budgets (`system`: 3.00 GiB, `vendor`: 1.00 GiB, `boot`: 40 MiB)
- `device/pl2/system.prop`, `vendor.prop` — Device properties merged into `build.prop`
- `device/pl2/init/`, `sepolicy/`, `overlays/` — Device-specific `.rc` scripts, `.cil` SELinux rules, and overlays
- `patches/system/`, `patches/vendor/` — Declarative file overlays + `delete.txt` removal lists
- `scripts/build_port.py` — Unpack, patch, verify (`e2fsck`), and repack pipeline
- `.github/workflows/build.yml` — Automated CI build and GitHub Release publishing

## Triggering a CI Build
1. Commit and push changes to `patches/` or `device/pl2/`.
2. Run **Actions → Build NothingOS PL2 Port → Run workflow** (or push a `v*` tag).
3. CI outputs `NothingOS-2.0.x-PL2-<version>-fastboot.zip` + `.sha256` on the GitHub Releases page.
