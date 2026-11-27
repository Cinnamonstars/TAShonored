"""Step 1: find GNames (TArray<FNameEntry*>) in Dishonored.exe's static data.

UE3 always registers hard-coded names first: index 0 = "None", 1 = "ByteProperty",
2 = "IntProperty", 3 = "BoolProperty"... So we look for a {Data, Num, Max} triple in the
exe image whose Data[0] points to an entry containing "None" and Data[1] -> "ByteProperty".
"""
import struct
import sys

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

p = Proc()
image_size = 0x01160000
image = p.read_region_safe(EXE_BASE, image_size)
print(f"pid {p.pid}, read {len(image):#x} bytes of image")


def entry_name(ptr):
    raw = p.read(ptr, 0x40)
    if raw is None:
        return None, None
    for off in range(0, 0x20, 4):
        if raw[off:off + 5] == b"None\0":
            return off, False
        if raw[off:off + 10] == "None\0".encode("utf-16-le"):
            return off, True
    return None, None


hits = []
for i in range(0, len(image) - 12, 4):
    data, num, mx = struct.unpack_from("<III", image, i)
    if not (10000 < num <= mx < 2_000_000) or data < 0x10000:
        continue
    e0 = p.u32(data)
    if not e0:
        continue
    off, wide = entry_name(e0)
    if off is None:
        continue
    e1 = p.u32(data + 4)
    name1 = p.cstr(e1 + off, 32, wide) if e1 else None
    hits.append((EXE_BASE + i, data, num, mx, off, wide, name1))

for h in hits:
    addr, data, num, mx, off, wide, name1 = h
    print(f"GNames candidate at {addr:#x} (exe+{addr - EXE_BASE:#x}): data={data:#x} num={num} max={mx} "
          f"name offset in entry={off:#x} wide={wide} name[1]={name1!r}")
