#!/usr/bin/env python3
"""Pure-Python local ramdisk patcher for Android boot.img (header v0)."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import struct
from pathlib import Path

LOGDUMP_FSTAB_LINE = (
    "/dev/block/by-name/logdump\t/metadata\text4\t"
    "nosuid,nodev,noatime\twait,formattable,first_stage_mount"
)


def pad_to(data: bytes, align: int) -> bytes:
    """Pad data with NUL bytes to the given alignment."""
    rem = len(data) % align
    return data if rem == 0 else data + b"\x00" * (align - rem)


def make_cpio_entry(name: str, data: bytes, mode: int = 0o100644, ino: int = 900001) -> bytes:
    """Build a single SVR4 newc cpio entry."""
    name_bytes = name.encode("utf-8") + b"\x00"
    hdr = (
        f"070701"
        f"{ino:08x}"
        f"{mode:08x}"
        f"{0:08x}"
        f"{0:08x}"
        f"{1:08x}"
        f"{0:08x}"
        f"{len(data):08x}"
        f"{0:08x}"
        f"{0:08x}"
        f"{0:08x}"
        f"{0:08x}"
        f"{len(name_bytes):08x}"
        f"{0:08x}"
    ).encode("ascii")
    entry = pad_to(hdr + name_bytes, 4) + pad_to(data, 4)
    return entry


def parse_cpio(ramdisk: bytes) -> list[tuple[bytes, str, bytes]]:
    """Parse SVR4 newc cpio archive into (raw_hdr_fields, name, data) tuples."""
    entries: list[tuple[bytes, str, bytes]] = []
    pos = 0
    while pos + 110 <= len(ramdisk):
        if ramdisk[pos : pos + 6] != b"070701":
            raise ValueError(f"Invalid cpio magic at offset {pos}")
        namesize = int(ramdisk[pos + 94 : pos + 102], 16)
        filesize = int(ramdisk[pos + 54 : pos + 62], 16)
        name_start = pos + 110
        name = ramdisk[name_start : name_start + namesize - 1].decode("utf-8", "replace")
        data_start = (name_start + namesize + 3) & ~3
        data = ramdisk[data_start : data_start + filesize]
        entries.append((ramdisk[pos : pos + 110], name, data))
        pos = (data_start + filesize + 3) & ~3
        if name == "TRAILER!!!":
            break
    return entries


def rebuild_cpio_entry(raw_hdr: bytes, name: str, data: bytes) -> bytes:
    """Rebuild a cpio entry preserving original metadata fields except filesize."""
    name_bytes = name.encode("utf-8") + b"\x00"
    new_hdr = raw_hdr[:54] + f"{len(data):08x}".encode("ascii") + raw_hdr[62:]
    return pad_to(new_hdr + name_bytes, 4) + pad_to(data, 4)


def patch_prop_text(text: str, updates: dict[str, str]) -> str:
    """Update or append key=value properties in a prop file."""
    remaining = dict(updates)
    out_lines: list[str] = []
    for line in text.splitlines():
        stripped = line.strip()
        if stripped and not stripped.startswith("#") and "=" in stripped:
            k = stripped.split("=", 1)[0].strip()
            if k in remaining:
                out_lines.append(f"{k}={remaining.pop(k)}")
                continue
        out_lines.append(line)
    for k, v in remaining.items():
        out_lines.append(f"{k}={v}")
    return "\n".join(out_lines) + "\n"


def patch_fstab_text(text: str) -> str:
    """Ensure /metadata (logdump) uses wait,formattable,first_stage_mount without check."""
    out_lines: list[str] = []
    replaced = False
    for line in text.splitlines():
        if "/metadata" in line and "logdump" in line:
            out_lines.append(LOGDUMP_FSTAB_LINE)
            replaced = True
        else:
            out_lines.append(line)
    if not replaced:
        out_lines.append(LOGDUMP_FSTAB_LINE)
    return "\n".join(out_lines) + "\n"


def patch_boot_local(src_boot: Path, dst_boot: Path, adb_pubkey: Path | None) -> None:
    """Patch prop.default, fstab.qcom, and /pl2_adbkey.pub in a boot.img ramdisk."""
    raw = src_boot.read_bytes()
    if raw[0:8] != b"ANDROID!":
        raise ValueError("Unsupported boot.img magic (expected ANDROID!)")

    k_sz, k_addr, r_sz, r_addr, s_sz, s_addr, tags_addr, pg_sz, hdr_ver, os_ver = struct.unpack(
        "<10I", raw[8:48]
    )
    if hdr_ver != 0:
        raise ValueError(f"Unsupported boot header version: {hdr_ver}")

    k_off = pg_sz
    r_off = k_off + ((k_sz + pg_sz - 1) // pg_sz) * pg_sz
    s_off = r_off + ((r_sz + pg_sz - 1) // pg_sz) * pg_sz

    kernel_bytes = raw[k_off : k_off + k_sz]
    ramdisk_bytes = raw[r_off : r_off + r_sz]
    second_bytes = raw[s_off : s_off + s_sz] if s_sz else b""

    entries = parse_cpio(gzip.decompress(ramdisk_bytes))
    adb_key_bytes = adb_pubkey.read_bytes() if (adb_pubkey and adb_pubkey.exists()) else None
    has_adb_key = any(name == "pl2_adbkey.pub" for _, name, _ in entries)

    out_chunks: list[bytes] = []
    for raw_hdr, name, data in entries:
        if name == "TRAILER!!!":
            if adb_key_bytes is not None and not has_adb_key:
                out_chunks.append(make_cpio_entry("pl2_adbkey.pub", adb_key_bytes, mode=0o100644))
            out_chunks.append(rebuild_cpio_entry(raw_hdr, name, data))
            continue

        if name == "prop.default":
            patched = patch_prop_text(
                data.decode("utf-8", "replace"),
                {
                    "ro.adb.secure": "0",
                    "ro.debuggable": "1",
                    "persist.sys.usb.config": "mtp,adb",
                },
            ).encode("utf-8")
            out_chunks.append(rebuild_cpio_entry(raw_hdr, name, patched))
        elif name == "first_stage_ramdisk/fstab.qcom":
            patched = patch_fstab_text(data.decode("utf-8", "replace")).encode("utf-8")
            out_chunks.append(rebuild_cpio_entry(raw_hdr, name, patched))
        elif name == "pl2_adbkey.pub" and adb_key_bytes is not None:
            out_chunks.append(rebuild_cpio_entry(raw_hdr, name, adb_key_bytes))
        else:
            out_chunks.append(rebuild_cpio_entry(raw_hdr, name, data))

    new_cpio = pad_to(b"".join(out_chunks), 512)
    new_ramdisk = gzip.compress(new_cpio, compresslevel=9)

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
    with dst_boot.open("wb") as f:
        f.write(hdr)
        f.write(pad_to(kernel_bytes, pg_sz))
        f.write(pad_to(new_ramdisk, pg_sz))
        if second_bytes:
            f.write(pad_to(second_bytes, pg_sz))
    print(f"Patched {dst_boot} ({dst_boot.stat().st_size} bytes, ramdisk={len(new_ramdisk)} bytes)")


def main() -> None:
    parser = argparse.ArgumentParser(description="Pure-Python local boot.img ramdisk patcher")
    parser.add_argument("--src", type=Path, required=True)
    parser.add_argument("--dst", type=Path, required=True)
    parser.add_argument("--adb-pubkey", type=Path, default=None)
    args = parser.parse_args()
    patch_boot_local(args.src, args.dst, args.adb_pubkey)


if __name__ == "__main__":
    main()
