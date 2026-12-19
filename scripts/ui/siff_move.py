"""Move objects of Siff scenes (every keyframe), for the front-end build (scripts/ui/build_fe.py).

spec = {scene file name under extract/ui: {object hash "0x...": (dx, dy)}}; writes
<out>/<scene source>.dat/.rel. A scene also edited by another step must be done in one place.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import siff  # noqa: E402


def _tracks(o, want, found):
    if isinstance(o, dict):
        if o.get('object') in want and isinstance(o.get('keys'), list):
            found.setdefault(o['object'], []).append(o)
        for v in o.values():
            _tracks(v, want, found)
    elif isinstance(o, list):
        for v in o:
            _tracks(v, want, found)


def apply(spec, out_dir):
    for scene, moves in spec.items():
        src = os.path.join(ROOT, 'extract', 'ui', scene)
        doc = json.load(open(os.path.join(src, 'siff.json'), encoding='utf-8'))
        want = {k.lower() for k in moves}
        found = {}
        _tracks(doc, want, found)
        for obj, (dx, dy) in moves.items():
            tracks = found.get(obj.lower())
            if not tracks:
                raise SystemExit('siff_move: %s has no keyframes for %s' % (scene, obj))
            for t in tracks:
                for k in t['keys']:
                    k['x'] += dx
                    k['y'] += dy
        dat, rel = siff.encode_doc(doc, siff.Ctx(src))
        out = os.path.join(out_dir, doc['source'])
        os.makedirs(os.path.dirname(out), exist_ok=True)
        open(out + '.dat', 'wb').write(siff.lz10_compress(dat))
        open(out + '.rel', 'wb').write(rel)
        print('move: %s (%d objects) -> %s.dat' % (scene, len(moves), doc['source']))
