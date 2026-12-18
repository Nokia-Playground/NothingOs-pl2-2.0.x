# NothingOS 2.0.x Port for Nokia 6.1 (`PL2`)

CI-driven ROM porting repository for **Nokia 6.1 (`PL2` / `PL2_sprout`, SDM630/SDM660, Kernel 4.4, A/B)** running **NothingOS 2.0.x (Android 13 / SDK 33)** over a **PixelExperience 13** vendor/boot base.

## Base Components (Stored in `base-assets` Release)
- **`boot.img` & `vendor.img`**: Extracted from `PixelExperience_PL2-13.0-20240129-2140-OFFICIAL.zip` (`ota-type=AB`, Kernel 4.4)
- **`system.zip`**: NothingOS 2.0.x Treble/Phh GSI (`ext4`, sparse `2.77 GiB` / raw `2.91 GiB`, fits PL2 `3.00 GiB` `system` partition)

## Planned Structure
- `patches/` — Declarative file overlays, props, and removal lists
- `device/pl2/` — Device-specific init, SELinux `.cil`, and overlays
- `scripts/` — Unpack, patch, and repack pipeline
- `.github/workflows/` — Automated CI build and GitHub Release publishing
