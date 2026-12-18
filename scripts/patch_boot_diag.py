#!/usr/bin/env python3
"""Compile pl2_diag_init.c and patch an Android boot.img (header v0) ramdisk."""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
from pathlib import Path

LOGDUMP_FSTAB_LINE = (
    "/dev/block/by-name/logdump\t/metadata\text4\t"
    "nosuid,nodev,noatime\twait,formattable,first_stage_mount"
)


def patch_prop_default(prop_path: Path) -> None:
    """Set early-ADB debug properties in ramdisk prop.default."""
    if not prop_path.exists():
        return
    updates = {
        "ro.adb.secure": "0",
        "ro.debuggable": "1",
        "persist.sys.usb.config": "mtp,adb",
    }
    remaining = dict(updates)
    out_lines: list[str] = []
    for line in prop_path.read_text(encoding="utf-8", errors="replace").splitlines():
        stripped = line.strip()
        if stripped and not stripped.startswith("#") and "=" in stripped:
            key = stripped.split("=", 1)[0].strip()
            if key in remaining:
                out_lines.append(f"{key}={remaining.pop(key)}")
                continue
        out_lines.append(line)
    for key, val in remaining.items():
        out_lines.append(f"{key}={val}")
    prop_path.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
    print("Patched ramdisk prop.default for early ADB")


def run(cmd: list[str], cwd: Path | None = None) -> None:
    """Run a subprocess command and raise on error."""
    print(f"+ {' '.join(cmd)}", flush=True)
    subprocess.run(cmd, cwd=cwd, check=True)


def pad_to_page(data: bytes, page_size: int) -> bytes:
    """Pad byte buffer to a multiple of page_size."""
    rem = len(data) % page_size
    return data if rem == 0 else data + b"\x00" * (page_size - rem)


def patch_fstab(fstab_path: Path) -> None:
    """Ensure /metadata (logdump) is mounted in first_stage_ramdisk/fstab.qcom."""
    if not fstab_path.exists():
        raise FileNotFoundError(f"Missing {fstab_path}")
    text = fstab_path.read_text(encoding="utf-8")
    if "/metadata" in text:
        print("fstab.qcom already contains /metadata entry.")
        return
    lines = text.splitlines()
    out_lines: list[str] = []
    inserted = False
    for line in lines:
        out_lines.append(line)
        if not inserted and "/vendor" in line and "first_stage_mount" in line:
            out_lines.append(LOGDUMP_FSTAB_LINE)
            inserted = True
    if not inserted:
        out_lines.append(LOGDUMP_FSTAB_LINE)
    fstab_path.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
    print("Added /metadata (logdump) mount to first_stage_ramdisk/fstab.qcom")


