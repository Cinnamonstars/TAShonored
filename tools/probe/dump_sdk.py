"""Step 4: dump every class/struct with its properties and offsets (an "SDK dump").

Layout (Dishonored 1.2, 32-bit), found by layout.py:
  UObject:   +0x04 Index, +0x24 Outer, +0x28 Name (FName), +0x30 Class
  UField:    +0x38 Next
  UStruct:   +0x44 SuperField, +0x48 Children
  UProperty: +0x5C Offset; ArrayDim/ElementSize found below
"""
import struct
import sys
from collections import defaultdict

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

GNAMES, GOBJECTS, NAME_STR_OFF = EXE_BASE + 0xFA3624, EXE_BASE + 0xF915E0, 0x10
OUTER, NAME, CLASS, NEXT, SUPER, CHILDREN, OFFSET = 0x24, 0x28, 0x30, 0x38, 0x44, 0x48, 0x5C
HDR = 0x90
OUT = sys.argv[1]

p = Proc()
nd, nn = p.u32(GNAMES), p.u32(GNAMES + 4)
name_ptrs = struct.unpack(f"<{nn}I", p.read(nd, nn * 4))
names = {}


def name(i):
    if i not in names:
        names[i] = p.cstr(name_ptrs[i] + NAME_STR_OFF, 96) if 0 <= i < nn and name_ptrs[i] else None
    return names[i]


od, on = p.u32(GOBJECTS), p.u32(GOBJECTS + 4)
hdr = {}
for ptr in struct.unpack(f"<{on}I", p.read(od, on * 4)):
    if ptr:
        b = p.read(ptr, HDR)
        if b:
            hdr[ptr] = b


def u32(ptr, off):
    b = hdr.get(ptr)
    if b is not None and off + 4 <= len(b):
        return struct.unpack_from("<I", b, off)[0]
    return p.u32(ptr + off) or 0


def oname(ptr):
    return name(u32(ptr, NAME)) if ptr in hdr else None


def cname(ptr):
    return oname(u32(ptr, CLASS))


def full(ptr):
    parts = []
    while ptr and len(parts) < 10:
        parts.append(oname(ptr) or "?")
        ptr = u32(ptr, OUTER)
    return ".".join(reversed(parts))


by_name = defaultdict(list)
for ptr in hdr:
    by_name[oname(ptr)].append(ptr)


def find(path, cls=None):
    leaf = path.split(".")[-1]
    return [o for o in by_name[leaf] if full(o).endswith(path) and (cls is None or cname(o) == cls)]


# --- discover the remaining UProperty fields from known properties ---
mana = find("DishonoredPlayerPawn.m_Mana")[0]           # int, ArrayDim 1, ElementSize 4
charms = find("DishonoredPlayerPawn.m_WhaleBoneCharmSlots")[0]  # int[10]
ARRAYDIM = next(o for o in range(0x3C, OFFSET, 4) if u32(mana, o) == 1 and u32(charms, o) == 10)
ELEMSIZE = next(o for o in range(0x3C, OFFSET, 4) if u32(mana, o) == 4 and u32(charms, o) == 4)
location = find("Actor.Location")[0]
vector = find("Object.Vector", "ScriptStruct")[0]
STRUCT_REF = next(o for o in range(OFFSET + 4, HDR, 4) if u32(location, o) == vector)
blink = find("DishonoredPlayerPawn.m_pBlinkPower")[0]
blink_cls = find("DishonoredActivePowerComponent_Blink", "Class")[0]
OBJ_CLASS_REF = next(o for o in range(OFFSET + 4, HDR, 4) if u32(blink, o) == blink_cls)
bools = [o for o in hdr if cname(o) == "BoolProperty"][:200]
BITMASK = next(o for o in range(OFFSET + 4, HDR, 4)
               if all((v := u32(b, o)) and v & (v - 1) == 0 for b in bools))
print(f"ArrayDim @{ARRAYDIM:#x} ElementSize @{ELEMSIZE:#x} Struct @{STRUCT_REF:#x} "
      f"PropertyClass @{OBJ_CLASS_REF:#x} BitMask @{BITMASK:#x}")


def type_of(prop):
    c = cname(prop)
    if c == "StructProperty":
        return oname(u32(prop, STRUCT_REF)) or "struct?"
    if c in ("ObjectProperty", "ComponentProperty", "ClassProperty", "InterfaceProperty"):
        return f"{oname(u32(prop, OBJ_CLASS_REF)) or '?'}*"
    if c == "BoolProperty":
        return f"bool(mask {u32(prop, BITMASK):#x})"
    return c.replace("Property", "").lower() if c else "?"


def props(struct_ptr):
    out, child, guard = [], u32(struct_ptr, CHILDREN), 0
    while child and guard < 5000:
        c = cname(child)
        if c and c.endswith("Property"):
            out.append(child)
        child, guard = u32(child, NEXT), guard + 1
    return sorted(out, key=lambda q: u32(q, OFFSET))


with open(OUT, "w", encoding="utf-8") as f:
    containers = [o for o in hdr if cname(o) in ("Class", "ScriptStruct")]
    for s in sorted(containers, key=full):
        sup = u32(s, SUPER)
        f.write(f"\n{cname(s).lower()} {full(s)}" + (f" : {full(sup)}" if sup else "") + "\n")
        for q in props(s):
            dim = u32(q, ARRAYDIM)
            arr = f"[{dim}]" if dim > 1 else ""
            f.write(f"  +{u32(q, OFFSET):#06x} {type_of(q):<34} {oname(q)}{arr}\n")
print(f"wrote {len(containers)} classes/structs to {OUT}")
