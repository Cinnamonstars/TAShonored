# Memory probes

Small Python scripts that read a running Dishonored.exe (patch 1.2) from outside, read-only,
using `ReadProcessMemory`. Nothing is injected or written. They're how TAShonored's addresses
were found, and they're the starting point for supporting another patch.

Run them with the game loaded into a level: `python -I tools/probe/<script>.py`

| Script | What it does |
|---|---|
| `find_gnames.py` | Finds the engine's name table (GNames) by looking for "None", "ByteProperty", ... |
| `find_gobjects.py` | Finds the object table (GObjects) and the Index/Name fields of UObject |
| `layout.py` | Works out Outer/Class/Next/Children/Offset using known anchors (m_Mana = 0xA58) |
| `dump_sdk.py <out.txt>` | Writes every class and struct with its fields' offsets and types |
| `live.py` | Prints the player's mana, regen and blink state a few times |
| `tweaks.py` | Prints the mana regen tuning values from the game's tweak objects |
| `record_regen.py` | Waits for a mana change, then logs mana/regen/blink changes at 50 Hz |
| `standing_on.py [margin]` | What the player stands on: its Base actor, actors near the feet, and the static meshes under them with their collision boxes |

`mem.py` holds the shared process-reading helpers. The addresses at the top of each script are
for 1.2; another patch needs `find_gnames.py`/`find_gobjects.py` run again and the constants updated.

The dump that `dump_sdk.py` writes is derived from the game. Keep it out of this repo.
