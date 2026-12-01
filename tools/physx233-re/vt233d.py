import os
import sys
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.py')).read().split("if __name__ == '__main__':")[0])
def show(label, vt, slot, maxi=14):
    fn = u32(vt + 4 * slot) - base
    out = []
    for i in md.disasm(bytes(img[fn:fn + 0x80]), base + fn):
        out.append(f"{i.mnemonic} {i.op_str}")
        if i.mnemonic in ('ret', 'int3') or len(out) >= maxi: break
        if i.mnemonic == 'jmp' and len(out) == 1:
            out.append('->')
            tgt = int(i.op_str, 16) - base
            for j in md.disasm(bytes(img[tgt:tgt + 0x60]), base + tgt):
                out.append(f"{j.mnemonic} {j.op_str}")
                if j.mnemonic in ('ret', 'int3') or len(out) >= maxi: break
            break
    print(f"{label:28} [{slot:2}] 0x{fn:06X}: " + " ; ".join(out))
A, S = 0x1277D0, 0x12B190
for k in (9, 19, 20, 22, 26, 74, 75, 76, 77): show('actor', A, k)
for k in (27, 28): show('scene', S, k)
for name, vt, rng in (('plane 0x126E68', 0x126E68, range(23, 37)), ('sphere 0x126F08', 0x126F08, range(33, 38)),
                      ('box 0x126FB0', 0x126FB0, range(33, 38)), ('capsule 0x127058', 0x127058, range(33, 41)),
                      ('convex 0x127108', 0x127108, range(33, 37))):
    for k in rng: show(name, vt, k, 10)
for k in (3, 6, 10, 23): show('shape(box) base', 0x126FB0, k)
