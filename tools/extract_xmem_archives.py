#!/usr/bin/env python3
"""Expand Forza Xbox LZX ZIP members into the game's loose media layout."""

from __future__ import annotations

import argparse
import pathlib
import struct
import subprocess
import tempfile
import zlib
import zipfile


def extract_member(archive: pathlib.Path, info: zipfile.ZipInfo,
                   decoder: pathlib.Path, destination: pathlib.Path) -> None:
    if info.flag_bits & 1:
        raise RuntimeError(f"encrypted ZIP member is unsupported: {info.filename}")
    member_path = pathlib.PurePosixPath(info.filename)
    if member_path.is_absolute() or ".." in member_path.parts:
        raise RuntimeError(f"unsafe ZIP member path: {info.filename}")
    destination.parent.mkdir(parents=True, exist_ok=True)

    if info.compress_type == zipfile.ZIP_STORED:
        with zipfile.ZipFile(archive) as zf:
            payload = zf.read(info)
        write_verified(destination, info, payload)
        return
    if info.compress_type != 21:
        raise RuntimeError(f"unsupported ZIP method {info.compress_type}: {info.filename}")

    with archive.open("rb") as source:
        source.seek(info.header_offset)
        header = source.read(30)
        if len(header) != 30 or header[:4] != b"PK\x03\x04":
            raise RuntimeError(f"invalid local ZIP header: {info.filename}")
        name_length, extra_length = struct.unpack_from("<HH", header, 26)
        source.seek(info.header_offset + 30 + name_length + extra_length)
        compressed = source.read(info.compress_size)
    if len(compressed) != info.compress_size:
        raise RuntimeError(f"truncated compressed member: {info.filename}")

    with tempfile.TemporaryDirectory(prefix="xmem-") as temp_dir:
        temp = pathlib.Path(temp_dir)
        packed = temp / "member.lzx"
        unpacked = temp / "member.bin"
        packed.write_bytes(compressed)
        result = subprocess.run(
            [str(decoder), str(packed), str(unpacked), str(info.file_size)],
            capture_output=True, text=True, check=False,
        )
        if result.returncode != 0:
            raise RuntimeError(f"LZX failed for {info.filename}: {result.stderr.strip()}")
        if not unpacked.is_file():
            raise RuntimeError(f"LZX produced no output for {info.filename}")
        with unpacked.open("rb") as data:
            write_verified(destination, info, data.read())


def write_verified(destination: pathlib.Path, info: zipfile.ZipInfo,
                   payload: bytes) -> None:
    if len(payload) != info.file_size:
        raise RuntimeError(f"size mismatch for {info.filename}: {len(payload)} != {info.file_size}")
    if (zlib.crc32(payload) & 0xFFFFFFFF) != info.CRC:
        raise RuntimeError(f"CRC mismatch for {info.filename}")
    destination.write_bytes(payload)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("media", type=pathlib.Path, help="game media directory")
    parser.add_argument("decoder", type=pathlib.Path, help="unxmem LZX decoder executable")
    args = parser.parse_args()
    media = args.media.resolve()
    decoder = args.decoder.resolve()
    if not media.is_dir() or not decoder.is_file():
        parser.error("media directory or decoder executable does not exist")

    total_files = 0
    total_bytes = 0
    failures: list[str] = []
    for archive in sorted(media.glob("*.zip")):
        extracted = 0
        with zipfile.ZipFile(archive) as zf:
            for info in zf.infolist():
                if info.is_dir():
                    continue
                target = (media / archive.stem).joinpath(*pathlib.PurePosixPath(info.filename).parts)
                target_resolved = target.resolve()
                if not target_resolved.is_relative_to(media):
                    raise RuntimeError(f"ZIP member escaped media directory: {info.filename}")
                try:
                    extract_member(archive, info, decoder, target_resolved)
                except Exception as error:
                    failures.append(f"{archive.name}:{info.filename}: {error}")
                    continue
                extracted += 1
                total_files += 1
                total_bytes += info.file_size
        print(f"{archive.name}: {extracted} members extracted, {len(failures)} failures so far", flush=True)

    print(f"Complete: {total_files} members, {total_bytes:,} bytes, {len(failures)} failures", flush=True)
    for failure in failures:
        print(f"FAILED: {failure}", flush=True)
    return 2 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
