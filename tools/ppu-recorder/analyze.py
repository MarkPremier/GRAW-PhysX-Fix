#!/usr/bin/env python3
"""Reads a PhysXRecord-*.bin made by the GRAW PhysX recorder and prints what the
debris did: the settings the game asked for, and for every debris fluid a timeline
of how far the particles spread, how high they were, how fast they moved and how
many were at rest or sliding. Run it on a recording from a real AGEIA card and on
one from the fix, then compare.

    python analyze.py PhysXRecord-....bin [--csv OUTDIR] [--step 0.25] [--until 7]

--csv writes every recorded particle (fluid, time, x y z, vx vy vz, life, density)
and every moving chunk to CSV files for plotting. Units: the fluid's own frame,
metres, Z up (GRAW scales its centimetres by 0.01 for PhysX).
"""
import math
import os
import struct
import sys

R_SDK, R_SCENE, R_SIMULATE, R_FLUID, R_FLUID_REL, R_EMITTER, R_EMITTER_REL, R_WRITEDATA, \
    R_PARTICLES, R_ACTORS, R_ACTOR_INFO, R_FETCH, R_NOTE, R_TRIMESH = range(1, 15)
KINDS = {0: "unknown", 1: "sphere", 2: "box", 3: "capsule", 4: "convex", 5: "plane", 6: "triangle mesh"}


def read_records(path, record_types=None):
    header = struct.Struct("<HHId")
    with open(path, "rb") as f:
        file_header = f.read(32)
        if len(file_header) != 32 or file_header[:8] != b"GRAWREC1":
            sys.exit(f"not a GRAW PhysX recording: {path}")
        end = os.fstat(f.fileno()).st_size
        while f.tell() + header.size <= end:
            record = f.read(header.size)
            if len(record) != header.size:
                break
            typ, _, size, t = header.unpack(record)
            if size > end - f.tell():
                break  # A recording may end partway through a record.
            if record_types is not None and typ not in record_types:
                f.seek(size, os.SEEK_CUR)
                continue
            payload = f.read(size)
            if len(payload) != size:
                break
            yield typ, t, payload


def pct(vals, p):
    if not vals:
        return float("nan")
    s = sorted(vals)
    k = (len(s) - 1) * p / 100.0
    i = int(k)
    return s[i] if i + 1 >= len(s) else s[i] + (s[i + 1] - s[i]) * (k - i)


def floats_dump(raw, known):
    out = []
    for o in range(0, len(raw) - 3, 4):
        u, = struct.unpack_from("<I", raw, o)
        fv, = struct.unpack_from("<f", raw, o)
        if u == 0:
            continue
        name = known.get(o, "")
        if 1e-6 < abs(fv) < 1e7:
            out.append("  +0x%02X = %-12g %s" % (o, fv, name))
        else:
            out.append("  +0x%02X = 0x%08X %s" % (o, u, name))
    return "\n".join(out)


FLUID_KNOWN = {0x74: "externalAcceleration.x", 0x78: "externalAcceleration.y", 0x7C: "externalAcceleration.z",
               0xA4: "maxParticles (u32)", 0xA8: "numParticlesPtr", 0xAC: "bufferPos", 0xC0: "posStride"}
