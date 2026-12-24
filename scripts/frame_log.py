"""Per-frame times recorded on a device (debug.sasr.framelog=N -> <files>/frames.csv at frame N).
Usage: frame_log.py FILE [--from F] [--to F] [--block N] [--worst N]
Per block: frames per second, percentiles of the emulation and GL times, frames whose start came more than 1.5 periods
after the one before (late), and frames without a new 3D list (rep). Then the worst frames, each with what took the time."""
import argparse
import csv

ap = argparse.ArgumentParser()
ap.add_argument('file')
ap.add_argument('--from', dest='a', type=int, default=0)
ap.add_argument('--to', type=int, default=1 << 30)
ap.add_argument('--block', type=int, default=600)
ap.add_argument('--worst', type=int, default=15)
o = ap.parse_args()
R = [{k: float(v) for k, v in r.items()} for r in csv.DictReader(open(o.file))]
for p, r in zip(R, R[1:]):
    r['dt'] = r['start_ms'] - p['start_ms']
    r['rep'] = r['list'] == p['list']
R = [r for r in R[1:] if o.a <= r['frame'] <= o.to]
pc = lambda v, q: sorted(v)[min(len(v) - 1, int(len(v) * q))]
print('frames          fps   emu 50/95/99/max            stop  issue 50/95/99     swap 50/95      late rep pics layouts')
for i in range(0, len(R), o.block):
    B = R[i:i + o.block]
    e, g, w = ([r[k] for r in B] for k in ('emu', 'issue', 'swap'))
    print(f"{B[0]['frame']:6.0f}-{B[-1]['frame']:<6.0f} {1000 * len(B) / sum(r['dt'] for r in B):6.2f}  "
          f"{pc(e, .5):5.1f} {pc(e, .95):5.1f} {pc(e, .99):5.1f} {max(e):6.1f}   {pc([r['latch'] for r in B], .5):5.1f}  "
          f"{pc(g, .5):5.1f} {pc(g, .95):5.1f} {pc(g, .99):5.1f}  {pc(w, .5):5.1f} {pc(w, .95):5.1f}  "
          f"{sum(r['dt'] > 25 for r in B):4d} {sum(r['rep'] for r in B):4d} {sum(r['pics'] for r in B) / len(B):.2f} {sorted({int(r['layout']) for r in B})}")
print('worst frames:')
for r in sorted(sorted(R, key=lambda r: -r['dt'])[:o.worst], key=lambda r: r['frame']):
    print(f"  {r['frame']:6.0f}: {r['dt']:6.1f} ms since the last; emu {r['emu']:.1f}, stopped {r['stop']:.1f} (latch {r['latch']:.1f}), sleep {r['sleep']:.1f}, issue {r['issue']:.1f}, swap {r['swap']:.1f}, layout {r['layout']:.0f}")
