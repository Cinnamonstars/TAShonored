"""Read the live mana/regen/blink state from the player pawn a few times."""
import sys
import time

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

p = Proc()
samples = int(sys.argv[1]) if len(sys.argv) > 1 else 5
for _ in range(samples):
    pawn = p.u32(EXE_BASE + 0xFCCBDC)
    if not pawn:
        print("no pawn")
    else:
        regen_flags = p.u32(pawn + 0x8A0)
        blink = p.u32(pawn + 0xAA0)
        print(f"mana {p.i32(pawn + 0xA58)}/{p.i32(pawn + 0xA5C)} prev {p.i32(pawn + 0xA60)} | "
              f"regenCountDown {p.f32(pawn + 0xFC4):.3f} regenAmount {p.i32(pawn + 0xFC8)} "
              f"regenInProgress {bool(regen_flags & 0x100)} | health {p.i32(pawn + 0x344)}", end="")
        if blink:
            print(f" | blink cooldown {p.f32(blink + 0x138):.3f} timeToNext {p.f32(blink + 0x98):.3f} "
                  f"between {p.f32(blink + 0x9C):.3f} active {bool(p.u32(blink + 0xA0) & 1)} "
                  f"maxDist {p.f32(blink + 0x90):.1f}")
        else:
            print(" | no blink power")
    time.sleep(0.5)
