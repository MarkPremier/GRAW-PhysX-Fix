#!/usr/bin/env python3
"""Top-down pictures of where the debris is, from a PhysXRecord-*.bin.

    python topdown.py PhysXRecord-....bin OUTDIR [--times 0.5,1,2,3,4] [--radius 15] [--ppm 20]

For every debris fluid's first emitter, writes OUTDIR/fluidN_tX.bmp: a square of
2*radius metres centred on the blast (north up), one dot per particle coloured by
its height above the blast's ground (blue = lowest, green, yellow, red = 0.5 m+ up;
grey grid every metre, white cross = blast). Standard library only (BMP output).
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze  # noqa: E402


def write_bmp(path, w, h, px):
    row = (w * 3 + 3) & ~3
    with open(path, "wb") as f:
        f.write(b"BM" + struct.pack("<IHHI", 54 + row * h, 0, 0, 54))
        f.write(struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, row * h, 2835, 2835, 0, 0))
        pad = b"\0" * (row - w * 3)
        for y in range(h - 1, -1, -1):
            f.write(bytes(px[y * w * 3:(y + 1) * w * 3]) + pad)


def colour(dz):
    t = max(0.0, min(1.0, dz / 0.5))
    if t < 0.33:
        k = t / 0.33
        return (0, int(255 * k), int(255 * (1 - k)))          # blue -> green
    if t < 0.66:
        k = (t - 0.33) / 0.33
        return (int(255 * k), 255, 0)                          # green -> yellow
    k = (t - 0.66) / 0.34
    return (255, int(255 * (1 - k)), 0)                       # yellow -> red


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        sys.exit(__doc__)
    path, out = a[0], a[1]
    times = [float(x) for x in (a[a.index("--times") + 1] if "--times" in a else "0.5,1,2,3,4").split(",")]
    R = float(a[a.index("--radius") + 1]) if "--radius" in a else 15.0
    ppm = float(a[a.index("--ppm") + 1]) if "--ppm" in a else 20.0
    os.makedirs(out, exist_ok=True)
    live, fluids, order = {}, {}, []
    for typ, t, p in analyze.read_records(path):
        if typ == analyze.R_FLUID:
            sc, fl = struct.unpack_from("<II", p, 0)
            live[fl] = (fl, t)
            fluids[live[fl]] = {"em": None, "frames": []}
            order.append(live[fl])
        elif typ == analyze.R_FLUID_REL:
            sc, fl = struct.unpack_from("<II", p, 0)
            live.pop(fl, None)
        elif typ == analyze.R_EMITTER:
            fl, em = struct.unpack_from("<II", p, 0)
            if fl in live and fluids[live[fl]]["em"] is None:
                fluids[live[fl]]["em"] = (t, struct.unpack_from("<3f", p, 8 + 0x24))
        elif typ == analyze.R_PARTICLES:
            sc, fl, n, mask = struct.unpack_from("<IIII", p, 0)
            if fl not in live or fluids[live[fl]]["em"] is None:
                continue
            t0 = fluids[live[fl]]["em"][0]
            if not any(abs((t - t0) - x) < 0.02 for x in times):
                continue
            rec = sum(s for b, s in ((1, 12), (2, 12), (4, 4), (8, 4)) if mask & b)
            pts = [struct.unpack_from("<3f", p, 16 + i * rec) for i in range(n)] if mask & 1 else []
            fluids[live[fl]]["frames"].append((t - t0, pts))
    W = int(2 * R * ppm)
    for k, key in enumerate(order):
        f = fluids[key]
        if f["em"] is None:
            continue
        ox, oy, oz = f["em"][1]
        done = set()
        for t, pts in f["frames"]:
            x = min(times, key=lambda v: abs(v - t))
            if x in done or not pts:
                continue
            done.add(x)
            ground = sorted(q[2] for q in pts)[len(pts) // 20]
            px = bytearray([24] * (W * W * 3))
            for m in range(int(-R), int(R) + 1):        # 1 m grid
                g = int((m + R) * ppm)
                if 0 <= g < W:
                    for i in range(W):
                        for (xx, yy) in ((g, i), (i, g)):
                            o = (yy * W + xx) * 3
                            px[o:o + 3] = b"\x40\x40\x40"
            for q in pts:
                xx = int((q[0] - ox + R) * ppm)
                yy = int((R - (q[1] - oy)) * ppm)
                if 0 <= xx < W and 0 <= yy < W:
                    r, g, b = colour(q[2] - ground)
                    o = (yy * W + xx) * 3
                    px[o:o + 3] = bytes((b, g, r))
            c = int(R * ppm)
            for d in range(-6, 7):
                for (xx, yy) in ((c + d, c), (c, c + d)):
                    o = (yy * W + xx) * 3
                    px[o:o + 3] = b"\xff\xff\xff"
            name = os.path.join(out, "fluid%d_t%.1f.bmp" % (k, x))
            write_bmp(name, W, W, px)
            print(name, len(pts), "particles, ground %.2f" % ground)


if __name__ == "__main__":
    main()
