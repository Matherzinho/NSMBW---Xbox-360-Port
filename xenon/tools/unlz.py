#!/usr/bin/env python3
"""unlz.py <files/rels> <out> <name>...: the disc's <name>.rel.LZ (Nintendo's LZ77, types 0x10 and 0x11) as <name>.rel."""
import os, sys
def unlz(d):
    kind, size, p = d[0], int.from_bytes(d[1:4], 'little'), 4
    if size == 0: size, p = int.from_bytes(d[4:8], 'little'), 8
    assert kind in (0x10, 0x11), 'not LZ77'
    o = bytearray()
    while len(o) < size:
        flags = d[p]; p += 1
        for bit in range(7, -1, -1):
            if len(o) >= size: break
            if not flags >> bit & 1: o.append(d[p]); p += 1; continue
            a = d[p]
            if kind == 0x10: n, disp, p = (a >> 4) + 3, ((a & 15) << 8 | d[p + 1]) + 1, p + 2
            elif a >> 4 == 0: n, disp, p = ((a & 15) << 4 | d[p + 1] >> 4) + 17, ((d[p + 1] & 15) << 8 | d[p + 2]) + 1, p + 3
            elif a >> 4 == 1: n, disp, p = ((a & 15) << 12 | d[p + 1] << 4 | d[p + 2] >> 4) + 273, ((d[p + 2] & 15) << 8 | d[p + 3]) + 1, p + 4
            else: n, disp, p = (a >> 4) + 1, ((a & 15) << 8 | d[p + 1]) + 1, p + 2
            for _ in range(n): o.append(o[-disp])
    return bytes(o[:size])
src, out, names = sys.argv[1], sys.argv[2], sys.argv[3:]
have = {f.lower(): f for f in os.listdir(src)}
for n in names:
    f = have.get(n.lower() + '.rel.lz')
    if f: data = unlz(open(os.path.join(src, f), 'rb').read())
    else: data = open(os.path.join(src, have[n.lower() + '.rel']), 'rb').read()
    open(os.path.join(out, n + '.rel'), 'wb').write(data)
