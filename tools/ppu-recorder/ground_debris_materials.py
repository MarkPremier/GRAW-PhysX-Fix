#!/usr/bin/env python3
"""Generate GRAW loose material overrides for placed rubble and street litter."""

import argparse
from contextlib import ExitStack
from pathlib import Path
from xml.etree import ElementTree as ET

from mission_collision import archive_read, bundle_index, read_compiled_xml


MATERIALS = {
    "brush/debris/materials.xml": ("brush_debris", "clip_plane", "0 0 -1 1500", "0 0 -1 3800"),
    "brush/trash/materials.xml": ("scatter_trash", "clip_plane", "0 0 -1 1500", "0 0 -1 3800"),
    **{f"brush/flyers/materials_var{i:02d}.xml":
       ("flyer", "variable[@name='fade']", "1200 1600 0", "3100 3500 0") for i in range(3)},
}


def extend_material(raw, parse, material_name, setting, old, new):
    before = parse(raw)
    path = f"./material[@name='{material_name}']/{setting}"
    fields = before.findall(path)
    old_bytes, new_bytes = old.encode("ascii"), new.encode("ascii")
    if len(fields) != 1 or fields[0].get("value") != old or raw.count(old_bytes) != 1:
        raise ValueError(f"Unexpected distance for {material_name} {setting}")
    # Keep compiled string-table offsets and every other material byte intact.
    if len(old_bytes) != len(new_bytes):
        raise ValueError("Distance edit must keep the original string length")
    patched = raw.replace(old_bytes, new_bytes, 1)
    after = parse(patched)
    field = after.find(path)
    if field is None or field.get("value") != new:
        raise ValueError(f"Could not verify edit for {material_name} {setting}")
    field.set("value", old)
    if ET.tostring(before) != ET.tostring(after):
        raise ValueError(f"Unexpected changes to {material_name}")
    return patched


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--game", type=Path, required=True, help="Installed GRAW directory")
    cli.add_argument("--out", type=Path, required=True, help="Staging directory or Local/english")
    args = cli.parse_args()
    try:
        outputs = {}
        with ExitStack() as stack:
            entries = {}
            for bundle in ("quick.bundle", "patch.bundle"):
                stream = stack.enter_context((args.game / "Bundles" / bundle).open("rb"))
                entries.update(bundle_index(stream))
            for relative, spec in MATERIALS.items():
                for suffix, parse in (("", ET.fromstring), (".bin", read_compiled_xml)):
                    asset = f"objects/{relative}{suffix}"
                    outputs[args.out / asset] = extend_material(archive_read(entries, f"data/{asset}"), parse, *spec)
        for path, data in outputs.items():
            if path.exists() and path.read_bytes() != data:
                raise ValueError(f"Existing override differs: {path}")
        for path, data in outputs.items():
            if not path.exists():
                path.parent.mkdir(parents=True, exist_ok=True)
                with path.open("xb") as stream:
                    stream.write(data)
        print(f"Verified {len(outputs)} rubble and litter material override files")
    except (OSError, ValueError, KeyError, ET.ParseError) as error:
        cli.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