def patch_boot_image(
    src_boot: Path,
    dst_boot: Path,
    diag_c: Path,
    work_dir: Path,
    adb_pubkey: Path | None = None,
) -> None:
    """Compile pl2_diag_init.c, inject into boot.img ramdisk, and repack boot.img."""
    work_dir = work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    raw = src_boot.read_bytes()
    if raw[0:8] != b"ANDROID!":
        raise ValueError("Unsupported boot.img magic (expected ANDROID!)")

    (
        k_sz,
        k_addr,
        r_sz,
        r_addr,
        s_sz,
        s_addr,
        tags_addr,
        pg_sz,
        hdr_ver,
        os_ver,
    ) = struct.unpack("<10I", raw[8:48])
    if hdr_ver != 0:
        raise ValueError(f"Unsupported boot header version: {hdr_ver} (expected 0)")

    k_pages = (k_sz + pg_sz - 1) // pg_sz
    r_pages = (r_sz + pg_sz - 1) // pg_sz
    s_pages = (s_sz + pg_sz - 1) // pg_sz

    k_off = pg_sz
    r_off = k_off + k_pages * pg_sz
    s_off = r_off + r_pages * pg_sz

    kernel_bytes = raw[k_off : k_off + k_sz]
    ramdisk_bytes = raw[r_off : r_off + r_sz]
    second_bytes = raw[s_off : s_off + s_sz] if s_sz else b""

    # 1. Compile static aarch64 pl2_diag_init
    init_bin = work_dir / "pl2_diag_init"
    run(["aarch64-linux-gnu-gcc", "-static", "-O2", "-Wall", "-Wextra", str(diag_c), "-o", str(init_bin)])

    # 2. Extract ramdisk cpio.gz
    ramdisk_gz = work_dir / "ramdisk.cpio.gz"
    ramdisk_gz.write_bytes(ramdisk_bytes)
    rootfs = work_dir / "ramdisk_root"
    if rootfs.exists():
        shutil.rmtree(rootfs)
    rootfs.mkdir(parents=True)
    run(["bash", "-c", f"gzip -dc '{ramdisk_gz}' | cpio -idm --no-absolute-filenames"], cwd=rootfs)

    # 3. Replace /init symlink with pl2_diag_init and patch fstab.qcom
    init_target = rootfs / "init"
    if init_target.is_symlink() or init_target.exists():
        init_target.unlink()
    shutil.copy2(init_bin, init_target)
    os.chmod(init_target, 0o755)

    if adb_pubkey and adb_pubkey.exists():
        dst_key = rootfs / "pl2_adbkey.pub"
        shutil.copy2(adb_pubkey, dst_key)
        os.chmod(dst_key, 0o644)
        print(f"Embedded ADB public key: {adb_pubkey}")
        patch_prop_default(rootfs / "prop.default")

    patch_fstab(rootfs / "first_stage_ramdisk" / "fstab.qcom")

    # 4. Repack ramdisk.cpio.gz
    new_ramdisk_gz = work_dir / "ramdisk_new.cpio.gz"
    run(["bash", "-c", f"find . | LC_ALL=C sort | cpio -o -H newc --reproducible | gzip -9n > '{new_ramdisk_gz}'"], cwd=rootfs)
    new_ramdisk = new_ramdisk_gz.read_bytes()

    # 5. Rebuild boot.img header v0
    hdr = bytearray(raw[:pg_sz])
    struct.pack_into("<I", hdr, 16, len(new_ramdisk))
    sha = hashlib.sha1()
    sha.update(kernel_bytes)
    sha.update(struct.pack("<I", len(kernel_bytes)))
    sha.update(new_ramdisk)
    sha.update(struct.pack("<I", len(new_ramdisk)))
    sha.update(second_bytes)
    sha.update(struct.pack("<I", len(second_bytes)))
    hdr[576:596] = sha.digest()

    dst_boot.parent.mkdir(parents=True, exist_ok=True)
    with dst_boot.open("wb") as out:
        out.write(hdr)
        out.write(pad_to_page(kernel_bytes, pg_sz))
        out.write(pad_to_page(new_ramdisk, pg_sz))
        if second_bytes:
            out.write(pad_to_page(second_bytes, pg_sz))
    print(f"Patched boot.img written to {dst_boot} ({dst_boot.stat().st_size} bytes)")


def main() -> None:
    parser = argparse.ArgumentParser(description="Patch PL2 boot.img ramdisk with pl2_diag_init")
    parser.add_argument("--src", type=Path, required=True, help="Source boot.img")
    parser.add_argument("--dst", type=Path, required=True, help="Output patched boot.img")
    parser.add_argument("--diag-c", type=Path, required=True, help="Path to pl2_diag_init.c")
    parser.add_argument("--work-dir", type=Path, default=Path("work/boot_patch"))
    parser.add_argument("--adb-pubkey", type=Path, default=None)
    args = parser.parse_args()
    patch_boot_image(args.src, args.dst, args.diag_c, args.work_dir, args.adb_pubkey)


if __name__ == "__main__":
    main()
