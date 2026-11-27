"""Step 2: find GObjects (TArray<UObject*>) and the UObject layout.

Every UObject stores its own index into GObjects (ObjectInternalInteger) and its FName
(an index into GNames). For each {Data, Num, Max} candidate we check whether some fixed
offset inside the first objects equals their array index.
"""
import struct
import sys

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

GNAMES = EXE_BASE + 0xFA3624
NAME_STR_OFF = 0x10

p = Proc()
names_data, names_num = p.u32(GNAMES), p.u32(GNAMES + 4)


def name(idx):
    if not (0 <= idx < names_num):
        return None
    e = p.u32(names_data + idx * 4)
    return p.cstr(e + NAME_STR_OFF, 64) if e else None


image = p.read_region_safe(EXE_BASE, 0x01160000)
for i in range(0, len(image) - 12, 4):
    data, num, mx = struct.unpack_from("<III", image, i)
    if not (20000 < num <= mx < 4_000_000) or data < 0x10000 or i * 4 == 0:
        continue
    ptrs = p.read(data, 4 * 64)
    if ptrs is None:
        continue
    objs = struct.unpack("<64I", ptrs)
    good_offsets = []
    for off in range(4, 0x40, 4):
        matches = sum(1 for k, o in enumerate(objs) if o and p.u32(o + off) == k)
        if matches >= 40:
            good_offsets.append(off)
    if good_offsets:
        print(f"GObjects candidate at {EXE_BASE + i:#x} (exe+{i:#x}): data={data:#x} num={num} max={mx} "
              f"index field at {[hex(o) for o in good_offsets]}")
        # Guess the FName offset: a field whose value is a valid name index for most objects
        for off in range(4, 0x48, 4):
            got = [name(p.u32(o + off) or -1) for o in objs[:12] if o]
            if sum(1 for g in got if g) >= 10:
                print(f"   name field at {off:#x}: {got}")
