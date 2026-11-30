"""What is the player standing on? Read-only.

Prints the pawn's Base (the actor it stands on), every level actor whose collision bounds come
within `margin` units of the feet (default 150), and, when the base holds static meshes (a
StaticMeshCollectionActor), the meshes under the feet with their flags and collision boxes in
world space. Found the intro's invisible walls (devlog section 23).

    python -I tools/probe/standing_on.py [margin]
"""
import struct
import sys

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

GNAMES = EXE_BASE + 0xFA3624
p = Proc()
nd, nn = p.u32(GNAMES), p.u32(GNAMES + 4)


def name_text(index, number=0):
    if not (0 <= index < nn):
        return "?"
    entry = p.u32(nd + index * 4)
    text = p.cstr(entry + 0x10, 96) if entry else "?"
    return f"{text}_{number - 1}" if number > 0 else text  # FName: index, then number (+1)


def oname(obj):
    return name_text(p.i32(obj + 0x28), p.i32(obj + 0x2C) or 0) if obj else "None"


def full(obj):  # with its outers: package.group.name
    parts = []
    while obj and len(parts) < 8:
        parts.append(oname(obj))
        obj = p.u32(obj + 0x24)
    return ".".join(reversed(parts))


def chain(obj):  # class < superclass < ... < Actor
    cls, names = p.u32(obj + 0x30), []
    while cls and len(names) < 16:
        names.append(oname(cls))
        if names[-1] == "Actor":
            break
        cls = p.u32(cls + 0x44)
    return " < ".join(names)


def array(addr):  # TArray of pointers: data, count
    data, n = p.u32(addr), p.i32(addr + 4)
    return struct.unpack(f"<{n}I", p.read(data, n * 4)) if data and 0 < n < 100000 else ()


def vec(addr):
    return struct.unpack("<3f", p.read(addr, 12))


def near(feet, bounds, margin):  # bounds: origin, extent, radius
    return all(abs(f - o) <= e + margin for f, o, e in zip(feet, bounds[:3], bounds[3:6]))


def xf(m, v):  # Unreal's row vector times matrix
    return tuple(v[0] * m[c] + v[1] * m[4 + c] + v[2] * m[8 + c] + m[12 + c] for c in range(3))


margin = float(sys.argv[1]) if len(sys.argv) > 1 else 150.0
pawn = p.u32(EXE_BASE + 0xFCCBDC)
loc = vec(pawn + 0xC4)
half = p.f32(p.u32(pawn + 0x3E0) + 0x1C4)  # CylinderComponent.CollisionHeight
feet = (loc[0], loc[1], loc[2] - half)
base = p.u32(pawn + 0x110)  # Actor.Base
print(f"feet {feet[0]:.0f} {feet[1]:.0f} {feet[2]:.0f}  physics {p.read(pawn + 0x104, 1)[0]}")
print(f"Base: {oname(base)} [{chain(base) if base else ''}]")

# The persistent level and every visible streaming level (game.cpp LevelActors).
world_info = p.u32(pawn + 0x160)
persistent = p.u32(world_info + 0x24)
levels = [persistent]
for entry in array(world_info + 0x314):
    if entry and (p.u32(entry + 0x5C) or 0) & 1 and p.u32(entry + 0x40) not in (0, persistent):
        levels.append(p.u32(entry + 0x40))

print(f"\nActors whose collision component comes within {margin:.0f} units of the feet:")
for level in levels:
    for actor in array(level + 0x38):
        comp = actor and p.u32(actor + 0x208)  # Actor.CollisionComponent
        b = p.read(comp + 0xCC, 28) if comp else None  # PrimitiveComponent.Bounds
        if not b or not near(feet, struct.unpack("<7f", b), margin):
            continue
        f120, f124, f128 = p.u32(actor + 0x120), p.u32(actor + 0x124), p.u32(actor + 0x128)
        print(f"  {oname(actor)} [{chain(actor)}]  hidden {bool(f120 & 2)} collideActors {bool(f124 & 0x10000000)} "
              f"blockActors {bool(f128 & 1)}")

if base:
    print(f"\n{oname(base)}'s static meshes near the feet:")
    for comp in array(base + 0x44):  # Actor.AllComponents
        b = p.read(comp + 0xCC, 28) if comp else None
        if oname(p.u32(comp + 0x30)) != "StaticMeshComponent" or not b or not near(feet, struct.unpack("<7f", b), margin):
            continue
        f114, f118 = p.u32(comp + 0x114), p.u32(comp + 0x118)
        mesh = p.u32(comp + 0x1DC)
        print(f"  {oname(comp)}: {full(mesh)}  HiddenGame {bool(f114 & 4)} CollideActors {bool(f118 & 0x10)} "
              f"BlockActors {bool(f118 & 0x40)} UseSimpleBoxCollision {bool(p.u32(mesh + 0xC4) & 1)}")
        to_world = struct.unpack("<16f", p.read(comp + 0x60, 64))  # LocalToWorld
        body = p.u32(mesh + 0x88)  # StaticMesh.BodySetup
        for elem in range(p.i32(body + 0x44 + 0x10) if body else 0):  # AggGeom.BoxElems
            e = p.read(p.u32(body + 0x44 + 0xC) + elem * 0x50, 0x50)
            tm, size = struct.unpack_from("<16f", e), struct.unpack_from("<3f", e, 0x40)
            corners = [xf(to_world, xf(tm, (sx * size[0] / 2, sy * size[1] / 2, sz * size[2] / 2)))
                       for sx in (-1, 1) for sy in (-1, 1) for sz in (-1, 1)]
            low = [min(c[k] for c in corners) for k in range(3)]
            high = [max(c[k] for c in corners) for k in range(3)]
            print(f"    box: x {low[0]:.0f}..{high[0]:.0f}  y {low[1]:.0f}..{high[1]:.0f}  z {low[2]:.0f}..{high[2]:.0f}")
