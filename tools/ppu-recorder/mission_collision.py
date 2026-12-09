#!/usr/bin/env python3
"""Export mission collision from a local GRAW PC installation for offline verification."""

import argparse
from collections import Counter, defaultdict
from contextlib import ExitStack
import json
from pathlib import Path
import re
import struct
from xml.etree import ElementTree as ET

import numpy as np

from collision_export import BOX_FACES, CORNERS, bake_fingerprint, points_in_scene, read_bake, snapshot

WORLD_LAYERS = ("static", "small_static", "static_addon")
LIVE_SLOTS = {"13", "28"}
BACKGROUND_SLOTS = {"34"}
LIVE_TEMPLATES = {"affectable", "debris", "mover", "prop", "small_prop"}
OBJECT, MODEL = 0x0FFCD100, 0x62212D88
GEOMETRY, TOPOLOGY = 0x7AB072D3, 0x4C507A13

# Same spacing as the shim's local floor verifier.
PROBES = (
    (0, 0), (3, 0), (-3, 0), (0, 3), (0, -3),
    (8, 0), (-8, 0), (0, 8), (0, -8),
    (7, 7), (-7, -7), (7, -7), (-7, 7),
    (12, 0), (-12, 0), (0, 12), (0, -12),
)


def bundle_index(stream):
    magic, version, length = struct.unpack("<4sIQ", stream.read(16))
    archive_size = stream.seek(0, 2)
    if (magic, version) != (b"BNDL", 2) or not 0 < length <= min(16 * 1024 * 1024, archive_size - 16):
        raise ValueError("Unsupported GRAW bundle header")
    stream.seek(16)
    table = stream.read(length)
    directories = []
    cursor = 0
    extent = None
    while cursor < len(table):
        opcode = table[cursor]
        cursor += 1
        if opcode in (0, 3) and not directories:
            break
        if opcode == 3:
            directories.pop()
        elif opcode == 2:
            extent = struct.unpack_from("<QI", table, cursor)
            cursor += 12
        elif opcode == 1:
            directory = extent is None
            if directory:
                if table[cursor] != 1:
                    raise ValueError("Invalid bundle directory")
                cursor += 1
            end = table.index(0, cursor)
            leaf = table[cursor:end].decode("latin1").lower()
            cursor = end + 1
            if directory:
                directories.append(leaf)
            else:
                offset, size = extent
                if not 16 <= offset <= archive_size or size > archive_size - offset:
                    raise ValueError(f"Invalid extent for {leaf}")
                yield "/".join((*directories, leaf)), (stream, offset, size)
                extent = None
        else:
            raise ValueError(f"Unexpected bundle index opcode {opcode}")
    if directories or extent is not None:
        raise ValueError("Incomplete bundle index")


def archive_read(entries, path):
    stream, offset, size = entries[path.lstrip("/").lower()]
    stream.seek(offset)
    return stream.read(size)


def expand_xml(raw):
    text = re.sub(r"<!--.*?-->", "", raw.decode("latin1"), flags=re.S)
    definitions = {}

    def define(match):
        name, params, body = match.groups()
        definitions[name] = ([part.strip() for part in params.split(",") if part.strip()], body)
        return ""

    def expand(match):
        name, args = match.groups()
        if name not in definitions:
            return match[0]
        params, body = definitions[name]
        values = [part.strip() for part in args.split(",") if part.strip()]
        if len(params) != len(values):
            return match[0]
        for param, value in zip(params, values):
            body = re.sub(r"\$" + re.escape(param) + r"\b", lambda _: value, body)
        return body

    text = re.sub(r'<xdefine\s+name="(\w+)\s*\(([^"]*)\)"[^>]*>(.*?)</xdefine>', define, text, flags=re.S)
    for _ in range(4):
        expanded = re.sub(r"@(\w+)\s*\(([^()]*)\)", expand, text)
        if expanded == text:
            break
        text = expanded
    return text


def read_xml(raw, root_name):
    # Some source files contain invalid comments, undeclared xi prefixes or
    # editor notes after the closing root. None of those are placement data.
    text = expand_xml(raw)
    begin = re.search(r"<" + root_name + r"(?=[\s>/])", text)
    end = text.rfind(f"</{root_name}>")
    if begin is not None and end > begin.start():
        text = text[begin.start():end + len(root_name) + 3]
    text = re.sub(r"(<\s*/?)xi:", r"\1", text)
    text = re.sub(r"&(?!#\d+;|#x[0-9a-fA-F]+;|(?:amp|quot|apos|lt|gt);)", "&amp;", text)
    return ET.fromstring(text)


