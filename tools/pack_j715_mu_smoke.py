#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pack a raw Aura image + gzip-compressed J715 Mu FD (PrePi or DXE smoke) into a Mach-O boot object."""

import argparse
import gzip
import hashlib
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

FD_RESERVATION = 0x1E00000
CHECKPOINT_MAGIC = b"AURORAMU" + bytes(8)
PAYLOAD_MAGICS = {
    "prepi": int.from_bytes(b"J715MUP1", "little"),  # J715_MU_SMOKE=1
    "dxe": int.from_bytes(b"J715MUD1", "little"),  # J715_MU_DXE_SMOKE=1
}
PAYLOAD_HDR_FMT = "<QIIQ32s"
WINPE_PAYLOAD_MAGIC = int.from_bytes(b"J715MUD2", "little")
RAMDISK_HEADER = struct.Struct("<8sIIQII")
RAMDISK_HEADER_SIZE = 4096
LOAD_HEADER_OFFSET = 0x808
LOAD_HEADER_MAGIC = b"AURALOAD"


def build_payload_record(fd_bytes: bytes, mode: str = "prepi", *, winpe: bool = False) -> bytes:
    if (
        len(fd_bytes) < 0x8000
        or len(fd_bytes) > FD_RESERVATION
        or fd_bytes[0x38:0x3C] != b"ARM\x64"
        or struct.unpack_from("<Q", fd_bytes, 0x10)[0] != FD_RESERVATION
    ):
        raise SystemExit("pack_j715_mu_smoke: invalid Mu AArch64 FD header")
    if fd_bytes.count(CHECKPOINT_MAGIC) != 1:
        raise SystemExit("pack_j715_mu_smoke: missing or ambiguous AURORAMU checkpoint")

    ckpt_offset = fd_bytes.index(CHECKPOINT_MAGIC) + 8
    raw_sha256 = hashlib.sha256(fd_bytes).digest()
    gz_bytes = gzip.compress(fd_bytes, compresslevel=9, mtime=0)
    hdr = struct.pack(
        PAYLOAD_HDR_FMT,
        WINPE_PAYLOAD_MAGIC if winpe else PAYLOAD_MAGICS[mode],
        len(fd_bytes),
        len(gz_bytes),
        ckpt_offset,
        raw_sha256,
    )
    return hdr + gz_bytes


def append_ramdisk(output, header_path: Path, image_path: Path) -> None:
    header = header_path.read_bytes()
    if len(header) != RAMDISK_HEADER_SIZE:
        raise SystemExit("pack_j715_mu_smoke: invalid NTASIRDK header length")
    magic, version, header_size, image_size, expected_crc, header_crc = RAMDISK_HEADER.unpack_from(
        header
    )
    if (
        (magic, version, header_size) != (b"NTASIRDK", 2, RAMDISK_HEADER_SIZE)
        or not 0 < image_size <= 0x40000000
        or image_size % 512
        or image_size != image_path.stat().st_size
        or zlib.crc32(header[: RAMDISK_HEADER.size - 4]) != header_crc
    ):
        raise SystemExit("pack_j715_mu_smoke: invalid NTASIRDK metadata")

    output.write(header)
    crc, copied = 0, 0
    with image_path.open("rb") as image:
        while chunk := image.read(8 << 20):
            output.write(chunk)
            crc = zlib.crc32(chunk, crc)
            copied += len(chunk)
    if copied != image_size or crc != expected_crc:
        raise SystemExit("pack_j715_mu_smoke: NTASIRDK image checksum or length mismatch")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aura_raw", type=Path, help="raw Aura binary (e.g. build/aura.bin)")
    parser.add_argument("mu_fd", type=Path, help="J715 Mu PrePi FD image")
    parser.add_argument("output_macho", type=Path, help="output Mach-O boot object")
    parser.add_argument(
        "--mode",
        choices=sorted(PAYLOAD_MAGICS),
        default="prepi",
        help="payload record type; must match the Aura build flag",
    )
    parser.add_argument("--ramdisk-header", type=Path, help="NTASIRDK version 2 header")
    parser.add_argument("--ramdisk", type=Path, help="WinPE disk image")
    parser.add_argument(
        "--nvme-winpe",
        action="store_true",
        help="Stage-1 WinPE image without embedded RAM disk (loads J715WINPE from NVMe)",
    )
    args = parser.parse_args()
    appended_winpe = args.ramdisk is not None
    if appended_winpe != (args.ramdisk_header is not None):
        parser.error("Embedded WinPE requires both --ramdisk-header and --ramdisk")
    if appended_winpe and args.nvme_winpe:
        parser.error("--nvme-winpe cannot be combined with --ramdisk")
    winpe = appended_winpe or args.nvme_winpe
    if winpe and args.mode != "dxe":
        parser.error("WinPE requires --mode dxe")

    raw = args.aura_raw.read_bytes()
    if raw[LOAD_HEADER_OFFSET : LOAD_HEADER_OFFSET + 8] != LOAD_HEADER_MAGIC:
        raise SystemExit("pack_j715_mu_smoke: aura_raw lacks AURALOAD header")
    footprint = struct.unpack_from("<Q", raw, LOAD_HEADER_OFFSET + 16)[0]
    if len(raw) != footprint:
        raise SystemExit(
            f"pack_j715_mu_smoke: raw image length {len(raw):#x} != _image_footprint {footprint:#x}"
        )

    fd_bytes = args.mu_fd.read_bytes()
    record = build_payload_record(fd_bytes, args.mode, winpe=winpe)

    macho_tool = Path(__file__).resolve().parent / "macho_boot_object.py"
    with tempfile.TemporaryDirectory(prefix=".aura-mu-", dir=args.output_macho.parent) as temp:
        tmp_path = Path(temp) / "combined.bin"
        with tmp_path.open("wb") as tmp:
            tmp.write(raw)
            tmp.write(record)
            if appended_winpe:
                append_ramdisk(tmp, args.ramdisk_header, args.ramdisk)
        subprocess.run(
            [sys.executable, str(macho_tool), str(tmp_path), str(args.output_macho)],
            check=True,
        )


if __name__ == "__main__":
    main()
