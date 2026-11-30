"""fixle.py FILE.386: make an Open Watcom LE VxD loadable by the Windows 3.1 VMM loader:
data pages on a 512-byte boundary, preload page count, objects preloaded, entry
exported/shared, MZ size fields covering the file."""
import struct, sys
p = sys.argv[1]
d = bytearray(open(p, 'rb').read())
le = struct.unpack_from('<I', d, 0x3C)[0]
assert d[le:le + 2] == b'LE'
datapg = struct.unpack_from('<I', d, le + 0x80)[0]
pad = (-datapg) % 512
if pad:
    d[datapg:datapg] = bytes(pad)
    struct.pack_into('<I', d, le + 0x80, datapg + pad)
    nonres = struct.unpack_from('<I', d, le + 0x88)[0]
    if nonres:
        struct.pack_into('<I', d, le + 0x88, nonres + pad)
objtab = le + struct.unpack_from('<I', d, le + 0x40)[0]
pre = 0
for i in range(struct.unpack_from('<I', d, le + 0x44)[0]):
    o = objtab + 24 * i
    flags, pcnt = struct.unpack_from('<I', d, o + 8)[0], struct.unpack_from('<I', d, o + 16)[0]
    flags |= 0x0004 | 0x0040                    # preload
    struct.pack_into('<I', d, o + 8, flags)
    pre += pcnt
struct.pack_into('<I', d, le + 0x84, pre)
ent = le + struct.unpack_from('<I', d, le + 0x5C)[0]
if d[ent + 1] == 3:
    for i in range(d[ent]):
        d[ent + 4 + i * 5] |= 0x02
n = len(d)
struct.pack_into('<HH', d, 2, n % 512, (n + 511) // 512)
open(p, 'wb').write(d)
print('%s: %d bytes, %d preload pages' % (p, n, pre))
