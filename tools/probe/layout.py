"""Step 3: work out UObject / UField / UStruct / UProperty layouts.

Anchors we know: UObject.Index @0x4, UObject.Name @0x28, and the property
DishonoredPlayerPawn.m_Mana must have Offset == 0xA58 (D-Trainer), Actor.Location 0xC4.
"""
import struct
import sys

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

GNAMES = EXE_BASE + 0xFA3624
GOBJECTS = EXE_BASE + 0xF915E0
NAME_STR_OFF = 0x10
HDR = 0x80  # bytes of each object we snapshot

p = Proc()
names_data, names_num = p.u32(GNAMES), p.u32(GNAMES + 4)
name_ptrs = struct.unpack(f"<{names_num}I", p.read(names_data, names_num * 4))
_name_cache = {}


def name(idx):
    if idx in _name_cache:
        return _name_cache[idx]
    s = None
    if 0 <= idx < names_num and name_ptrs[idx]:
        s = p.cstr(name_ptrs[idx] + NAME_STR_OFF, 96)
    _name_cache[idx] = s
    return s


obj_data, obj_num = p.u32(GOBJECTS), p.u32(GOBJECTS + 4)
obj_ptrs = struct.unpack(f"<{obj_num}I", p.read(obj_data, obj_num * 4))
hdr = {}
for ptr in obj_ptrs:
    if ptr:
        b = p.read(ptr, HDR)
        if b:
            hdr[ptr] = b


def u32(ptr, off):
    b = hdr.get(ptr)
    if b and off + 4 <= len(b):
        return struct.unpack_from("<I", b, off)[0]
    return p.u32(ptr + off)


def oname(ptr):
    return name(u32(ptr, 0x28)) if ptr in hdr else None


by_name = {}
for ptr in hdr:
    by_name.setdefault(oname(ptr), []).append(ptr)
print(f"{len(hdr)} objects snapshotted")

obj_class = by_name["Object"][0]
core = [o for o in by_name.get("Core", [])]
for off in range(0x2C, 0x48, 4):
    v = u32(obj_class, off)
    print(f"  Object+{off:#x} -> {v:#x} name={oname(v)!r}")

# Pick Outer/Class offsets automatically
CLASS_OFF = next(o for o in range(0x2C, 0x48, 4) if oname(u32(obj_class, o)) == "Class")
OUTER_OFF = next(o for o in range(0x8, 0x48, 4) if oname(u32(obj_class, o)) == "Core")
print(f"Class @{CLASS_OFF:#x}, Outer @{OUTER_OFF:#x}")


def full(ptr):
    parts = []
    while ptr and len(parts) < 8:
        parts.append(oname(ptr) or "?")
        ptr = u32(ptr, OUTER_OFF)
    return ".".join(reversed(parts))


def find(path):
    leaf = path.split(".")[-1]
    return [o for o in by_name.get(leaf, []) if full(o).endswith(path)]


mana = find("DishonoredPlayerPawn.m_Mana")
loc = find("Actor.Location")
print("m_Mana objects:", [(hex(o), full(o), oname(u32(o, CLASS_OFF))) for o in mana])
print("Actor.Location objects:", [(hex(o), full(o), oname(u32(o, CLASS_OFF))) for o in loc])
m, l = mana[0], loc[0]
for off in range(0x30, HDR, 4):
    if u32(m, off) == 0xA58:
        print(f"  m_Mana+{off:#x} == 0xA58; Location at same offset = {u32(l, off):#x}")

pawn_cls = [o for o in find("DishonoredPlayerPawn") if oname(u32(o, CLASS_OFF)) == "Class"][0]
print("DishonoredPlayerPawn class", hex(pawn_cls))
for off in range(0x30, HDR, 4):
    v = u32(pawn_cls, off)
    if v in hdr:
        print(f"  class+{off:#x} -> {full(v)} ({oname(u32(v, CLASS_OFF))})")
for off in range(0x30, 0x50, 4):
    v = u32(m, off)
    if v in hdr:
        print(f"  m_Mana+{off:#x} -> {full(v)} ({oname(u32(v, CLASS_OFF))})")

