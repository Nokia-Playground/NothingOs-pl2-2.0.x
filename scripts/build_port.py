#!/usr/bin/env python3
"""Automated unpack, patch, and repack pipeline for NothingOS 2.0.x on Nokia 6.1 (PL2)."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import zipfile
from pathlib import Path

IGNORED_NAMES = {".gitkeep", "delete.txt"}


def run(cmd: list[str], cwd: Path | None = None) -> None:
    """Run a subprocess command and raise on non-zero exit."""
    print(f"+ {' '.join(cmd)}", flush=True)
    subprocess.run(cmd, cwd=cwd, check=True)


def parse_lines(path: Path) -> list[str]:
    """Read non-empty, non-comment lines from a config file."""
    if not path.exists():
        return []
    lines = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if line and not line.startswith("#"):
            lines.append(line)
    return lines


def parse_props(path: Path) -> dict[str, str]:
    """Parse key=value properties from a .prop file."""
    props: dict[str, str] = {}
    for line in parse_lines(path):
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        props[k.strip()] = v.strip()
    return props


def merge_build_prop(prop_file: Path, updates: dict[str, str]) -> None:
    """Update existing keys or append new keys in a build.prop file."""
    if not updates:
        return
    lines = prop_file.read_text(encoding="utf-8").splitlines() if prop_file.exists() else []
    remaining = dict(updates)
    new_lines: list[str] = []
    for line in lines:
        stripped = line.strip()
        if stripped and not stripped.startswith("#") and "=" in stripped:
            key = stripped.split("=", 1)[0].strip()
            if key in remaining:
                new_lines.append(f"{key}={remaining.pop(key)}")
                continue
        new_lines.append(line)
    if remaining:
        new_lines.append("# Added by NothingOS-pl2-2.0.x port pipeline")
        for key, val in remaining.items():
            new_lines.append(f"{key}={val}")
    prop_file.write_text("\n".join(new_lines) + "\n", encoding="utf-8")


def list_overlay_files(overlay_dir: Path) -> list[Path]:
    """Return all overlay files under overlay_dir, excluding metadata files."""
    if not overlay_dir.exists():
        return []
    return [
        p
        for p in sorted(overlay_dir.rglob("*"))
        if p.is_file() and p.name not in IGNORED_NAMES
    ]


def safe_resolve_target(root: Path, rel_path: str) -> Path:
    """Resolve a relative path safely inside root, rejecting traversal."""
    clean = rel_path.lstrip("/").replace("\\", "/")
    target = (root / clean).resolve()
    root_resolved = root.resolve()
    if root_resolved != target and root_resolved not in target.parents:
        raise ValueError(f"Unsafe path escapes image root: {rel_path}")
    return target


def apply_deletions(mount_root: Path, delete_list: list[str]) -> None:
    """Delete files or directories listed in delete.txt from the mounted image."""
    for rel in delete_list:
        target = safe_resolve_target(mount_root, rel)
        if target.is_symlink() or target.is_file():
            print(f"  [del file] {rel}")
            target.unlink()
        elif target.is_dir():
            print(f"  [del dir]  {rel}")
            shutil.rmtree(target)
        else:
            print(f"  [skip del] {rel} (not found)")


def apply_overlays(mount_root: Path, overlay_dir: Path) -> None:
    """Copy overlay files into mount_root with Android-safe permissions."""
    for src in list_overlay_files(overlay_dir):
        rel = src.relative_to(overlay_dir)
        dst = safe_resolve_target(mount_root, str(rel))
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
        rel_posix = rel.as_posix()
        mode = 0o755 if ("/bin/" in rel_posix or "/xbin/" in rel_posix or rel_posix.endswith(".sh")) else 0o644
        os.chmod(dst, mode)
        print(f"  [overlay]  {rel_posix} (mode {oct(mode)})")

    mp_v1 = mount_root / "etc" / "media_profiles_V1_0.xml"
    mp_vendor = mount_root / "etc" / "media_profiles_vendor.xml"
    if mp_v1.is_file() and not mp_vendor.exists():
        shutil.copy2(mp_v1, mp_vendor)
        os.chmod(mp_vendor, 0o644)
        print("  [alias]    etc/media_profiles_V1_0.xml -> etc/media_profiles_vendor.xml")


def apply_device_extras(mount_root: Path, device_dir: Path) -> None:
    """Copy device-specific init .rc and sepolicy .cil files into system."""
    init_dir = device_dir / "init"
    for rc in list_overlay_files(init_dir):
        if rc.suffix == ".sh":
            dst = safe_resolve_target(mount_root, f"system/bin/{rc.name}")
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(rc, dst)
            os.chmod(dst, 0o755)
            print(f"  [init-sh]  system/bin/{rc.name}")
        else:
            dst = safe_resolve_target(mount_root, f"system/etc/init/{rc.name}")
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(rc, dst)
            os.chmod(dst, 0o644)
            print(f"  [init]     system/etc/init/{rc.name}")

    sepolicy_dir = device_dir / "sepolicy"
    for cil in list_overlay_files(sepolicy_dir):
        dst = safe_resolve_target(mount_root, f"system/etc/selinux/{cil.name}")
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(cil, dst)
        os.chmod(dst, 0o644)
        print(f"  [sepolicy] system/etc/selinux/{cil.name}")


def patch_ext4_image(
    raw_img: Path,
    max_size: int,
    mount_dir: Path,
    overlay_dir: Path,
    delete_file: Path,
    prop_file: Path,
    prop_rel_target: str,
    device_extras_dir: Path | None = None,
) -> dict[str, object]:
    """Mount an ext4 image rw, apply patches, verify fsck, zerofree, and return stats."""
    deletions = parse_lines(delete_file)
    overlays = list_overlay_files(overlay_dir)
    props = parse_props(prop_file)
    extras = (
        list_overlay_files(device_extras_dir / "init") + list_overlay_files(device_extras_dir / "sepolicy")
        if device_extras_dir
        else []
    )

    stats: dict[str, object] = {
        "name": raw_img.name,
        "modified": False,
        "df_line": "untouched",
        "zerofree": "skipped",
        "deleted_count": len(deletions),
        "overlay_count": len(overlays),
        "props_count": len(props),
    }

    if not any([deletions, overlays, props, extras]):
        print(f"No patches for {raw_img.name}; keeping base image untouched.")
        return stats

    run(["e2fsck", "-fy", str(raw_img)])
    if raw_img.stat().st_size < max_size:
        run(["resize2fs", str(raw_img), f"{max_size // 1024}K"])

    mount_dir.mkdir(parents=True, exist_ok=True)
    run(["mount", "-o", "loop,rw", str(raw_img), str(mount_dir)])
    try:
        apply_deletions(mount_dir, deletions)
        apply_overlays(mount_dir, overlay_dir)
        if device_extras_dir:
            apply_device_extras(mount_dir, device_extras_dir)
        if props:
            target_prop = safe_resolve_target(mount_dir, prop_rel_target)
            merge_build_prop(target_prop, props)
            print(f"  [props]    merged {len(props)} entries into {prop_rel_target}")
        df_out = subprocess.check_output(["df", "-h", str(mount_dir)], text=True).strip()
        print(df_out, flush=True)
        df_lines = df_out.splitlines()
        if len(df_lines) >= 2:
            stats["df_line"] = df_lines[-1]
        run(["sync"])
    finally:
        run(["umount", str(mount_dir)])

    run(["e2fsck", "-fy", str(raw_img)])
    if shutil.which("zerofree"):
        print(f"  [zerofree] zeroing unallocated blocks in {raw_img.name}...", flush=True)
        zf = subprocess.run(["zerofree", "-v", str(raw_img)], capture_output=True, text=True, check=True)
        zf_out = (zf.stdout + zf.stderr).strip()
        if zf_out:
            print(f"  [zerofree] {zf_out}", flush=True)
            stats["zerofree"] = zf_out.splitlines()[-1]
        else:
            stats["zerofree"] = "ok"
    else:
        print(f"  [warn]     zerofree not found; free blocks in {raw_img.name} may retain deleted data", flush=True)
        stats["zerofree"] = "unavailable"
    actual_size = raw_img.stat().st_size
    if actual_size > max_size:
        raise RuntimeError(f"{raw_img.name} size {actual_size} exceeds partition budget {max_size}")
    stats["modified"] = True
    return stats


def write_flash_scripts(bundle_dir: Path, version: str, rom_name: str) -> None:
    """Generate cross-platform fastboot flashing scripts for PL2 A/B."""
    flash_sh = f"""#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
