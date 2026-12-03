import os
import sys
# v69: internal triangle mesh 0x125950: getCount(+0x24) getFormat(+0x28) getBase(+0x2C) getStride(+0x30) in full.
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233d.py')).read().split("A, S = 0x1277D0")[0])
for s in (9, 10, 11, 12):
    fn = u32(0x125950 + 4 * s) - base
    print('--- slot', s)
    n = 0
    for i in md.disasm(bytes(img[fn:fn + 0x80]), base + fn):
        print('%08X  %s %s' % (i.address, i.mnemonic, i.op_str)); n += 1
        if i.mnemonic == 'int3' or n > 30: break
