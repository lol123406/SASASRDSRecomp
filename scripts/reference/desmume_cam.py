"""Same-camera reference in DeSmuME: holds each camera of a list for 8 frames in a race and dumps it.
Usage: toolchains/pydesmume/Scripts/python.exe -I scripts/reference/desmume_cam.py ROM STATE CAMS OUTDIR
CAMS: 9 hex words per line (the last 9: pick lines of a host -camrec file) = eye, target, up (scene *0x027E0188 +0x2060, +0x206C, +0x2078)."""
import os, sys, time
from desmume.emulator import DeSmuME
rom, state, cams, out = sys.argv[1:5]
os.makedirs(out, exist_ok=True)
C = [[int(w, 16) for w in l.split()[-9:]] for l in open(cams) if l.strip()]
emu = DeSmuME(); emu.open(os.path.abspath(rom)); emu.volume_set(0); emu.savestate.load_file(state)
cur = [None]; mem = emu.memory; hits = [0]
def cam(a, n):
    s = mem.unsigned[0x027E0188:0x027E018C:4]
    s = s if isinstance(s, int) else s[0]
    if not s or cur[0] is None: return
    hits[0] += 1
    mem.write_long(s + 0x205C, 0)
    for i, w in enumerate(cur[0]): mem.write_long(s + 0x2060 + 4 * i, w)
mem.register_exec(0x02039C84, cam)
t = time.time()
for i, c in enumerate(C):
    cur[0] = c
    for k in range(8):
        if k < 7: emu.skip_next_frame()
        emu.input.keypad_update(0); emu.cycle(False)
    emu.screenshot().save(f"{out}/cam_{i:03d}.png")
print("cams", len(C), "hook hits", hits[0], "sec", round(time.time() - t, 1), flush=True)
os._exit(0)
