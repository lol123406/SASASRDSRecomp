"""Reference run in DeSmuME (py-desmume): plays an input script of the host build and dumps frames.
Usage: toolchains/pydesmume/Scripts/python.exe -I scripts/reference/desmume_run.py ROM OUTDIR INPUTFILE F1,F2,...
       [-from STATE:FRAME] [-save STATE:FRAME]
-from: start from a save state taken at that frame instead of booting (~200 frames/s, so save one
before the race and reuse it). -save: write such a state on the way."""
import os, sys, time
from desmume.emulator import DeSmuME
from desmume.controls import Keys, keymask
rom, out, inp, dumps = sys.argv[1:5]
opt = dict(zip(sys.argv[5::2], sys.argv[6::2]))
def st(k):
    if k not in opt: return None, 0
    p, f = opt[k].rsplit(":", 1); return p, int(f)
src, f0 = st("-from"); dst, fs = st("-save"); off = 0
os.makedirs(out, exist_ok=True)
ev = []
for tok in open(inp).read().replace("\n", ",").split(","):
    if tok.strip():
        p = tok.strip().split(":")
        ev.append((int(p[0]) + off, int(p[2]) if len(p) > 2 else 6, keymask(getattr(Keys, "KEY_" + p[1]))))
want = sorted(int(x) + off for x in dumps.split(","))
emu = DeSmuME(); emu.open(os.path.abspath(rom)); emu.volume_set(0)
if src: emu.savestate.load_file(src)
t = time.time()
for f in range(f0 + 1, want[-1] + 1):
    m = 0
    for a, d, k in ev:
        if a <= f < a + d: m |= k
    emu.input.keypad_update(m)
    if f not in want: emu.skip_next_frame()
    emu.cycle(False)
    if dst and f == fs: emu.savestate.save_file(dst)
    if f in want: emu.screenshot().save(f"{out}/ref_{f - off:06d}.png")
print("frames", want[-1], "sec", round(time.time() - t, 1), flush=True)
os._exit(0)