def read_compiled_xml(raw):
    magic, count = struct.unpack_from("<4sI", raw)
    if magic != b"XML\x01" or count > len(raw) - 8:
        raise ValueError("Unsupported compiled XML")
    cursor = 8
    strings = []
    for _ in range(count):
        end = raw.index(0, cursor)
        strings.append(raw[cursor:end].decode("latin1"))
        cursor = end + 1

    def word():
        nonlocal cursor
        value, = struct.unpack_from("<I", raw, cursor)
        cursor += 4
        return value

    def node(depth):
        if depth >= 64 or word() != 1:
            raise ValueError("Unsupported compiled XML node")
        element = ET.Element(strings[word()])
        for _ in range(word()):
            name = strings[word()]
            element.set(name, strings[word()])
        for _ in range(word()):
            element.append(node(depth + 1))
        return element

    root = node(0)
    if any(raw[cursor:]):
        raise ValueError("Unsupported compiled XML footer")
    return root


def archive_xml(entries, path, root_name):
    try:
        return read_xml(archive_read(entries, path), root_name)
    except (ET.ParseError, KeyError) as source_error:
        try:
            root = read_compiled_xml(archive_read(entries, path + ".bin"))
            if root.tag != root_name:
                raise ValueError("Unexpected compiled XML root")
            return root
        except (IndexError, KeyError, ValueError, struct.error):
            raise source_error


def attributes(text):
    return dict(re.findall(r'(\w+)\s*=\s*"([^"]*)"', text))


def unit_models(entries):
    models = {}
    for path in entries:
        if not path.startswith("data/units/") or not path.endswith(".xml"):
            continue
        text = expand_xml(archive_read(entries, path))
        # Extract complete unit definitions even if another directive in the
        # surrounding unit file uses proprietary XML syntax.
        for unit in re.finditer(r"<unit(?=\s)([^>]*)>(.*?)</unit>", text, re.S):
            model = re.search(r"<model\s+([^>]+)>", unit[2])
            name = attributes(unit[1]).get("name", "").lower()
            if model is None or not name or "$" in name:
                continue
            filename = attributes(model[1]).get("file", "").replace("\\", "/").lower()
            if filename:
                slot = attributes(unit[1]).get("slot")
                asset_path = filename.lstrip("/")
                if not asset_path.startswith("data/"):
                    asset_path = "data/objects/" + asset_path
                models.setdefault(name, set()).add((slot, asset_path))
    return models


def asset_xml(entries, path, included=()):
    if path in included or len(included) >= 16:
        raise ValueError("Recursive asset include")
    root = archive_xml(entries, path, "dynamic_object")
    for include in root.findall("include"):
        target, _, selection = include.get("href", "").lower().partition("#")
        if selection == "xpointer(/dynamic_object/*)":
            root.extend(asset_xml(entries, target.lstrip("/"), (*included, path)))
    return root


def diesel_sections(raw):
    sections = {}
    nodes = {}
    pos = 4
    for _ in range(struct.unpack_from("<I", raw)[0]):
        tag, key, length = struct.unpack_from("<III", raw, pos)
        pos += 12
        end = pos + length
        if end > len(raw) or key in sections:
            raise ValueError("Invalid Diesel section length or ID")
        sections[key] = tag, memoryview(raw)[pos:end]
        pos = end
    if pos != len(raw):
        raise ValueError("Unrecognised trailing Diesel data")
    for key, (tag, payload) in sections.items():
        if tag not in (OBJECT, MODEL):
            continue
        name, data = bytes(payload).split(b"\0", 1)
        if struct.unpack_from("<I", data)[0]:
            continue
        matrix = np.frombuffer(data, "<f4", 16, 68).reshape(4, 4).astype(float)
        parent, = struct.unpack_from("<I", data, 145)
        nodes[key] = name.decode("latin1").lower(), matrix, parent, data if tag == MODEL else None
    return sections, nodes


