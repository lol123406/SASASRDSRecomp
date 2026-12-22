"""Create a track expansion pack in a mod folder (docs/TRACK_IMPORT.md "Expansion packs").

An expansion is a new registry name that starts as a copy of a base track: the runtime registers it
from /Expansions/<name>.trk (runtime/src/hle/track_registry.c) with the base track's world, level,
record index and arena flag, and the game loads Tracks/<name>/Track.pkg. The package lists full
paths, so an expansion only carries the files it replaces; the rest stay the base track's.

Usage (repo root):
  .venv\\Scripts\\python.exe -I scripts\\trackpack\\xp_pack.py <mods_dir> <name> --base ff_easy
        [--own en,tc,...]   package keys' files copied into Tracks/<name>/ (then edited by other tools)
        [--slot N]          make course-select slot N start <name> (edits the SetupInGameData table;
                            rewrites <mods>/FrontEnd/FrontEndScripts.sbn from the ROM's copy)

Writes <mods>/Expansions/<name>.trk, <mods>/Tracks/<name>/Track.pkg (+ owned files) and
<mods>/Audio/tracks/<name>.xml (the game builds that path from the registry name; a copy of the
base track's sound list). Names: 1-19 characters.
Own-file short names = the last path part in the package ("en" = Entities, "tc" = TrackCol, ...).
"""
import argparse
import ast
import json
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
FILES = os.path.join(ROOT, 'extract', 'files')


def find_ci(folder, name):
    """Case-insensitive file/folder lookup (NitroFS paths are case-insensitive)."""
    for e in os.listdir(folder):
        if e.lower() == name.lower():
            return os.path.join(folder, e)
    raise SystemExit(f'not found: {folder}/{name}')


def register(mods, name, base):
    """Expansions/<name>.trk + Audio/tracks/<name>.xml (copy of the base track's sound list)."""
    os.makedirs(os.path.join(mods, 'Expansions'), exist_ok=True)
    with open(os.path.join(mods, 'Expansions', name + '.trk'), 'w', newline='\n') as f:
        f.write(f'# track expansion {name} (scripts/trackpack)\nbase {base}\n')
    adir = os.path.join(mods, 'Audio', 'tracks')
    os.makedirs(adir, exist_ok=True)
    shutil.copyfile(find_ci(os.path.join(FILES, 'Audio', 'tracks'), base + '.xml'), os.path.join(adir, name + '.xml'))


def set_slot(mods, slot, name):
    """Point course-select slot `slot` at registry name `name` (SetupInGameData k1). Returns the old name.
    Rebuilds <mods>/FrontEnd/FrontEndScripts.sbn from the ROM's scripts."""
    return set_slots(mods, {slot: name})[slot]


def set_slots(mods, replacements):
    """Write several course-select overrides in one pass from the ROM table."""
    tmp = os.path.join(mods, '.xp_pack_tmp')
    os.makedirs(tmp, exist_ok=True)
    smos = [sys.executable, '-I', os.path.join(ROOT, 'scripts', 'ui', 'smos.py')]
    subprocess.run(smos + ['dis', 'SetupInGameData', '--out', tmp], check=True, stdout=subprocess.DEVNULL)
    lst = os.path.join(tmp, 'SetupInGameData.txt')
    text = open(lst, encoding='utf-8').read()
    m = re.search(r'^\.const k1 = (.*)$', text, re.M)
    table = ast.literal_eval(m.group(1))
    old = {slot: table[slot][0] for slot in replacements}
    for slot, name in replacements.items():
        table[slot][0] = name
    text = text[:m.start(1)] + json.dumps(table) + text[m.end(1):]
    open(lst, 'w', encoding='utf-8').write(text)
    os.makedirs(os.path.join(mods, 'FrontEnd'), exist_ok=True)
    subprocess.run(smos + ['pack', lst, '--out', os.path.join(mods, 'FrontEnd', 'FrontEndScripts.sbn')],
                   check=True, stdout=subprocess.DEVNULL)
    shutil.rmtree(tmp)
    return old


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('mods')
    ap.add_argument('name')
    ap.add_argument('--base', required=True)
    ap.add_argument('--own', default='')
    ap.add_argument('--slot', type=int)
    a = ap.parse_args()
    if not (1 <= len(a.name) <= 19) or not re.fullmatch(r'[A-Za-z0-9_]+', a.name):
        raise SystemExit('name: 1-19 characters of A-Z a-z 0-9 _')

    base_dir = find_ci(os.path.join(FILES, 'Tracks'), a.base)
    pkg = open(os.path.join(base_dir, 'Track.pkg'), 'rb').read().decode('latin1')
    own = {s for s in a.own.split(',') if s}
    tdir = os.path.join(a.mods, 'Tracks', a.name)
    os.makedirs(tdir, exist_ok=True)
    lines = []
    for ln in pkg.splitlines(keepends=True):
        body = ln.rstrip('\r\n')
        if '\t' in body:
            key, path = body.split('\t', 1)
            short = path.rsplit('/', 1)[-1]
            if short in own:
                src = find_ci(base_dir, short)
                shutil.copyfile(src, os.path.join(tdir, short))
                own.discard(short)
                ln = f'{key}\tTracks/{a.name}/{short}' + ln[len(body):]
        lines.append(ln)
    if own:
        raise SystemExit(f'not in the package: {sorted(own)}')
    open(os.path.join(tdir, 'Track.pkg'), 'wb').write(''.join(lines).encode('latin1'))

    register(a.mods, a.name, a.base)
    if a.slot is not None:
        print(f'slot {a.slot}: {set_slot(a.mods, a.slot, a.name)} -> {a.name}')
    print(f'{a.name}: base {a.base}, own files: {a.own or "none"} -> {a.mods}')


if __name__ == '__main__':
    main()
