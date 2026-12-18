"""Guess names for unnamed Siff hashes (dictionary attack on Sumo's lookup2).

Usage (repo root, after `siff.py unpack`):
  .venv\\Scripts\\python.exe -I scripts\\ui\\siff_crack.py [extra words ...]

Vocabulary = words of the decoded EN/US strings + ROM file-name parts + generic UI
words + numbers (plus any words given). Tries single words, word pairs joined by
'_', '' or ' ', and triples of generic words. Prints new "hash name" lines; append
the plausible ones to scripts/ui/siff_names.txt. ~25M guesses -> ~40 random 32-bit
collisions are expected among 6000+ hashes, so reject names that look like noise.
"""
import glob
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import siff  # noqa: E402

GENERIC = '''TOP BOTTOM BOT BTM BG BACK BACKGROUND BUTTON BUTTONS ARROW ARROWS LEFT RIGHT UP DOWN SELECT SELECTED
UNSELECTED HIGHLIGHT HIGHLIGHTED TITLE TEXT TXT ICON BOX PANEL FRAME BAR HEADER FOOTER IN OUT ON OFF IDLE START END
STOP SHOW HIDE HIDDEN VISIBLE DEFAULT NORMAL INIT OPEN CLOSE CLOSED FADE TRANSITION ENTER EXIT INTRO OUTRO LOOP PULSE
FLASH GLOW MAIN MENU OPTION OPTIONS ITEM ITEMS LIST CURSOR POINTER TICK CROSS LOCK LOCKED UNLOCKED NEW PRESS PRESSED
DISABLED ENABLED ACTIVE INACTIVE A B X Y L R OK CANCEL YES NO CONFIRM PROMPT SCROLL SLIDER LOGO SEGA SCREEN GROUP
GRP TEX IMG IMAGE PIC STATE STATUS ANIM KEY KEYFRAME MOVE STILL ZOOM SPIN ROTATE SLIDE BOUNCE HOLD WAIT RESET BLANK
EMPTY FULL HALF ALL NONE POS LAP LEVEL'''.split()


def main():
    siff.load_names()
    targets = set()

    def walk(x):
        if isinstance(x, dict):
            for v in x.values():
                walk(v)
        elif isinstance(x, list):
            for v in x:
                walk(v)
        elif isinstance(x, str) and x.startswith('0x') and len(x) == 10:
            targets.add(int(x, 16))

    for f in glob.glob(os.path.join(siff.ROOT, 'extract', 'ui', '*', 'siff.json')):
        walk(json.load(open(f, encoding='utf-8')))
    toks = set(GENERIC) | set(w.upper() for w in sys.argv[1:])
    for f in glob.glob(os.path.join(siff.ROOT, 'extract', 'ui', '*_[EU][NS]', 'siff.json')):
        for s in json.load(open(f, encoding='utf-8')).get('text', {}).get('strings', []):
            toks |= {w.upper() for w in re.findall(r'[A-Za-z0-9]+', s['text'])}
    for f in glob.glob(os.path.join(siff.ROOT, 'extract', 'files', '**', '*'), recursive=True):
        stem = os.path.splitext(os.path.basename(f))[0]
        toks |= {w.upper() for w in re.split(r'[_\W]+|(?<=[a-z])(?=[A-Z])', stem) if w}
    toks |= {str(i) for i in range(33)} | {'%02d' % i for i in range(33)}
    toks = sorted(toks)
    print('# %d unnamed hashes, vocabulary %d' % (len(targets), len(toks)), file=sys.stderr)
    found = {}

    def test(s):
        h = siff.lookup2(s.encode())
        if h in targets and h not in found:
            found[h] = s
            print('0x%08x %s' % (h, s), flush=True)

    for a in toks:
        for v in (a, a.lower(), a.capitalize()):
            test(v)
    for a in toks:
        for b in toks:
            test(a + '_' + b); test(a + b); test(a + ' ' + b)
    small = GENERIC + [str(i) for i in range(10)]
    for a in small:
        for b in small:
            for c in small:
                test(a + '_' + b + '_' + c)


if __name__ == '__main__':
    main()
