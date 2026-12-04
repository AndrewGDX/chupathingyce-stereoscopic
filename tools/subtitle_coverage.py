#!/usr/bin/env python3
"""Measure exact original Xbox sound-tag coverage without reading audio or printing dialogue."""

import argparse
from collections import Counter
from pathlib import Path
import re
import struct
import zlib


MISSIONS = "a10 a30 a50 b30 b40 c10 c20 c40 d20 d40".split()
DIALOGUE_CLASSES = {19, 44, 46, 47}
XBOX_TAG_BASE = 0x803A6000
RECORD = re.compile(r'("[^"]+"|[^"]+) - "(.*)"')


def read_language(path):
    entries = {}
    for index, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        record = RECORD.fullmatch(line)
        if not record:
            raise ValueError(f"{path.name}:{index}: invalid subtitle record")
        key, value = record.groups()
        key = key.strip('"').replace("/", "\\").lower()
        if key in entries:
            raise ValueError(f"{path.name}:{index}: duplicate identifier")
        entries[key] = bool(value)
    return entries


def read_tag_cache(path):
    with path.open("rb") as file:
        header = file.read(2048)
        if len(header) != 2048 or header[:8] != b"daeh\x05\x00\x00\x00":
            raise ValueError("expected an original Xbox v5 map")
        offset, size = struct.unpack_from("<II", header, 16)
        if not 2048 <= offset <= 1024**3 or not 36 <= size <= 32 * 1024**2:
            raise ValueError("invalid tag region")
        file.seek(offset)
        if file.read(36).endswith(b"sgat"):
            file.seek(offset)
            return file.read(size)

        # Compressed Xbox maps leave the header uncompressed. Discard audio
        # and other regions before the tag cache as the zlib stream advances.
        file.seek(2048)
        decoder = zlib.decompressobj()
        skip = offset - 2048
        cache = bytearray()
        while len(cache) < size:
            chunk = decoder.unconsumed_tail or file.read(64 * 1024)
            if not chunk:
                break
            block = decoder.decompress(chunk, min(1024**2, skip + size - len(cache)))
            dropped = min(skip, len(block))
            skip -= dropped
            cache.extend(block[dropped:])
        if len(cache) != size:
            raise ValueError("incomplete tag region")
        return cache


def map_dialogue(path):
    data = read_tag_cache(path)

    def u32(offset):
        return struct.unpack_from("<I", data, offset)[0]

    def u16(offset):
        return struct.unpack_from("<H", data, offset)[0]

    def pointer(offset):
        result = u32(offset) - XBOX_TAG_BASE
        if not 0 <= result < len(data):
            raise ValueError("invalid tag address")
        return result

    if data[32:36] != b"sgat":
        raise ValueError("invalid Xbox tag cache")
    first, count = pointer(0), u32(12)
    if count > 65535 or first + count * 32 > len(data):
        raise ValueError("invalid tag table")
    for tag in range(first, first + count * 32, 32):
        if data[tag:tag + 4] != b"!dns":
            continue
        name = pointer(tag + 16)
        end = data.find(b"\x00", name, name + 256)
        if end < 0:
            raise ValueError("unterminated sound tag name")
        key = data[name:end].decode("ascii").replace("/", "\\").lower()
        definition = pointer(tag + 20)
        sound_class = u16(definition + 4)
        if sound_class not in DIALOGUE_CLASSES and not key.startswith("sound\\dialog\\"):
            continue
        ranges = u32(definition + 0x98)
        single = ranges == 1 and u16(pointer(definition + 0x9C) + 0x2C) == 1
        yield key, single


def measure(dialogue, entries):
    totals = Counter()
    for key, single in dialogue:
        if key not in entries:
            totals["missing"] += 1
        elif not entries[key]:
            totals["empty"] += 1
        elif not single:
            totals["ambiguous"] += 1
        else:
            totals["matched"] += 1
    return totals


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("subtitles", type=Path)
    parser.add_argument("maps", nargs="+", type=Path, help="Xbox maps directories, one per local audio edition")
    args = parser.parse_args()
    languages = {path.stem.removeprefix("strings_"): read_language(path)
                 for path in sorted(args.subtitles.glob("strings_*.txt"))}
    if not languages:
        parser.error("no strings_*.txt files")
    print("Language files, identifiers, empty rows")
    for language, entries in languages.items():
        print(f"{language}\t{len(entries)}\t{sum(not value for value in entries.values())}")
    print(f"Identical identifier sets: {len({frozenset(keys) for keys in languages.values()}) == 1}")
    for directory in args.maps:
        found = set()
        print(f"\nStatic sound-tag coverage for {directory.name}/")
        print("Map\tLanguage\tMatched\tMissing\tEmpty\tAmbiguous\tCoverage")
        for mission in MISSIONS:
            path = directory / f"{mission}.map"
            try:
                dialogue = list(map_dialogue(path))
            except (OSError, ValueError, struct.error, zlib.error) as problem:
                print(f"{mission}\t{problem}")
                continue
            found.update(key for key, _ in dialogue)
            for language, entries in languages.items():
                totals = measure(dialogue, entries)
                counts = [totals[key] for key in ("matched", "missing", "empty", "ambiguous")]
                coverage = f"{counts[0] / len(dialogue):.1%}" if dialogue else "n/a"
                print(mission, language, *counts, coverage, sep="\t")
        print("Export identifiers absent from the inspected maps")
        for language, entries in languages.items():
            print(f"{language}\t{len(entries.keys() - found)}")


if __name__ == "__main__":
    main()
