"""String-table edits for Siff scenes, every language (used by scripts/ui/build_fe.py).

Scenes keep their text in per-language Siff files (`Assets/<Scene>_<LANG>.dat`, a TEXT chunk of
{id hash, text}). A script shows a string by id with Obj_PlayAnim(textObject, id), so new strings
added here are usable from the menu scripts by hash (smosc: u"NAME").

spec = {scene: {key: text or {lang: text}}}; key = an existing id ('0x1234abcd') to change, or a
new string name (its id = lookup2(name)). A per-language dict falls back to 'EN' for languages
it does not list. Reads the unpacked scenes in extract/ui (siff.py unpack).
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import siff  # noqa: E402

LANGS = ['EN', 'US', 'FR', 'GE', 'IT', 'SP']


def apply(spec, out_dir, work_dir=None):
    for scene, edits in spec.items():
        for lang in LANGS:
            src = os.path.join(ROOT, 'extract', 'ui', '%s_%s' % (scene, lang))
            if not os.path.isdir(src):
                continue
            doc = json.load(open(os.path.join(src, 'siff.json'), encoding='utf-8'))
            strings = doc['text']['strings']
            by_id = {siff.hparse(s['id']): s for s in strings}
            for key, text in edits.items():
                if isinstance(text, dict):
                    text = text.get(lang, text['EN'])
                sid = int(key, 16) if key.startswith('0x') else siff.lookup2(key.encode('latin1'))
                if sid in by_id:
                    by_id[sid]['text'] = text
                elif key.startswith('0x'):
                    raise SystemExit('siff_text: %s_%s has no string %s' % (scene, lang, key))
                else:
                    s = {'id': '0x%08x' % sid, 'text': text}
                    strings.append(s)
                    by_id[sid] = s
            ctx = siff.Ctx(src)
            dat, rel = siff.encode_doc(doc, ctx)
            out = os.path.join(out_dir, doc['source'])
            os.makedirs(os.path.dirname(out), exist_ok=True)
            open(out + '.dat', 'wb').write(siff.lz10_compress(dat))
            open(out + '.rel', 'wb').write(rel)
            print('text: %s_%s (%d edits) -> %s.dat' % (scene, lang, len(edits), doc['source']))
