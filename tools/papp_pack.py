#!/usr/bin/env python3
"""Pack and validate the isolated Game OS PAPP v2 flat-image format."""

from __future__ import annotations

import argparse
import binascii
import pathlib
import struct
import sys

MAGIC = 0x50415050
VERSION = 2
HEADER = struct.Struct("<8I")
MAX_FILE_SIZE = 8 * 1024 * 1024
MAX_IMAGE_SIZE = 8 * 1024 * 1024


def inspect(path: pathlib.Path) -> tuple[tuple[int, ...], bytes]:
    size = path.stat().st_size
    if size < HEADER.size or size > MAX_FILE_SIZE:
        raise ValueError(f"file size outside [{HEADER.size}, {MAX_FILE_SIZE}]")
    raw = path.read_bytes()
    fields = HEADER.unpack_from(raw)
    magic, version, entry, text_size, data_size, bss_size, flags, crc = fields
    if magic != MAGIC:
        raise ValueError("invalid PAPP magic")
    if version != VERSION:
        raise ValueError(f"unsupported PAPP format {version}")
    if flags != 1:
        raise ValueError("CRC32 flag is required; unknown flags are rejected")
    if text_size == 0 or entry >= text_size or entry & 1:
        raise ValueError("entry point must lie inside non-empty text segment")
    payload_size = text_size + data_size
    image_size = payload_size + bss_size
    if payload_size < text_size or image_size < payload_size:
        raise ValueError("segment size arithmetic overflow")
    if image_size > MAX_IMAGE_SIZE:
        raise ValueError("image exceeds configured maximum")
    if len(raw) != HEADER.size + payload_size:
        raise ValueError("header segment sizes do not match exact file size")
    payload = raw[HEADER.size:]
    if (binascii.crc32(payload) & 0xFFFFFFFF) != crc:
        raise ValueError("payload CRC32 mismatch")
    return fields, payload


def pack(args: argparse.Namespace) -> None:
    payload = pathlib.Path(args.input).read_bytes()
    values = (args.text_size, args.data_size, args.bss_size, args.entry_offset)
    if any(v < 0 or v > 0xFFFFFFFF for v in values):
        raise ValueError("metadata value outside uint32 range")
    if (args.text_size == 0 or args.entry_offset >= args.text_size or
            args.entry_offset & 1):
        raise ValueError("entry offset must be even and inside non-empty text")
    if args.text_size + args.data_size != len(payload):
        raise ValueError("text_size + data_size must equal flat binary size")
    if args.text_size + args.data_size + args.bss_size > MAX_IMAGE_SIZE:
        raise ValueError("image exceeds configured maximum")
    crc = binascii.crc32(payload) & 0xFFFFFFFF
    header = HEADER.pack(MAGIC, VERSION, args.entry_offset, args.text_size,
                         args.data_size, args.bss_size, 1, crc)
    output = pathlib.Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(header + payload)
    fields, _ = inspect(output)
    print(f"PAPP v{fields[1]} verified: file={output.stat().st_size} "
          f"text={fields[3]} data={fields[4]} bss={fields[5]} "
          f"entry=0x{fields[2]:x} crc32={fields[7]:08x}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    packer = commands.add_parser("pack")
    packer.add_argument("input")
    packer.add_argument("output")
    packer.add_argument("--text-size", type=int, required=True)
    packer.add_argument("--data-size", type=int, default=0)
    packer.add_argument("--bss-size", type=int, default=0)
    packer.add_argument("--entry-offset", type=int, default=0)
    validator = commands.add_parser("verify")
    validator.add_argument("input")
    args = parser.parse_args()
    try:
        if args.command == "pack":
            pack(args)
        else:
            fields, _ = inspect(pathlib.Path(args.input))
            print(f"PAPP v{fields[1]} valid: text={fields[3]} data={fields[4]} "
                  f"bss={fields[5]} entry=0x{fields[2]:x} crc32={fields[7]:08x}")
    except (OSError, ValueError, struct.error) as exc:
        print(f"papp_pack: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