def mesh_geometry(sections, nodes, key, orientation, shape, padding):
    _, matrix, parent, data = nodes[key]
    version, geometry_link, topology_link = struct.unpack_from("<3I", data, 149)
    if version != 3:
        raise ValueError(f"Unsupported Diesel mesh version {version}")
    geometry_key, topology_key = struct.unpack_from("<2I", sections[geometry_link][1])
    if topology_key != struct.unpack_from("<I", sections[topology_link][1])[0]:
        raise ValueError("Inconsistent Diesel topology references")
    geometry_type, geometry = sections[geometry_key]
    topology_type, topology = sections[topology_key]
    if (geometry_type, topology_type) != (GEOMETRY, TOPOLOGY):
        raise ValueError("Unexpected Diesel section type for collision")
    count, channels = struct.unpack_from("<2I", geometry)
    primitive, indices = struct.unpack_from("<2I", topology)
    if not count or not channels or primitive != 3 or not indices or indices % 3:
        raise ValueError("Unsupported collision mesh layout")
    if struct.unpack_from("<2I", geometry, 8) != (3, 1):
        raise ValueError("Collision mesh has no leading XYZ position channel")
    points = np.frombuffer(geometry, "<f4", 3 * count, 8 + 8 * channels).reshape(-1, 3).astype(float)
    faces = np.frombuffer(topology, "<u2", indices, 8).reshape(-1, 3)
    visited = {key}
    while parent and parent != orientation:
        if parent in visited:
            raise ValueError("Cyclic Diesel object transform")
        visited.add(parent)
        _, transform, parent, _ = nodes[parent]
        matrix = matrix @ transform

    if shape == "box":
        low, high = points.min(axis=0) - padding, points.max(axis=0) + padding
        if np.any(low >= high):
            raise ValueError("Empty authored box")
        points = np.where(CORNERS < 0, low, high)
        faces = BOX_FACES
    points = points @ matrix[:3, :3] + matrix[3, :3]
    if not np.isfinite(points).all():
        raise ValueError("Non-finite collision transform")
    return points[np.asarray(faces)]


def asset_mesh(entries, path):
    root = asset_xml(entries, path)
    model = root.find("diesel")
    if model is None or not model.get("file"):
        return None, ["no Diesel model"]
    objects = []
    issues = []
    for body in root:
        if body.tag not in ("body", "bodies") or body.get("template") == "no_collision":
            continue
        if (body.get("template") in LIVE_TEMPLATES or body.get("fixed") == "false"
                or body.get("start_active") == "false"):
            continue
        for obj in body.findall("object"):
            shape = obj.get("collision_type", "none")
            name = obj.get("name", "").lower()
            if shape in ("mesh_mopp", "mesh", "box"):
                objects.append((name, shape, obj.get("padding", "0")))
            elif shape != "none":
                issues.append(f"{name}: unsupported collider {shape}")
    if not objects:
        return None, issues

    sections, nodes = diesel_sections(archive_read(entries, model.get("file")))
    names = {data[0]: key for key, data in nodes.items() if data[3] is not None}
    root_name = model.get("orientation_object", "").lower()
    orientation = next((key for key, data in nodes.items() if data[0] == root_name), 0)
    if root_name and not orientation:
        raise ValueError(f"Missing orientation node {root_name}")
    parts = []
    for name, shape, padding in objects:
        try:
            parts.append(mesh_geometry(sections, nodes, names[name], orientation, shape, float(padding)))
        except (KeyError, IndexError, ValueError, struct.error) as error:
            issues.append(f"{name}: {error}")
    return np.concatenate(parts) if parts else None, issues


def placement_rotation(rotation):
    # Surface comparison is required before treating this editor Euler
    # convention as a verified physics transform.
    angles = np.radians([float(rotation.get(axis, "0")) for axis in ("pitch", "yaw", "roll")])
    sx, sy, sz = np.sin(angles)
    cx, cy, cz = np.cos(angles)
    pitch = np.array([[1, 0, 0], [0, cx, sx], [0, -sx, cx]])
    yaw = np.array([[cy, 0, -sy], [0, 1, 0], [sy, 0, cy]])
    roll = np.array([[cz, sz, 0], [-sz, cz, 0], [0, 0, 1]])
    return pitch @ yaw @ roll


