#!/usr/bin/env python3
"""Export the level collision, particle bake and mirrors for one recorded GRAW blast."""

import argparse
from dataclasses import dataclass, field
from itertools import product
import json
from pathlib import Path
import re
import shutil
import struct

import numpy as np

from analyze import (
    KINDS, R_ACTORS, R_ACTOR_INFO, R_EMITTER, R_FLUID, R_FLUID_REL,
    R_PARTICLES, R_SCENE, R_TRIMESH, read_records,
)

CORNERS = np.array(list(product((-1, 1), repeat=3)))
BOX_FACES = [
    (0, 1, 3), (0, 3, 2), (4, 6, 7), (4, 7, 5),
    (0, 4, 5), (0, 5, 1), (2, 3, 7), (2, 7, 6),
    (0, 2, 6), (0, 6, 4), (1, 5, 7), (1, 7, 3),
]
CORNER_TOL = 0.004
OFFSET_TOL = 0.003


@dataclass
class Shape:
    kind: int
    pose: np.ndarray
    dimensions: tuple
    mesh: tuple
    vertices: np.ndarray

    def points(self):
        return CORNERS * self.dimensions if self.kind == 2 else self.vertices


@dataclass
class Actor:
    address: int
    dynamic: bool
    pose: np.ndarray
    time: float
    shapes: list


@dataclass
class Scene:
    address: int
    created: float
    actors: dict = field(default_factory=dict)


@dataclass
class Shot:
    scene: Scene
    fluid: int
    emitter: int
    seconds: float
    position: np.ndarray
    particles: np.ndarray | None = None
    particle_time: float | None = None


def parse_actor(payload, time):
    scene, address, dynamic = struct.unpack_from("<III", payload)
    pose = np.frombuffer(payload, "<f4", 12, 12)
    count, = struct.unpack_from("<I", payload, 60)
    offset = 64
    shapes = []
    for _ in range(count):
        _, kind = struct.unpack_from("<II", payload, offset)
        local = np.frombuffer(payload, "<f4", 12, offset + 8)
        dims = struct.unpack_from("<3f", payload, offset + 56)
        key = struct.unpack_from("<3I", payload, offset + 56)
        vertices, = struct.unpack_from("<I", payload, offset + 68)
        points = np.frombuffer(payload, "<f4", vertices * 3, offset + 72).reshape(-1, 3)
        shapes.append(Shape(kind, local, dims, key, points))
        offset += 72 + vertices * 12
    return scene, Actor(address, bool(dynamic), pose, time, shapes)


def snapshot(path, emitter, age):
    active = {}
    scenes = []
    fluids = {}
    meshes = {}
    count = 0
    shot = None
    kinds = {R_SCENE, R_FLUID, R_FLUID_REL, R_EMITTER, R_ACTORS, R_ACTOR_INFO, R_TRIMESH, R_PARTICLES}
    for kind, time, payload in read_records(path, kinds):
        if shot is not None and time > shot.seconds + age:
            break
        if kind == R_SCENE:
            _, address = struct.unpack_from("<II", payload)
            if address:
                scene = Scene(address, time)
                active[address] = scene
                scenes.append(scene)
        elif kind == R_FLUID:
            address, fluid = struct.unpack_from("<II", payload)
            if address not in active:
                active[address] = Scene(address, time)
                scenes.append(active[address])
            fluids[fluid] = active[address]
        elif kind == R_FLUID_REL:
            _, fluid = struct.unpack_from("<II", payload)
            fluids.pop(fluid, None)
        elif kind == R_EMITTER:
            count += 1
            if count == emitter:
                fluid, handle = struct.unpack_from("<II", payload)
                if fluid not in fluids:
                    raise ValueError("The emitter's fluid scene is absent from the recording.")
                origin = np.frombuffer(payload, "<f4", 3, 8 + 0x24)
                shot = Shot(fluids[fluid], fluid, handle, time, origin)
        elif kind == R_TRIMESH:
            address, nv, nt, _ = struct.unpack_from("<IIII", payload)
            points = np.frombuffer(payload, "<f4", nv * 3, 16).reshape(-1, 3)
            faces = np.frombuffer(payload, "<u4", nt * 3, 16 + nv * 12).reshape(-1, 3)
            meshes[(address, nv, nt)] = (points, faces)
        elif kind == R_ACTOR_INFO:
            address, actor = parse_actor(payload, time)
            if address in active:
                active[address].actors[actor.address] = actor
        elif kind == R_ACTORS and shot is not None:
            address, moved = struct.unpack_from("<II", payload)
            if active.get(address) is shot.scene:
                for i in range(moved):
                    offset = 8 + i * 52
                    actor = shot.scene.actors.get(struct.unpack_from("<I", payload, offset)[0])
                    if actor is not None:
                        actor.pose = np.frombuffer(payload, "<f4", 12, offset + 4)
                        actor.time = time
        elif kind == R_PARTICLES and shot is not None:
            address, fluid, n, mask = struct.unpack_from("<IIII", payload)
            if address == shot.scene.address and fluid == shot.fluid and fluids.get(fluid) is shot.scene and mask & 1:
                stride = 3 + 3 * bool(mask & 2) + bool(mask & 4) + bool(mask & 8)
                shot.particles = np.frombuffer(payload, "<f4", n * stride, 16).reshape(n, stride)[:, :3]
                shot.particle_time = time
    if shot is None:
        raise ValueError(f"Recording contains {count} emitters. Requested {emitter}.")
    return shot, scenes, meshes