echo "Flashing {rom_name} ({version}) for Nokia 6.1 (PL2)..."
fastboot flash boot_a boot.img
fastboot flash boot_b boot.img
fastboot flash vendor_a vendor.img
fastboot flash vendor_b vendor.img
fastboot flash system_a system.img
fastboot flash system_b system.img
echo "Done. If coming from another ROM, run: fastboot -w && fastboot reboot"
"""
    flash_bat = f"""@echo off
cd /d "%~dp0"
echo Flashing {rom_name} ({version}) for Nokia 6.1 (PL2)...
fastboot flash boot_a boot.img || goto :err
fastboot flash boot_b boot.img || goto :err
fastboot flash vendor_a vendor.img || goto :err
fastboot flash vendor_b vendor.img || goto :err
fastboot flash system_a system.img || goto :err
fastboot flash system_b system.img || goto :err
echo Done. If coming from another ROM, run: fastboot -w ^&^& fastboot reboot
exit /b 0
:err
echo Fastboot flashing failed!
exit /b 1
"""
    readme = f"""{rom_name} ({version}) - Nokia 6.1 (PL2) Fastboot Bundle
===========================================================

1. Boot PL2 into fastboot mode (Power + Volume Down).
2. Run flash_all.bat (Windows) or ./flash_all.sh (Linux/macOS).
3. On first install from another ROM, wipe userdata:
   fastboot -w