def mission_collision(entries, mission, world_file):
    models = unit_models(entries)
    path = f"data/levels/{mission}/xml/{world_file}.xml"
    world = archive_xml(entries, path, "worlds").find("world")
    if world is None or world.get("level_name", "").lower() != mission:
        raise ValueError("Mission and world placement file do not match")
    cache = {}
    counts = {layer: Counter() for layer in WORLD_LAYERS}
    issues = Counter()
    pieces = []
    metadata = []
    triangle_count = 0
    for layer in WORLD_LAYERS:
        for unit in world.findall(f"{layer}/unit"):
            name = unit.get("name", "").lower()
            position, rotation = unit.find("position"), unit.find("rotation")
            choices = models.get(name, ())
            if len(choices) != 1 or position is None or rotation is None:
                counts[layer]["unresolved"] += 1
                issues[f"{name}: unresolved unit or pose"] += 1
                continue
            slot, model_path = next(iter(choices))
            if slot in LIVE_SLOTS | BACKGROUND_SLOTS:
                counts[layer]["background" if slot in BACKGROUND_SLOTS else "live"] += 1
                continue
            if model_path not in cache:
                try:
                    cache[model_path] = asset_mesh(entries, model_path)
                except (ET.ParseError, KeyError, ValueError, struct.error) as error:
                    cache[model_path] = None, [str(error)]
            model, missing = cache[model_path]
            issues.update(f"{name}: {warning}" for warning in missing)
            counts[layer]["partial" if missing and model is not None else
                          "unresolved" if missing else
                          "exported" if model is not None else "no fixed collision"] += 1
            if model is None:
                continue
            origin = [float(position.get(f"pos_{axis}", "0")) for axis in "xyz"]
            vertices = (model @ placement_rotation(rotation) + origin) / 100.0
            if not np.isfinite(vertices).all():
                raise ValueError(f"Non-finite position for {name}")
            pieces.append(vertices.astype("<f4"))
            metadata.append({"id": unit.get("unit_id"), "name": name, "layer": layer,
                             "slot": slot, "asset": model_path, "first": triangle_count,
                             "count": len(vertices)})
            triangle_count += len(vertices)
    if not pieces:
        raise ValueError("No collision triangles resolved")
    return np.concatenate(pieces), metadata, counts, issues


def floor_at(triangles, xy, bottom, top):
    a = triangles[:, 0, :]
    e = triangles[:, 1, :] - a
    f = triangles[:, 2, :] - a
    area = np.cross(e, f)
    length = np.linalg.norm(area, axis=1)
    steep = np.abs(area[:, 2]) > 0.5 * length
    a, e, f, vertical = a[steep], e[steep], f[steep], area[steep, 2]
    d = xy - a[:, :2]
    u = (d[:, 0] * f[:, 1] - d[:, 1] * f[:, 0]) / vertical
    v = (e[:, 0] * d[:, 1] - e[:, 1] * d[:, 0]) / vertical
    heights = a[:, 2] + u * e[:, 2] + v * f[:, 2]
    epsilon = 0.00001
    valid = (u >= -epsilon) & (v >= -epsilon) & (u + v <= 1 + epsilon) & (heights >= bottom) & (heights <= top)
    return float(heights[valid].max()) if valid.any() else None


def compare_capture(triangles, reference, origin):
    # Reference is world-space triangle soup from recorder meshes and fixed
    # boxes. It measures geometry agreement and does not emulate the solver.
    xy = origin[:2]
    occupied = (triangles[:, :, :2].min(axis=1) <= xy + 12).all(axis=1)
    occupied &= (triangles[:, :, :2].max(axis=1) >= xy - 12).all(axis=1)
    nearby = triangles[occupied]
    samples = []
    for offset in PROBES:
        point = xy + offset
        candidate = floor_at(nearby, point, origin[2] - 10, origin[2] + 6)
        recorded = floor_at(reference, point, origin[2] - 10, origin[2] + 6)
        match = candidate is not None and recorded is not None and abs(candidate - recorded) <= 0.025
        samples.append({"offset_m": offset, "export_m": candidate, "recorded_m": recorded, "match": match})
    return {"origin_m": origin.tolist(), "matches": sum(sample["match"] for sample in samples),
            "recorded_hits": sum(sample["recorded_m"] is not None for sample in samples),
            "export_only": sum(sample["recorded_m"] is None and sample["export_m"] is not None for sample in samples),
            "both_miss": sum(sample["recorded_m"] is None and sample["export_m"] is None for sample in samples),
            "samples": samples}


def triangle_keys(triangles):
    # Keep orientation and size. Remove translation and vertex ordering.
    coordinates = np.rint(100 * (triangles - triangles.min(axis=1, keepdims=True))).astype(np.int32)
    order = np.lexsort((coordinates[:, :, 2], coordinates[:, :, 1], coordinates[:, :, 0]), axis=1)
    return np.take_along_axis(coordinates, order[:, :, None], axis=1).reshape(-1, 9)