EMIT_KNOWN = {0x24: "pos.x", 0x28: "pos.y", 0x2C: "pos.z", 0x38: "maxParticles (u32)",
              0x54: "randomAngle", 0x58: "velocity", 0x5C: "rate", 0x60: "particleLifetime"}


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    path = args[0]
    csv_dir = args[args.index("--csv") + 1] if "--csv" in args else None
    step = float(args[args.index("--step") + 1]) if "--step" in args else 0.25
    until = float(args[args.index("--until") + 1]) if "--until" in args else 7.0

    fluids = {}       # fluid ptr -> dict (desc, emitters, frames); a ptr can be reused: keyed per life
    live = {}         # fluid ptr -> current key
    scenes = {}
    actor_info = []
    trimeshes = []    # recorder v2: (t, mesh, nVerts, nTris, min, max)
    actor_frames = 0
    moving = {}       # scene -> list of (t, n)
    notes = []
    sim_dt = []
    csv_p = csv_a = None
    if csv_dir:
        os.makedirs(csv_dir, exist_ok=True)
        csv_p = open(os.path.join(csv_dir, "particles.csv"), "w")
        csv_p.write("fluid,t,i,x,y,z,vx,vy,vz,life,density\n")
        csv_a = open(os.path.join(csv_dir, "chunks.csv"), "w")
        csv_a.write("scene,t,actor,x,y,z\n")

    for typ, t, p in read_records(path):
        if typ == R_NOTE:
            base, known = struct.unpack_from("<II", p, 0)
            notes.append("PhysXCore %s at %08X (%s)" % (p[8:].decode("latin1"), base,
                         "known 2.3.3 build" if known else "unknown build"))
        elif typ == R_SDK:
            sdk, ver, mb, rva = struct.unpack_from("<IIII", p, 0)
            notes.append("SDK %08X version 0x%08X (vtable at module %08X + 0x%X)" % (sdk, ver, mb, rva))
        elif typ == R_SCENE:
            sdk, sc = struct.unpack_from("<II", p, 0)
            d = p[8:]
            g = struct.unpack_from("<3f", d, 0)
            simtype, = struct.unpack_from("<I", d, 0x30)
            scenes[sc] = {"t": t, "simType": simtype, "gravity": g}
        elif typ == R_SIMULATE:
            sc, dt = struct.unpack_from("<If", p, 0)
            sim_dt.append(dt)
        elif typ == R_FLUID:
            sc, fl = struct.unpack_from("<II", p, 0)
            key = (fl, t)
            live[fl] = key
            fluids[key] = {"scene": sc, "t": t, "desc": p[8:], "emitters": [], "frames": [], "released": None}
        elif typ == R_FLUID_REL:
            sc, fl = struct.unpack_from("<II", p, 0)
            if fl in live:
                fluids[live[fl]]["released"] = t
                del live[fl]
        elif typ == R_EMITTER:
            fl, em = struct.unpack_from("<II", p, 0)
            d = p[8:]
            rot = struct.unpack_from("<9f", d, 0)
            pos = struct.unpack_from("<3f", d, 0x24)
            e = {"t": t, "pos": pos, "axis": (rot[2], rot[5], rot[8]),
                 "max": struct.unpack_from("<I", d, 0x38)[0],
                 "angle": struct.unpack_from("<f", d, 0x54)[0], "vel": struct.unpack_from("<f", d, 0x58)[0],
                 "rate": struct.unpack_from("<f", d, 0x5C)[0], "life": struct.unpack_from("<f", d, 0x60)[0],
                 "raw": d}
            if fl in live:
                fluids[live[fl]]["emitters"].append(e)
        elif typ == R_PARTICLES:
            sc, fl, n, mask = struct.unpack_from("<IIII", p, 0)
            if fl not in live:
                continue
            f = fluids[live[fl]]
            sizes = [(1, 12), (2, 12), (4, 4), (8, 4)]
            rec = sum(s for b, s in sizes if mask & b)
            parts = []
            o = 16
            for i in range(n):
                q = {}
                for b, s in sizes:
                    if mask & b:
                        if s == 12:
                            q[b] = struct.unpack_from("<3f", p, o)
                        else:
                            q[b] = struct.unpack_from("<f", p, o)[0]
                        o += s
                parts.append((q.get(1), q.get(2), q.get(4), q.get(8)))
            f["frames"].append((t, parts))
            if csv_p:
                for i, (ps, vs, lf, dn) in enumerate(parts):
                    ps = ps or (0, 0, 0)
                    vs = vs or (0, 0, 0)
                    csv_p.write("%08X,%.4f,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%s,%s\n" % (
                        fl, t, i, ps[0], ps[1], ps[2], vs[0], vs[1], vs[2],
                        "" if lf is None else "%.4f" % lf, "" if dn is None else "%.4f" % dn))
        elif typ == R_ACTORS:
            sc, cnt = struct.unpack_from("<II", p, 0)
            actor_frames += 1
            moving.setdefault(sc, []).append((t, cnt))
            if csv_a:
                for i in range(cnt):
                    a = struct.unpack_from("<I", p, 8 + i * 52)[0]
                    x, y, z = struct.unpack_from("<3f", p, 8 + i * 52 + 4 + 36)
                    csv_a.write("%08X,%.4f,%08X,%.4f,%.4f,%.4f\n" % (sc, t, a, x, y, z))
        elif typ == R_ACTOR_INFO:
            sc, a, dyn = struct.unpack_from("<III", p, 0)
            m = struct.unpack_from("<12f", p, 12)
            ns, = struct.unpack_from("<I", p, 60)
            o = 64
            shapes = []
            for i in range(ns):
                rva, kind = struct.unpack_from("<II", p, o)
                d = struct.unpack_from("<3f", p, o + 56)
                nv, = struct.unpack_from("<I", p, o + 68)
                shapes.append((rva, kind, d, nv))
                o += 72 + nv * 12
            actor_info.append((t, sc, a, dyn, m[9:12], shapes))
        elif typ == R_TRIMESH:                  # recorder v2: a triangle mesh's vertices and triangles
            mp, nv, nt, tf = struct.unpack_from("<IIII", p, 0)
            vs = struct.unpack_from("<%df" % (nv * 3), p, 16)
            xs, ys, zs = vs[0::3], vs[1::3], vs[2::3]
            trimeshes.append((t, mp, nv, nt, (min(xs), min(ys), min(zs)) if nv else (0, 0, 0),
                              (max(xs), max(ys), max(zs)) if nv else (0, 0, 0)))

    if csv_p:
        csv_p.close()
        csv_a.close()

    print("== recording:", os.path.basename(path))
    for n in notes:
        print(" ", n)
    if sim_dt:
        print("  simulate steps: %d, dt median %.4f s" % (len(sim_dt), pct(sim_dt, 50)))
    print("  scenes created: %d (simType: %s)" % (len(scenes), ", ".join(sorted(
        set(str(s["simType"]) for s in scenes.values())))))

    # level geometry and chunks the game put into PhysX
    if actor_info:
        st = [x for x in actor_info if not x[3]]
        dy = [x for x in actor_info if x[3]]
        def kinds(lst):
            c = {}
            for x in lst:
                for rva, kind, d, nv in x[5]:
                    k = KINDS.get(kind, "?") if kind else "vtable+0x%X" % rva
                    c[k] = c.get(k, 0) + 1
            return ", ".join("%d %s" % (v, k) for k, v in sorted(c.items(), key=lambda kv: -kv[1]))
        print("\n== actors seen while debris was live: %d static (%s), %d dynamic (%s); %d moving-actor frames" % (
            len(st), kinds(st) or "-", len(dy), kinds(dy) or "-", actor_frames))
        for sc, lst in moving.items():
            print("  scene %08X: up to %d actors moving in one frame" % (sc, max(n for _, n in lst)))
    if trimeshes:
        print("\n== triangle meshes recorded: %d (%d triangles in all)" % (len(trimeshes), sum(x[3] for x in trimeshes)))
        for t, mp, nv, nt, lo, hi in trimeshes[:40]:
            print("  %8.2f s  mesh %08X  %6d verts %6d tris  local box (%.1f %.1f %.1f)-(%.1f %.1f %.1f)" % (t, mp, nv, nt, *lo, *hi))
        if len(trimeshes) > 40:
            print("  ...")

    for key, f in sorted(fluids.items(), key=lambda kv: kv[1]["t"]):
        fl = key[0]
        print("\n== fluid %08X created at %.2f s in scene %08X%s" % (
            fl, f["t"], f["scene"], "" if f["released"] is None else ", released after %.2f s" % (f["released"] - f["t"])))
        print(" fluid description the game passed (non-zero fields):")
        print(floats_dump(f["desc"], FLUID_KNOWN))
        if not f["emitters"]:
            print("  no emitters")
            continue
        for i, e in enumerate(f["emitters"]):
            print("  emitter %d at +%.2f s: pos (%.2f, %.2f, %.2f) axis (%.2f, %.2f, %.2f) velocity %.2f rate %.0f/s "
                  "max %d randomAngle %.3f life %.2f" % (
                      i, e["t"] - f["t"], *e["pos"], *e["axis"], e["vel"], e["rate"], e["max"], e["angle"], e["life"]))
        if "--raw" in args:
            print(floats_dump(f["emitters"][0]["raw"], EMIT_KNOWN))
        # timeline from the first emitter, around its position
        e0 = f["emitters"][0]
        ox, oy, oz = e0["pos"]
        t0 = e0["t"]
        frames = [(t - t0, parts) for t, parts in f["frames"] if t >= t0]
        if not frames:
            print("  no particle frames")
            continue
        late = [p[0][2] for t, parts in frames if t > 2.0 for p in parts if p[0]]
        ground = pct(late, 5) if late else oz
        print("  timeline from emitter 0 (r = horizontal distance from it, h = height above it, "
              "ground ~ %.2f m = h %.2f; rest = slower than 0.1 m/s; slide = within 0.15 m of the ground and moving):" % (
                  ground, ground - oz))
        print("    t(s)     n   r50   r90  rmax |   h10   h50   h90 | v50   v90 | rest slide  air | life min-max")
        b = 0.0
        while b <= until:
            sel = [parts for t, parts in frames if b <= t < b + step]
            if sel:
                parts = sel[len(sel) // 2]                 # the middle frame of the bucket
                ps = [q for q in parts if q[0]]
                r = [math.hypot(q[0][0] - ox, q[0][1] - oy) for q in ps]
                h = [q[0][2] - oz for q in ps]
                v = [math.sqrt(sum(c * c for c in q[1])) for q in ps if q[1]]
                lf = [q[2] for q in ps if q[2] is not None]
                n = len(ps)
                rest = slide = air = 0
                for q in ps:
                    sp = math.sqrt(sum(c * c for c in q[1])) if q[1] else 0.0
                    on = q[0][2] - ground < 0.15
                    if sp < 0.1:
                        rest += 1
                    elif on:
                        slide += 1
                    else:
                        air += 1
                pc = lambda k: (100.0 * k / n) if n else 0.0
                print("   %5.2f %5d %5.2f %5.2f %5.2f | %5.2f %5.2f %5.2f | %5.2f %5.2f | %3.0f%%  %3.0f%% %3.0f%% | %s" % (
                    b, n, pct(r, 50), pct(r, 90), max(r) if r else float("nan"), pct(h, 10), pct(h, 50), pct(h, 90),
                    pct(v, 50), pct(v, 90), pc(rest), pc(slide), pc(air),
                    "%.2f-%.2f" % (min(lf), max(lf)) if lf else "-"))
            b += step


if __name__ == "__main__":
    main()