def shape_pose(actor, shape):
    a, b = actor.pose, shape.pose
    rotation = a[:9].reshape(3, 3)
    return rotation @ b[:9].reshape(3, 3), rotation @ b[9:] + a[9:]


def points_in_scene(actor, shape, vertices):
    rotation, position = shape_pose(actor, shape)
    return vertices @ rotation.T + position


def static_corners(scene):
    seen = set()
    for actor in scene.actors.values():
        if actor.dynamic:
            continue
        for shape in actor.shapes:
            if shape.kind not in (2, 4):
                continue
            vertices = shape.points()
            if vertices.shape != (8, 3):
                continue
            points = points_in_scene(actor, shape, vertices)
            if not np.isfinite(points).all():
                continue
            center = points.mean(axis=0)
            relative = points - center
            # The game can mirror the same box into several slots.
            keys = np.rint(relative / OFFSET_TOL).astype(int)
            sequence = np.lexsort(keys.T[::-1])
            key = tuple(np.r_[np.rint(center / OFFSET_TOL), keys[sequence].ravel()])
            if key not in seen:
                seen.add(key)
                yield center, relative, actor.address


def match_offset(mirrors, scene):
    anchors = []
    local_boxes = list(static_corners(scene))
    for anchor, (world, corners, mirror) in enumerate(mirrors):
        for local, relative, actor in local_boxes:
            if np.max(np.abs(np.ptp(corners, axis=0) - np.ptp(relative, axis=0))) > 2 * CORNER_TOL:
                continue
            distance = np.linalg.norm(corners[:, None, :] - relative[None, :, :], axis=2)
            residual = max(distance.min(axis=0).max(), distance.min(axis=1).max())
            if residual <= CORNER_TOL and len(set(distance.argmin(axis=0))) == len(relative):
                anchors.append((anchor, world - local, world, actor, mirror, residual))
    if not anchors:
        return None

    shifts = np.array([row[1] for row in anchors])
    counts = []
    winning = []
    for seed in shifts:
        votes = {}
        for i in np.flatnonzero(np.max(np.abs(shifts - seed), axis=1) <= OFFSET_TOL):
            row = anchors[i]
            if row[0] not in votes or row[5] < votes[row[0]][5]:
                votes[row[0]] = row
        counts.append(len(votes))
        if len(votes) > len(winning):
            winning = list(votes.values())
    centers = np.array([row[2] for row in winning])
    if len(winning) < 3 or np.linalg.norm(np.ptp(centers[:, :2], axis=0)) < 1:
        return None
    offset = np.median([row[1] for row in winning], axis=0)
    runner = max((count for seed, count in zip(shifts, counts)
                  if np.max(np.abs(seed - offset)) > 2 * OFFSET_TOL), default=0)
    if len(winning) <= runner:
        return None
    return offset, winning, runner