def static_shapes(scene, meshes):
    triangles, boxes = [], []
    for actor in scene.actors.values():
        if actor.dynamic:
            continue
        for shape in actor.shapes:
            if shape.kind == 6 and shape.mesh in meshes:
                points, faces = meshes[shape.mesh]
                triangles.append(points_in_scene(actor, shape, points)[faces])
            elif shape.kind == 2:
                boxes.append(points_in_scene(actor, shape, shape.points())[np.asarray(BOX_FACES)])
    return triangles, boxes


def align_recording(triangles, placements, recording, emitter, age):
    shot, scenes, meshes = snapshot(recording, emitter, age)
    centres = triangles.mean(axis=1)
    inside = (np.abs(centres[:, :2] - shot.position[:2]) <= 55.0).all(axis=1)
    placement_end = [p["first"] + p["count"] for p in placements]
    owners = np.searchsorted(placement_end, np.flatnonzero(inside), side="right")
    by_shape = defaultdict(list)
    for owner, key, centre in zip(owners, triangle_keys(triangles[inside]), centres[inside]):
        by_shape[tuple(key)].append((owner, centre))

    matches = []
    for scene in scenes:
        if scene is shot.scene:
            continue
        level, boxes = static_shapes(scene, meshes)
        if not level:
            continue
        # Meshes can be repeated in the recorder. Give each position and
        # triangle shape only one vote, even when actors share their vertices.
        recorded = np.concatenate(level)
        keys = triangle_keys(recorded)
        centres = recorded.mean(axis=1)
        seen = set()
        votes = defaultdict(dict)
        for key, centre in zip(keys, centres):
            signature = tuple(key)
            options = by_shape.get(signature, ())
            if not 0 < len(options) <= 24:
                continue
            record_key = (signature, tuple(np.rint(100 * centre).astype(np.int32)))
            if record_key in seen:
                continue
            seen.add(record_key)
            for owner, expected in options:
                shift = expected - centre
                if abs(shift[2]) > 0.025:
                    continue
                bucket = tuple(np.rint(40 * shift[:2]).astype(np.int32))
                votes[bucket][record_key] = (shift, centre, owner)
        ordered = sorted(votes.values(), key=len, reverse=True)
        if not ordered:
            continue
        best = list(ordered[0].values())
        runner_up = len(ordered[1]) if len(ordered) > 1 else 0
        if len(best) < 16 or len(best) < max(runner_up + 8, runner_up * 1.5):
            continue
        shift = np.median([entry[0] for entry in best], axis=0)
        # GRAW's level scene is translated horizontally. Preserve world Z.
        shift[2] = 0
        inliers = [entry for entry in best if np.max(np.abs(entry[0] - shift)) <= .015]
        if len(inliers) < 16 or len({entry[2] for entry in inliers}) < 3:
            continue
        spread = np.ptp([entry[1] for entry in inliers], axis=0)
        if np.any(spread[:2] < 12):
            continue
        reference = np.concatenate((*level, *boxes)) + shift
        comparison = compare_capture(triangles, reference, shot.position.astype(float))
        comparison.update({"scene": f"{scene.address:08x}", "offset_m": shift.tolist(),
                           "anchors": len(inliers), "runner_up_votes": runner_up})
        matches.append(comparison)
    if not matches:
        raise ValueError(f"Emitter {emitter} in {recording.name} has no unique match to the mission")
    # Favour coverage around this blast over a larger scene across town.
    best = max(matches, key=lambda result: (result["recorded_hits"], result["matches"], result["anchors"]))
    best.update({"recording": recording.name, "emitter": emitter, "snapshot_age_s": age})
    return best


def validate_preload_bake(comparison, path):
    samples = comparison["samples"]
    near = sum(sample["match"] for sample in samples[:5])
    far = sum(sample["match"] for sample in samples[5:])
    mismatches = sum(not sample["match"] and
                     (sample["recorded_m"] is not None or sample["export_m"] is not None) for sample in samples)
    if near < 3 or far < 5 or mismatches > 2:
        raise ValueError(f"Recorded floor at emitter {comparison['emitter']} fails mission preload checks")
    read_bake(path, np.array(comparison["origin_m"]))
    return bake_fingerprint(path)


