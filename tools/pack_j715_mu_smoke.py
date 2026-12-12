#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pack a raw Aura image + gzip-compressed J715 Mu PrePi FD into a Mach-O boot object."""

import argparse
import gzip
import hashlib
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

FD_RESERVATION = 0x1E00000
CHECKPOINT_MAGIC = b"AURORAMU" + bytes(8)
PAYLOAD_MAGIC = int.from_bytes(b"J715MUP1", "little")
PAYLOAD_HDR_FMT = "<QIIQ32s"
LOAD_HEADER_OFFSET = 0x808
LOAD_HEADER_MAGIC = b"AURALOAD"


def build_payload_record(fd_bytes: bytes) -> bytes:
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
        PAYLOAD_MAGIC,
        len(fd_bytes),
        len(gz_bytes),
        ckpt_offset,
        raw_sha256,
    )
    return hdr + gz_bytes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aura_raw", type=Path, help="raw Aura binary (e.g. build/aura.bin)")
    parser.add_argument("mu_fd", type=Path, help="J715 Mu PrePi FD image")
    parser.add_argument("output_macho", type=Path, help="output Mach-O boot object")
    args = parser.parse_args()

    raw = args.aura_raw.read_bytes()
    if raw[LOAD_HEADER_OFFSET : LOAD_HEADER_OFFSET + 8] != LOAD_HEADER_MAGIC:
        raise SystemExit("pack_j715_mu_smoke: aura_raw lacks AURALOAD header")
    footprint = struct.unpack_from("<Q", raw, LOAD_HEADER_OFFSET + 16)[0]
    if len(raw) != footprint:
        raise SystemExit(
            f"pack_j715_mu_smoke: raw image length {len(raw):#x} != _image_footprint {footprint:#x}"
        )

    fd_bytes = args.mu_fd.read_bytes()
    record = build_payload_record(fd_bytes)
    combined = raw + record

    macho_tool = Path(__file__).resolve().parent / "macho_boot_object.py"
    with tempfile.NamedTemporaryFile(
        prefix=".aura-mu-combined.", dir=args.output_macho.parent, delete=False
    ) as tmp:
        tmp_path = Path(tmp.name)
        tmp.write(combined)

    try:
        subprocess.run(
            [sys.executable, str(macho_tool), str(tmp_path), str(args.output_macho)],
            check=True,
        )
    finally:
        tmp_path.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
