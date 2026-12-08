#!/usr/bin/env python3
"""Build loose GRAW overrides that give authored explosion fragments ground contact."""

import argparse
from collections import Counter
from contextlib import ExitStack
import mmap
from pathlib import Path
import re
import struct
from xml.parsers import expat


FRAGMENT_IMAGES = {"dirt_flakes", "greg_fragswood", "wood_splints"}
BLAST_NAME = re.compile(r"explo", re.IGNORECASE)
EXCLUDED_NAME = re.compile(r"grenade|40mm|smoke|streak|damage", re.IGNORECASE)
COLLISION = b'<mini_physics elasticity="0.2" ray_length="600" sample_period="5" />'


def effect_files(bundle):
    """Read the version 2 BNDL directory and yield the loose effect file names and spans."""
    magic, version, end = struct.unpack_from("<4sIQ", bundle)
    if (magic, version) != (b"BNDL", 2) or not 16 < end <= len(bundle):
        raise ValueError("Unsupported GRAW bundle directory")
    offset = 16
    directories = []
    while offset < end:
        tag = bundle[offset]
        offset += 1
        if tag == 3:
            if not directories and offset == end:
                return
            if not directories:
                raise ValueError("Invalid GRAW bundle directory depth")
            directories.pop()
            continue
        if tag == 2:
            begin, size = struct.unpack_from("<QI", bundle, offset)
            offset += 12
        elif tag != 1:
            raise ValueError(f"Unexpected GRAW bundle directory entry {tag}")
        offset += 1  # Entry flags.
        name_end = bundle.find(b"\0", offset, end)
        if name_end < 0:
            raise ValueError("Unterminated GRAW bundle entry name")
        name = bundle[offset:name_end].decode("latin-1")
        offset = name_end + 1
        if tag == 1:
            directories.append(name.lower())
        elif directories == ["data", "effects"] and re.fullmatch(r"e_\w+\.xml", name):
            if not end <= begin < begin + size <= len(bundle):
                raise ValueError(f"Invalid data span for {name}")
            yield name, begin, size


def vertical(attributes, name):
    values = attributes.get(name, "").split()
    if len(values) == 3:
        try:
            return float(values[2])
        except ValueError:
            pass
    return 0.0


def add_ground_contact(data):
    """Add the same mini_physics settings used for GasStation_Explo's fragments."""
    parser = expat.ParserCreate()
    tags = []
    effect = ""
    fragment = False
    add_collision = False
    insertions = []
    changed = Counter()

    def start(tag, attributes):
        nonlocal effect, fragment, add_collision
        if tag == "effect" and tags == ["effects"]:
            effect = attributes.get("name", "")
        if tag == "particle_effect":
            fragment = False
            upward = any(vertical(attributes, name) > 0 for name in (
                "velocity", "velocity_min", "velocity_max",
            ))
            add_collision = upward and vertical(attributes, "gravity") < 0
        elif "particle_effect" in tags:
            if tag in ("mini_physics", "novodex"):
                add_collision = False
            elif tag == "data" and tags[-1] == "visualizer":
                fragment |= attributes.get("image", "").lower() in FRAGMENT_IMAGES
        tags.append(tag)

    def end(tag):
        nonlocal effect
        if (tag == "particle_effect" and fragment and add_collision
                and BLAST_NAME.search(effect) and not EXCLUDED_NAME.search(effect)):
            close = parser.CurrentByteIndex
            if not data.startswith(b"</particle_effect", close):
                raise ValueError(f"Unexpected particle emitter boundary in {effect}")
            line = data.rfind(b"\n", 0, close) + 1
            indent = data[line:close]
            if indent.strip():
                indent = b""
            newline = b"\r\n" if data[line - 2:line] == b"\r\n" else b"\n"
            insertions.append((close, COLLISION + newline + indent))
            changed[effect] += 1
        tags.pop()
        if tags == ["effects"]:
            effect = ""

    parser.StartElementHandler = start
    parser.EndElementHandler = end
    parser.Parse(data, True)
    for offset, addition in reversed(insertions):
        data = data[:offset] + addition + data[offset:]
    return data, changed


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("game", type=Path, help="GRAW's installed game folder")
    cli.add_argument("output", type=Path, help="empty staging folder or Local/english/effects")
    args = cli.parse_args()
    assets = {}
    with ExitStack() as stack:
        for name in ("quick.bundle", "patch.bundle"):
            handle = stack.enter_context((args.game / "Bundles" / name).open("rb"))
            bundle = stack.enter_context(mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ))
            for filename, begin, size in effect_files(bundle):
                assets[filename] = (bundle, begin, size)
        outputs = {}
        for filename, (bundle, begin, size) in sorted(assets.items()):
            if filename in {"e_frag_grenade.xml", "e_grenade40mm.xml"}:
                continue
            data = bundle[begin:begin + size]
            if b"<particle_effect" not in data:
                continue
            patched, changes = add_ground_contact(data)
            if changes:
                outputs[args.output / filename] = patched
                print(f"{filename}: " + ", ".join(f"{effect} ({n})" for effect, n in changes.items()))

    if not outputs:
        cli.error("No matching explosion fragments found")
    for target, data in outputs.items():
        if target.exists() and target.read_bytes() != data:
            cli.error(f"Existing override differs: {target}")
    args.output.mkdir(parents=True, exist_ok=True)
    for target, data in outputs.items():
        if not target.exists():
            with target.open("xb") as handle:
                handle.write(data)


if __name__ == "__main__":
    main()