def select_level(scenes, shot, requested, manual):
    candidates = []
    mirrors = list(static_corners(shot.scene))
    for scene in scenes:
        if scene is shot.scene or scene.created > shot.seconds or (requested is not None and scene.address != requested):
            continue
        if not any(s.kind == 6 for a in scene.actors.values() if not a.dynamic for s in a.shapes):
            continue
        if manual is not None:
            candidates.append((scene, np.array(manual), [], None))
        else:
            match = match_offset(mirrors, scene)
            if match is not None:
                candidates.append((scene, *match))
    if not candidates:
        raise ValueError("No trustworthy level transform. Use a known --level-scene and --offset X Y Z.")
    return max(candidates, key=lambda item: (len(item[2]), item[0].created))


def bake_from_shim_log(path, shot, emitter):
    next_bake = None
    current = {}
    count = 0
    with path.open(encoding="utf-8", errors="replace") as log:
        for line in log:
            new_scene = re.search(r"createScene\(simType=\d+\) -> (?:0x)?([\da-fA-F]+)", line)
            if new_scene:
                current.pop(int(new_scene[1], 16), None)
            bake = re.search(r"PPU bake (\d+): NxCookFluidHardwareTriangles", line)
            if bake:
                next_bake = int(bake[1])
            association = re.search(r"PPU bake: scene (?:0x)?([\da-fA-F]+) vtable slot 77", line)
            if association and next_bake is not None:
                current[int(association[1], 16)] = next_bake
                next_bake = None
            event = re.search(r"createEmitter @ \(([^,]+),([^,]+),([^\)]+)\).*? -> (?:0x)?([\da-fA-F]+)", line)
            if not event or not int(event[4], 16):
                continue
            count += 1
            if count != emitter:
                continue
            position = np.array([float(event[i]) for i in (1, 2, 3)])
            if int(event[4], 16) != shot.emitter or np.max(np.abs(position - shot.position)) > 0.055:
                raise ValueError("The selected emitter does not match the shim log.")
            bake_number = current.get(shot.scene.address)
            if bake_number is None:
                raise ValueError("The shim log has no particle bake for this fluid scene.")
            return path.parent / f"PhysXBake-{bake_number}.bin"
    raise ValueError("The selected emitter was not found in the shim log.")


def read_bake(path, origin):
    data = path.read_bytes()
    if len(data) < 20:
        raise ValueError("Truncated bake header.")
    ppm, kernel, motion, packets, count = struct.unpack_from("<4fI", data)
    if len(data) != 20 + 36 * count:
        raise ValueError("Bake length and triangle count disagree.")
    fixed = []
    swapped = skipped = 0
    for tri in np.frombuffer(data, "<f4", count * 9, 20).reshape(-1, 3, 3):
        center = tri.mean(axis=0)
        if abs(center[2] - origin[2]) > 100:
            if np.linalg.norm([center[0] - origin[0], -center[2] - origin[1]]) <= 60:
                tri = tri[:, (0, 2, 1)] * [1, -1, 1]
            elif np.linalg.norm([center[0] - origin[0], center[2] - origin[1]]) <= 60:
                tri = tri[[0, 2, 1]][:, (0, 2, 1)]
            else:
                skipped += 1
                continue
            swapped += 1
        fixed.append(tri)
    triangles = np.array(fixed)
    if not len(triangles) or np.any(np.maximum(triangles.min(axis=(0, 1)) - origin,
                                              origin - triangles.max(axis=(0, 1))) > 15):
        raise ValueError("Bake does not cover the selected blast. Check the recording and bake pair.")
    metadata = dict(rest_ppm=ppm, kernel_radius=kernel, motion_limit=motion, packets=packets,
                    triangles=count, axes_corrected=swapped, unplaced=skipped)
    return triangles, metadata


class Obj:
    def __init__(self, stream):
        self.stream = stream
        self.index = 1

    def add(self, name, vertices, faces=None):
        if not len(vertices):
            return
        self.stream.write(f"o {name}\n")
        for x, y, z in vertices:
            self.stream.write(f"v {x:.9g} {y:.9g} {z:.9g}\n")
        if faces is None:
            for i in range(len(vertices)):
                self.stream.write(f"p {self.index + i}\n")
        else:
            for a, b, c in faces:
                self.stream.write(f"f {self.index + a} {self.index + b} {self.index + c}\n")
        self.index += len(vertices)


