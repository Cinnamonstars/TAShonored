"""Record mana/regen/blink state at ~50 Hz, printing only changes.

Waits (up to 15 min) for the first mana change, then records until 25 s pass with no mana
change, or 4 minutes total.
"""
import sys
import time

sys.path.insert(0, __file__.rsplit("\\", 1)[0])
from mem import EXE_BASE, Proc

p = Proc()


def snap():
    pawn = p.u32(EXE_BASE + 0xFCCBDC)
    if not pawn:
        return None
    blink = p.u32(pawn + 0xAA0) or 0
    return {
        "mana": p.i32(pawn + 0xA58), "max": p.i32(pawn + 0xA5C), "prev": p.i32(pawn + 0xA60),
        "cd": p.f32(pawn + 0xFC4), "amt": p.i32(pawn + 0xFC8),
        "regen": bool((p.u32(pawn + 0x8A0) or 0) & 0x100),
        "bActive": bool((p.u32(blink + 0xA0) or 0) & 1) if blink else None,
        "bCool": round(p.f32(blink + 0x138), 3) if blink else None,
        "steps": p.i32(blink + 0x12C) if blink else None,
    }


start_wait = time.time()
first = snap()
while time.time() - start_wait < 900:
    s = snap()
    if s and first and s["mana"] != first["mana"]:
        break
    time.sleep(0.02)
else:
    sys.exit("no mana change seen in 15 minutes")

t0 = time.time()
last_change = t0
prev = None
print(f"recording (initial {first})", flush=True)
while time.time() - last_change < 25 and time.time() - t0 < 240:
    s = snap()
    if s is None:
        time.sleep(0.02)
        continue
    keys = ("mana", "max", "prev", "amt", "regen", "bActive", "steps")
    if prev is None or any(s[k] != prev[k] for k in keys) or (s["cd"] > 0) != (prev["cd"] > 0):
        print(f"t={time.time() - t0:7.3f}  mana {s['mana']:3}/{s['max']} prev {s['prev']:3}  "
              f"countdown {s['cd']:8.3f}  regenAmt {s['amt']:3}  regen {s['regen']!s:5}  "
              f"blink active {s['bActive']!s:5} steps {s['steps']} cool {s['bCool']}", flush=True)
        if prev is not None and s["mana"] != prev["mana"]:
            last_change = time.time()
        prev = s
    time.sleep(0.02)
print("done", flush=True)