4. Reboot:
   fastboot reboot
"""
    sh_path = bundle_dir / "flash_all.sh"
    sh_path.write_text(flash_sh, encoding="utf-8", newline="\n")
    os.chmod(sh_path, 0o755)
    (bundle_dir / "flash_all.bat").write_text(flash_bat, encoding="utf-8", newline="\r\n")
    (bundle_dir / "README_FLASH.txt").write_text(readme, encoding="utf-8")


def write_sha256(file_path: Path) -> Path:
    """Compute SHA-256 of file_path and write <file_path>.sha256."""
    h = hashlib.sha256()
    with file_path.open("rb") as f:
        for chunk in iter(lambda: f.read(8 * 1024 * 1024), b""):
            h.update(chunk)
    digest = h.hexdigest()
    sha_path = file_path.with_suffix(file_path.suffix + ".sha256")
    sha_path.write_text(f"{digest}  {file_path.name}\n", encoding="utf-8")
    return sha_path


def main() -> None:
    parser = argparse.ArgumentParser(description="Build NothingOS 2.0.x port for Nokia 6.1 (PL2)")
    parser.add_argument("--assets-dir", type=Path, required=True, help="Directory containing boot.img, vendor.img, system.zip")
    parser.add_argument("--out-dir", type=Path, required=True, help="Output directory for release zip")
    parser.add_argument("--work-dir", type=Path, default=Path("work"), help="Temporary working directory")
    parser.add_argument("--version", default="v0.1.0-alpha", help="Release version tag")
    parser.add_argument("--dry-run", action="store_true", help="Validate config and patch files without modifying images")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    device_dir = repo_root / "device" / "pl2"
    patches_dir = repo_root / "patches"
    cfg = json.loads((device_dir / "config.json").read_text(encoding="utf-8"))

    print(f"Target: {cfg['device']} ({cfg['codename']}) | ROM: {cfg['rom_name']} | Version: {args.version}")
    if args.dry_run:
        print("Dry-run validation:")
        print("  system deletions:", parse_lines(patches_dir / "system" / "delete.txt"))
        print("  system overlays: ", [str(p.relative_to(repo_root)) for p in list_overlay_files(patches_dir / "system")])
        print("  system props:    ", parse_props(device_dir / "system.prop"))
        print("  vendor deletions:", parse_lines(patches_dir / "vendor" / "delete.txt"))
        print("  vendor overlays: ", [str(p.relative_to(repo_root)) for p in list_overlay_files(patches_dir / "vendor")])
        print("  vendor props:    ", parse_props(device_dir / "vendor.prop"))
        return

    work = args.work_dir.resolve()
    bundle_dir = work / "bundle"
    mnt_dir = work / "mnt"
    for d in (work, bundle_dir, args.out_dir):
        d.mkdir(parents=True, exist_ok=True)

    # 1. Select or patch boot.img, and copy vendor.img into work/bundle
    prebuilt_boot = repo_root / "prebuilt" / "boot.img"
    diag_c = device_dir / "diag_init" / "pl2_diag_init.c"
    adb_pubkey = device_dir / "diag_init" / "pl2_adbkey.pub"
    if prebuilt_boot.exists():
        print(f"Using prebuilt boot.img: {prebuilt_boot}")
        shutil.copy2(prebuilt_boot, bundle_dir / "boot.img")
    elif diag_c.exists():
        print(f"Patching boot.img ramdisk with {diag_c.name}...")
        from patch_boot_diag import patch_boot_image

        patch_boot_image(
            src_boot=args.assets_dir / "boot.img",
            dst_boot=bundle_dir / "boot.img",
            diag_c=diag_c,
            work_dir=work / "boot_patch",
            adb_pubkey=adb_pubkey if adb_pubkey.exists() else None,
        )
    else:
        shutil.copy2(args.assets_dir / "boot.img", bundle_dir / "boot.img")

    vendor_work = bundle_dir / "vendor.img"
    shutil.copy2(args.assets_dir / "vendor.img", vendor_work)

    # 2. Extract system.zip -> sparse system.img -> raw system_raw.img
    with zipfile.ZipFile(args.assets_dir / "system.zip") as zf:
        zf.extract("system.img", work)
    sparse_sys = work / "system.img"
    raw_sys = work / "system_raw.img"
    run(["simg2img", str(sparse_sys), str(raw_sys)])
    sparse_sys.unlink()

    # 3. Patch system_raw.img and vendor.img
    sys_stats = patch_ext4_image(
        raw_img=raw_sys,
        max_size=int(cfg["partitions"]["system"]),
        mount_dir=mnt_dir / "system",
        overlay_dir=patches_dir / "system",
        delete_file=patches_dir / "system" / "delete.txt",
        prop_file=device_dir / "system.prop",
        prop_rel_target="system/build.prop",
        device_extras_dir=device_dir,
    )
    vendor_stats = patch_ext4_image(
        raw_img=vendor_work,
        max_size=int(cfg["partitions"]["vendor"]),
        mount_dir=mnt_dir / "vendor",
        overlay_dir=patches_dir / "vendor",
        delete_file=patches_dir / "vendor" / "delete.txt",
        prop_file=device_dir / "vendor.prop",
        prop_rel_target="build.prop",
    )

    # 4. Repack system_raw.img -> sparse system.img
    out_sys = bundle_dir / "system.img"
    run(["img2simg", str(raw_sys), str(out_sys)])
    raw_sys.unlink()

    # 5. Package fastboot bundle zip + sha256
    write_flash_scripts(bundle_dir, args.version, cfg["rom_name"])
    zip_name = f"{cfg['rom_name']}-{cfg['device']}-{args.version}-fastboot.zip"
    out_zip = (args.out_dir / zip_name).resolve()
    print(f"Packaging {out_zip.name}...", flush=True)
    with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for item in sorted(bundle_dir.iterdir()):
            zf.write(item, arcname=item.name)

    sha_file = write_sha256(out_zip)
    summary_lines = [
        "### Partition Space & Zero-Fill",
        "| Partition | `df -h` (Size / Used / Avail / Use%) | `zerofree` (zeroed/free/total) | Deletes | Overlays | Props |",
        "|---|---|---|---|---|---|",
    ]
    for label, st in (("system", sys_stats), ("vendor", vendor_stats)):
        df_parts = str(st["df_line"]).split()
        df_disp = " / ".join(df_parts[1:5]) if len(df_parts) >= 5 else str(st["df_line"])
        summary_lines.append(
            f"| `{label}` | {df_disp} | `{st['zerofree']}` | {st['deleted_count']} | {st['overlay_count']} | {st['props_count']} |"
        )
    summary_lines += [
        "",
        "### Artifact Sizes",
        "| File | Size |",
        "|---|---|",
    ]
    for fname in ("boot.img", "vendor.img", "system.img"):
        fpath = bundle_dir / fname
        if fpath.exists():
            summary_lines.append(f"| `{fname}` | {fpath.stat().st_size / (1024**2):.2f} MiB |")
    summary_lines.append(f"| `{out_zip.name}` | **{out_zip.stat().st_size / (1024**2):.2f} MiB** |")
    (work / "build_summary.md").write_text("\n".join(summary_lines) + "\n", encoding="utf-8")

    print(f"Build complete: {out_zip} ({out_zip.stat().st_size / (1024**2):.2f} MiB)")
    print(f"Checksum file:  {sha_file}")


if __name__ == "__main__":
    main()