def write_mission_preload(path, mission, triangles, bakes):
    if not 0 < len(triangles) <= 1_200_000 or np.max(np.abs(triangles)) > 2048:
        raise ValueError("Mission mesh exceeds the runtime preload bounds")
    if not 0 < len(bakes) <= 16:
        raise ValueError("A mission preload can cover up to 16 distinct bakes")
    with path.open("wb") as stream:
        stream.write(struct.pack("<4sIII", b"PXM1", len(triangles), len(bakes), int(mission[-2:])))
        for key, count in bakes:
            stream.write(struct.pack("<QII", key, count, 0))
        np.asarray(triangles, dtype="<f4").tofile(stream)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game", type=Path, required=True)
    parser.add_argument("--mission", required=True, help="Mission folder such as mission09")
    parser.add_argument("--world", choices=("world", "world_ni"), default="world")
    parser.add_argument("--out", type=Path, required=True, help="New output directory")
    parser.add_argument("--compare", nargs=4, action="append", default=[], metavar=("X", "Y", "Z", "REFERENCE_F32"),
                        help="Compare with recorded world-space triangles around a blast, in metres")
    parser.add_argument("--match-recording", nargs=2, action="append", default=[], metavar=("RECORDING", "EMITTER"),
                        help="Match recorded static PhysX geometry to the mission before comparing floors")
    parser.add_argument("--preload-bake", nargs=3, action="append", default=[],
                        metavar=("RECORDING", "EMITTER", "BAKE"),
                        help="Write runtime mission collision for a bake from this verified recording and emitter")
    parser.add_argument("--age", type=float, default=3.5, help="Seconds of recording to include after the emitter")
    args = parser.parse_args()

    mission = args.mission.lower()
    if not re.fullmatch(r"mission[0-9]{2}", mission):
        parser.error("--mission must be a campaign folder such as mission09")
    if args.preload_bake and not 1 <= int(mission[-2:]) <= 11:
        parser.error("--preload-bake requires a campaign mission between mission01 and mission11")
    try:
        with ExitStack() as opened:
            entries = {}
            for name in ("quick.bundle", "patch.bundle"):
                path = args.game / "Bundles" / name
                if name == "patch.bundle" and not path.is_file():
                    continue
                entries.update(bundle_index(opened.enter_context(path.open("rb"))))
            triangles, units, counts, issues = mission_collision(entries, mission, args.world)
        comparisons = []
        for x, y, z, reference_path in args.compare:
            origin = np.array([float(x), float(y), float(z)])
            reference = np.fromfile(reference_path, dtype="<f4").reshape(-1, 3, 3)
            if not len(reference) or not np.isfinite(reference).all() or not np.isfinite(origin).all():
                raise ValueError(f"Invalid comparison data {reference_path}")
            comparisons.append(compare_capture(triangles, reference, origin))
        if not 0 <= args.age <= 60:
            raise ValueError("--age must be between 0 and 60 seconds")
        matches = {}
        for recording, emitter, *_ in (*args.match_recording, *args.preload_bake):
            if int(emitter) < 1:
                raise ValueError("Emitter numbers start at 1")
            key = (Path(recording).resolve(), int(emitter))
            if key not in matches:
                matches[key] = align_recording(triangles, units, *key, args.age)
        comparisons.extend(matches.values())
        bakes = {}
        for recording, emitter, bake in args.preload_bake:
            key = (Path(recording).resolve(), int(emitter))
            bakes[validate_preload_bake(matches[key], Path(bake))] = {"file": Path(bake).name,
                                                                     "emitter": int(emitter)}
        args.out.mkdir(parents=True)
        np.savez_compressed(args.out / "collision.npz", triangles=triangles)
        bounds = [triangles.min(axis=(0, 1)).tolist(), triangles.max(axis=(0, 1)).tolist()]
        report = {"mission": mission, "world": args.world, "units": len(units),
                  "triangles": len(triangles), "bounds_m": bounds, "placements": counts,
                  "issues": dict(issues.most_common()), "comparisons": comparisons}
        if bakes:
            write_mission_preload(args.out / f"{mission}.bin", mission, triangles, bakes)
            report["preload_bakes"] = list(bakes.values())
        for name, content in (("coverage.json", report), ("placements.json", units)):
            (args.out / name).write_text(json.dumps(content, indent=2) + "\n", encoding="utf-8")
    except (OSError, ET.ParseError, KeyError, ValueError, struct.error) as error:
        parser.exit(1, f"{error}\n")
    print(f"{mission} {args.world}: {len(triangles):,} collision triangles from {len(units):,} placements")
    for comparison in comparisons:
        anchors = f", {comparison['anchors']:,} triangle anchors" if "anchors" in comparison else ""
        print(f"  {comparison['matches']}/{comparison['recorded_hits']} recorded heights match "
              f"at {comparison['origin_m']}{anchors}")


if __name__ == "__main__":
    main()