def bake_fingerprint(path):
    raw = path.read_bytes()
    if len(raw) < 20:
        raise ValueError(f"Truncated bake: {path.name}")
    triangles, = struct.unpack_from("<I", raw, 16)
    if not 0 < triangles < 200_000 or len(raw) != 20 + 36 * triangles:
        raise ValueError(f"Invalid bake for preload: {path.name}")
    key = 14695981039346656037
    for byte in raw[20:]:
        key = ((key ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return key, triangles


def export_level_preload(path, level, shift, meshes, bakes):
    parts = []
    for actor in level.actors.values():
        if actor.dynamic:
            continue
        for shape in actor.shapes:
            if shape.kind == 6:
                if shape.mesh not in meshes:
                    raise ValueError("Cannot preload a level scene with missing triangle meshes.")
                vertices, faces = meshes[shape.mesh]
            elif shape.kind == 2:
                vertices, faces = shape.points(), BOX_FACES
            else:
                continue
            parts.append((points_in_scene(actor, shape, vertices) + shift)[faces])
    if not parts:
        raise ValueError("The level scene has no static triangle meshes.")
    vertices = np.asarray(np.concatenate(parts), dtype="<f4")
    keys = list(dict.fromkeys(bake_fingerprint(bake) for bake in bakes))
    if len(keys) > 16:
        raise ValueError("A preload can cover up to 16 distinct bakes.")
    primary, *extra = keys
    with path.open("wb") as stream:
        magic = b"PXL2" if extra else b"PXL1"
        stream.write(struct.pack("<4sIQII", magic, len(vertices), *primary, len(extra)))
        stream.write(vertices.tobytes())
        for key, triangle_count in extra:
            stream.write(struct.pack("<QII", key, triangle_count, 0))


def export_obj(path, level, shift, meshes, triangles, shot):
    written = missing = 0
    with path.open("w", encoding="ascii", newline="\n") as stream:
        stream.write("# GRAW collision snapshot in world metres, Z up\n")
        obj = Obj(stream)
        for actor in level.actors.values():
            if actor.dynamic:
                continue
            for i, shape in enumerate(actor.shapes):
                if shape.kind != 6:
                    continue
                if shape.mesh not in meshes:
                    missing += 1
                    continue
                points, faces = meshes[shape.mesh]
                obj.add(f"level_{actor.address:08x}_{i}", points_in_scene(actor, shape, points) + shift, faces)
                written += 1
        points = triangles.reshape(-1, 3)
        obj.add("ppu_bake", points, np.arange(len(points)).reshape(-1, 3))
        for actor in shot.scene.actors.values():
            for i, shape in enumerate(actor.shapes):
                if shape.kind in (2, 4):
                    prefix = "box" if shape.kind == 2 else "convex_points"
                    faces = BOX_FACES if shape.kind == 2 else None
                    obj.add(f"mirror_{prefix}_{actor.address:08x}_{i}", points_in_scene(actor, shape, shape.points()), faces)
        obj.add("emitter", shot.position.reshape(1, 3))
        if shot.particles is not None:
            obj.add("fleck_points", shot.particles)
    return written, missing


def mirror_data(scene):
    actors = []
    for actor in scene.actors.values():
        shapes = []
        for shape in actor.shapes:
            rotation, position = shape_pose(actor, shape)
            data = dict(kind=KINDS.get(shape.kind, "unknown"), position=position.tolist(), rotation=rotation.tolist())
            if shape.kind == 2:
                data["half_extents"] = shape.dimensions
            if shape.kind in (1, 3):
                data["radius"] = shape.dimensions[0]
            if shape.kind == 3:
                data["cylinder_height"] = shape.dimensions[1]
            if shape.kind == 4:
                data["world_hull_vertices"] = points_in_scene(actor, shape, shape.vertices).tolist()
            if shape.kind == 6:
                data["mesh_key"] = shape.mesh
            shapes.append(data)
        actors.append(dict(actor=f"{actor.address:08x}", dynamic=actor.dynamic,
                           sample_seconds=actor.time, shapes=shapes))
    return actors


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recording", type=Path)
    parser.add_argument("--emitter", type=int, default=1, help="one-based emitter number")
    parser.add_argument("--bake", type=Path, help="raw PhysXBake-N.bin for this shot")
    parser.add_argument("--shim-log", type=Path, help="select or check the bake using the same session's PhysXShim.log")
    parser.add_argument("--age", type=float, default=0.12, help="snapshot time after the emitter, in seconds")
    parser.add_argument("--level-scene", type=lambda s: int(s, 16), help="level scene address in hexadecimal")
    parser.add_argument("--offset", type=float, nargs=3, metavar=("X", "Y", "Z"),
                        help="known level-to-world translation with --level-scene")
    parser.add_argument("--out", type=Path, required=True, help="new output directory")
    parser.add_argument("--preload", action="store_true", help="export verified static collision for the game shim")
    parser.add_argument("--also-bake", type=Path, action="append", default=[],
                        help="another bake recorded in this level, for --preload (repeatable)")
    args = parser.parse_args()
    if args.also_bake and not args.preload:
        parser.error("--also-bake requires --preload.")
    if args.bake is None and args.shim_log is None:
        parser.error("Supply --shim-log or --bake.")
    if args.emitter < 1 or not np.isfinite(args.age) or args.age < 0:
        parser.error("--emitter must be positive and --age must be finite and nonnegative")
    if args.offset is not None and (args.level_scene is None or not np.isfinite(args.offset).all()):
        parser.error("--offset requires --level-scene and three finite coordinates")
    if args.out.exists():
        parser.error(f"Output already exists: {args.out}")

    try:
        shot, scenes, meshes = snapshot(args.recording, args.emitter, args.age)
        bake = args.bake
        if args.shim_log is not None:
            expected = bake_from_shim_log(args.shim_log, shot, args.emitter)
            if bake is not None and bake.name.casefold() != expected.name.casefold():
                raise ValueError(f"The emitter uses {expected.name}, not {bake.name}.")
            if bake is None:
                bake = expected
        triangles, bake_info = read_bake(bake, shot.position)
        level, shift, anchors, runner = select_level(scenes, shot, args.level_scene, args.offset)
        if args.preload and not anchors:
            raise ValueError("Preloading requires an alignment from independently matching box corners.")
        mirrors = mirror_data(shot.scene)
        args.out.mkdir(parents=True)
        if args.preload:
            for other in args.also_bake:
                read_bake(other, shot.position)
            export_level_preload(args.out / "PhysXLevelCollision.bin", level, shift, meshes, [bake, *args.also_bake])
        written, missed = export_obj(args.out / "collision.obj", level, shift, meshes, triangles, shot)
        shutil.copyfile(bake, args.out / "bake-source.bin")
        write_json(args.out / "mirrors.json", mirrors)
        write_json(args.out / "capture.json", {
            "recording": args.recording.name, "raw_bake": bake.name, "bake": bake_info,
            "bake_assignment": "matched against shim log" if args.shim_log else "manual bake selection",
            "coordinates": "world metres, Z up", "emitter": args.emitter,
            "emitter_seconds": shot.seconds, "emitter_position": shot.position.tolist(),
            "requested_age_seconds": args.age, "particle_sample_seconds": shot.particle_time,
            "particles": len(shot.particles) if shot.particles is not None else 0,
            "fluid_scene": f"{shot.scene.address:08x}", "level_scene": f"{level.address:08x}",
            "level_scene_created_seconds": level.created, "level_mesh_shapes": written,
            "level_meshes_unavailable_in_recording": missed, "level_to_world": shift.tolist(),
            "alignment": "box corner matches" if anchors else "user-provided offset",
            "runner_up_anchor_count": runner,
            "anchors": [{"level_actor": f"{a[3]:08x}", "mirrored_actor": f"{a[4]:08x}",
                         "world_center": a[2].tolist(), "offset": a[1].tolist(),
                         "max_corner_error_m": float(a[5])} for a in anchors],
            "notes": [
                "OBJ shows convex hull vertices as points. mirrors.json stores exact shape parameters.",
                "Dynamic poses use the last recorded update. The recorder does not mark individual actor deletion.",
                "Flecks are sampled from the entire fluid, which can contain emissions from more than one blast.",
            ],
        })
    except (OSError, ValueError, struct.error) as error:
        parser.exit(1, f"{error}\n")
    print(f"Exported {len(triangles)} bake triangles, {written} level mesh shapes and {len(mirrors)} mirrored actors.")
    print(f"Level-to-world offset {shift.tolist()} from {len(anchors)} shape matches. Output: {args.out}")


if __name__ == "__main__":
    main()
