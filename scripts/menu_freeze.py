"""How long the picture stood still: stretches in which the game drew no new 3D list, from a framelog CSV
(debug.sasr.framelog). Usage: menu_freeze.py FILE FROM TO [MIN_MS=60]"""
import csv, sys
rows = [r for r in csv.DictReader(open(sys.argv[1])) if int(sys.argv[2]) <= int(r['frame']) <= int(sys.argv[3])]
lim = float(sys.argv[4]) if len(sys.argv) > 4 else 60
last, out = rows[0], []
for r in rows[1:]:
    if r['list'] != last['list']:
        ms = float(r['start_ms']) - float(last['start_ms'])
        if ms > lim: out.append((ms, int(r['frame'])))
        last = r
print(f'{len(out)} freezes over {lim:.0f} ms, {sum(m for m, _ in out):.0f} ms in all:', ' '.join(f'{m:.0f}@{f}' for m, f in out))
