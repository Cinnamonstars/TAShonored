"""Read the mana regen tweak values from every DisTweaks_PlayerPawn_Attributes instance."""
import struct
import sys

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

GNAMES, GOBJECTS = EXE_BASE + 0xFA3624, EXE_BASE + 0xF915E0
p = Proc()
nd, nn = p.u32(GNAMES), p.u32(GNAMES + 4)


def name(i):
    e = p.u32(nd + i * 4) if 0 <= i < nn else 0
    return p.cstr(e + 0x10, 96) if e else None


def oname(o):
    return name(p.u32(o + 0x28))


def full(o):
    parts = []
    while o and len(parts) < 10:
        parts.append(oname(o) or "?")
        o = p.u32(o + 0x24)
    return ".".join(reversed(parts))


od, on = p.u32(GOBJECTS), p.u32(GOBJECTS + 4)
ptrs = struct.unpack(f"<{on}I", p.read(od, on * 4))
fields = {"RegenAmount": 0x7DC, "RegenAdditivePortion": 0x7F8, "RegenStepTime": 0x814,
          "RegenInitialDelay": 0x830}
for o in ptrs:
    if not o:
        continue
    cls = p.u32(o + 0x30)
    if cls and oname(cls) == "DisTweaks_PlayerPawn_Attributes":
        print(full(o))
        for label, off in fields.items():
            vals = struct.unpack("<5f", p.read(o + off + 8, 20))
            print(f"   {label:<22} base {vals[0]:<8g} easy {vals[1]:<8g} normal {vals[2]:<8g} "
                  f"hard {vals[3]:<8g} very hard {vals[4]:<8g}")
