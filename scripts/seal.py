#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Seal a ZMK image for Dygma's Sonsei bootloader.

Bazecor writes Wireless_neuron.bin as a 4 KiB seal page followed by the
program. The seal is eight little-endian 32-bit words:

    seal version (2), seal size (32), seal CRC-32 (computed with this word 0),
    device id ("DYSO"), program start, program size, program CRC-32,
    program version (major | minor << 8 | patch << 16)

The file is zero-padded to a multiple of 256 bytes.
"""

import argparse
import re
import struct
import zlib

SEAL_VERSION = 2
SEAL_SIZE = 32
DEVICE_SONSEI = 0x4F535944  # "DYSO"
SEAL_PAGE = 4096
FLASH_PAGE = 256


def pack_version(text: str) -> int:
    parts = [int(p) for p in re.findall(r"\d+", text)][:4]
    if not parts or any(p > 255 for p in parts):
        raise SystemExit(f"bad version: {text!r}")
    parts += [0] * (4 - len(parts))
    return parts[0] | parts[1] << 8 | parts[2] << 16 | parts[3] << 24


def seal(program: bytes, start: int, version: int) -> bytes:
    words = [SEAL_VERSION, SEAL_SIZE, 0, DEVICE_SONSEI, start, len(program),
             zlib.crc32(program), version]
    words[2] = zlib.crc32(struct.pack("<8I", *words))
    return struct.pack("<8I", *words)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--start", type=lambda x: int(x, 0), default=0x27000,
                        help="program start address (default 0x27000)")
    parser.add_argument("--version", default="0.1.0")
    parser.add_argument("input", help="zmk.bin")
    parser.add_argument("output", help="Wireless_neuron.bin")
    args = parser.parse_args()

    with open(args.input, "rb") as f:
        program = f.read()
    image = seal(program, args.start, pack_version(args.version)).ljust(SEAL_PAGE, b"\0")
    image += program
    image = image.ljust(-(-len(image) // FLASH_PAGE) * FLASH_PAGE, b"\0")
    with open(args.output, "wb") as f:
        f.write(image)
    print(f"{args.output}: program 0x{args.start:x}, {len(program)} bytes, "
          f"CRC 0x{zlib.crc32(program):08x}")


if __name__ == "__main__":
    main()
