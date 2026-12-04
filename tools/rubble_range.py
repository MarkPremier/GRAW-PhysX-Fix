"""Change how far away GRAW shows the rubble brushes (bricks, half bricks, pipes, stones,
concrete bits) lying around the levels: the `physx_$name` and `b_debris_$name` unit macros in
data/units (both bundles) take their spawn distances from data/units/mass.xml by xpointer:

    mass_object_brush_small   spawn in 17 m, out 18 m (the game's own; pops in close)
    mass_object_brush_large   spawn in 49 m, out 50 m (pool, like cacti)

Grass, flyers and litter keep mass_object_brush_small. The edit is in place and the same
length (small <-> large), so the bundles' offsets do not change. The game must be closed.

usage: python rubble_range.py [large|small|status] [GRAW folder]
       python rubble_range.py clutter IN OUT [GRAW folder]
           sets mass_object_brush_small itself (grass, litter, flyers and every other unit that
           uses it) to spawn in at IN cm and out at OUT cm; 4 digits each (1000-9999), so the
           edit stays the same length. The game's own: clutter 1700 1800.
       python rubble_range.py baked IN OUT      <- the one that counts
           the game compiled data/units with the includes already resolved, so each compiled
           units file holds its own spawn strings; this rewrites the brush_small ones (1700 and
           1800 as shipped) in all of them and logs each offset to rubble_range_baked.json.
       python rubble_range.py baked restore     puts the logged strings back.
"""
import mmap
import struct
import os
import re
import sys

PAT = rb"xpointer\(/mass/mass_object_brush_(small|large)/\*\)"
KEYS = (b"physx_$name", b"b_debris_$name")


def sites(m):
    for x in re.finditer(PAT, m):
        before = m[x.start() - 300:x.start()]
        k = next((k for k in KEYS if k in before), None)
        if k:
            yield x.start(1), x.group(1), k


GAME = r"C:\Program Files (x86)\Ubisoft\Ghost Recon Advanced Warfighter"
# plain and compiled copies of data/units/mass.xml
CLUTTER = (rb'(<mass_object_brush_small>\s*<mass>\s*<spawn in=")(\d{4})(" out=")(\d{4})(")',
           rb"(mass_object_brush_small\x00)(\d{4})(\x00)(\d{4})(\x00pool\x00)")


def clutter(vin, vout, game):
    if not (len(vin) == 4 and len(vout) == 4 and vin.isdigit() and vout.isdigit() and int(vin) < int(vout)):
        sys.exit("IN and OUT: 4 digits each (cm), IN < OUT")
    n = 0
    for name in ("patch.bundle", "quick.bundle"):
        with open(os.path.join(game, "Bundles", name), "r+b") as f:
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_WRITE)
            for pat in CLUTTER:
                for x in list(re.finditer(pat, m)):
                    print("%s 0x%x mass_object_brush_small in %s out %s -> in %s out %s" % (
                        name, x.start(), x.group(2).decode(), x.group(4).decode(), vin, vout))
                    m[x.start(2):x.start(2) + 4] = vin.encode()
                    m[x.start(4):x.start(4) + 4] = vout.encode()
                    n += 1
            m.flush()
            m.close()
    print("%d copies of mass_object_brush_small" % n)


LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "rubble_range_baked.json")


def compiled_units(m):
    """Compiled XML blocks ('XML', version, string count, strings) whose strings include spawn."""
    for x in re.finditer(rb"XML[\x00-\x03]", m):
        h = x.start()
        if h + 8 > len(m):
            continue
        n = struct.unpack_from("<I", m, h + 4)[0]
        if not 2 <= n < 5000:
            continue
        o, ents = h + 8, []
        for _ in range(n):
            e = m.find(b"\0", o, o + 4096)
            if e < 0:
                break
            ents.append((o, m[o:e]))
            o = e + 1
        else:
            if any(s == b"spawn" for _, s in ents) and any(s == b"pool" for _, s in ents):
                yield h, ents


def baked(vin, vout, game):
    """The game resolved the xi:includes when it compiled data/units: each compiled units file
    holds its own 'spawn in/out' strings. Rewrite the brush_small ones (1700/1800 as shipped)."""
    import json
    done = json.load(open(LOG)) if os.path.exists(LOG) else []
    if vin == "restore":
        for name, off, old, new in reversed(done):
            with open(os.path.join(game, "Bundles", name), "r+b") as f:
                f.seek(off); cur = f.read(len(new))
                if cur != new.encode():
                    sys.exit("%s 0x%x holds %r, not %r -- stopped" % (name, off, cur, new))
                f.seek(off); f.write(old.encode())
                print("%s 0x%x %s -> %s" % (name, off, new, old))
        os.remove(LOG)
        return
    if done:
        sys.exit("already changed (see %s); run 'baked restore' first" % LOG)
    if not (len(vin) == 4 and len(vout) == 4 and vin.isdigit() and vout.isdigit() and int(vin) < int(vout)):
        sys.exit("IN and OUT: 4 digits each (cm), IN < OUT")
    for name in ("patch.bundle", "quick.bundle"):
        with open(os.path.join(game, "Bundles", name), "r+b") as f:
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_WRITE)
            for h, ents in list(compiled_units(m)):
                for off, s in ents:
                    new = {b"1700": vin, b"1800": vout}.get(s)
                    if new:
                        m[off:off + 4] = new.encode()
                        done.append((name, off, s.decode(), new))
                        print("%s units file 0x%x: string at 0x%x %s -> %s" % (name, h, off, s.decode(), new))
            m.flush()
            m.close()
    json.dump(done, open(LOG, "w"), indent=1)
    print("%d strings changed; log %s" % (len(done), LOG))


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "baked":
        return baked(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "", GAME)
    if len(sys.argv) > 3 and sys.argv[1] == "clutter":
        return clutter(sys.argv[2], sys.argv[3], sys.argv[4] if len(sys.argv) > 4 else GAME)
    want = sys.argv[1] if len(sys.argv) > 1 else "status"
    game = sys.argv[2] if len(sys.argv) > 2 else GAME
    if want not in ("large", "small", "status"):
        sys.exit(__doc__)
    total = 0
    for name in ("patch.bundle", "quick.bundle"):
        p = os.path.join(game, "Bundles", name)
        with open(p, "r+b" if want != "status" else "rb") as f:
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_WRITE if want != "status" else mmap.ACCESS_READ)
            for off, cur, k in list(sites(m)):
                total += 1
                print("%s 0x%x %-16s %s%s" % (name, off, k.decode(), cur.decode(),
                                              "" if want == "status" or cur.decode() == want else " -> " + want))
                if want != "status" and cur.decode() != want:
                    m[off:off + 5] = want.encode()
            m.flush()
            m.close()
    print("%d rubble include sites" % total)


if __name__ == "__main__":
    main()
