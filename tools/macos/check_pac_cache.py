#!/usr/bin/env python3
"""Read-only inventory of slide v5 chains in an original arm64e cache."""
import argparse
from collections import Counter
import json
import mmap
from pathlib import Path
from struct import unpack_from


def count_mapping(data, offset, length, slide, size):
    if slide + size > len(data) or size < 24 or offset + length > len(data):
        raise ValueError("invalid mapping or slide extent")
    version, page, count = unpack_from("<III", data, slide)
    if version != 5 or page not in (4096, 16384) or count * page != length or 24 + 2 * count > size:
        raise ValueError("expected complete slide v5 page table")
    plain = code = objects = addressed = pages = 0
    for i in range(count):
        start, = unpack_from("<H", data, slide + 24 + i * 2)
        if start == 0xffff:
            continue
        base = offset + i * page
        pos, end = base + start, base + page
        signed = False
        while True:
            if pos % 8 or pos + 8 > end:
                raise ValueError(f"invalid chain in page {i}")
            word, = unpack_from("<Q", data, pos)
            if word >> 63:
                signed = True
                if word & (1 << 51):
                    objects += 1
                else:
                    code += 1
                addressed += (word >> 50) & 1
            else:
                plain += 1
            skip = (word >> 52) & 2047
            if not skip:
                break
            pos += 8 * skip
        pages += signed
    return Counter(mappings=1, plain=plain, auth_code=code, auth_data=objects,
                   address_diverse=addressed, auth_pages=pages, auth_page_bytes=pages * page)


def inventory(folder):
    total = Counter()
    for path in sorted(folder.glob("dyld_shared_cache_arm64e*")):
        if not path.is_file() or path.suffix in (".symbols", ".atlas", ".map"):
            continue
        with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            if len(data) < 320 or not data[:16].startswith(b"dyld_v1") or b"arm64e" not in data[:16]:
                raise ValueError(f"unexpected header in {path.name}")
            offset, count = unpack_from("<II", data, 0x138)
            if not offset or offset + 56 * count > len(data):
                raise ValueError(f"invalid mapping table in {path.name}")
            total["cache_files"] += 1
            for i in range(count):
                _, length, start, slide, size = unpack_from("<5Q", data, offset + 56 * i)
                if size:
                    total += count_mapping(data, start, length, slide, size)
    if not total["auth_pages"]:
        raise ValueError("no authenticated chains found, check original input")
    return total


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original_cache", type=Path)
    print(json.dumps(inventory(parser.parse_args().original_cache), sort_keys=True))
