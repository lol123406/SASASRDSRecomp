"""Build the port's front-end (menu) mod: FrontEnd/FrontEndScripts.sbn (+ Siff scene edits).

The repository holds no game code: original screens are disassembled from the ROM's file at build
time and changed by the text patches in scripts/ui/fe/patches.py; new screens are smosc sources
(scripts/ui/fe/*.smc). Output = a mod-folder tree (runtime mod loader, docs/SIFF_UI_FORMAT.md).

Usage (repo root):
  .venv\\Scripts\\python.exe -I scripts\\ui\\build_fe.py --out <mods dir> [--work build\\fe_mod]

The port's own menus are built in: --out build/portdata (scripts/build_android.py does this and packs
it into the APK; the host loads build/portdata in a visible window). The same output works as a
player mod folder, so these sources double as the worked example for menu modding.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, 'fe'))
import smos  # noqa: E402
import patches  # noqa: E402


def run(args):
    print('>', ' '.join(args))
    subprocess.check_call([sys.executable, '-I'] + args, cwd=ROOT)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--out', required=True, help='mod folder (gets FrontEnd/... and Resource/...)')
    ap.add_argument('--work', default=os.path.join(ROOT, 'build', 'fe_mod'))
    a = ap.parse_args()
    lst = os.path.join(a.work, 'smos')
    os.makedirs(lst, exist_ok=True)
    for f in os.listdir(lst):
        if f.endswith('.txt'):
            os.remove(os.path.join(lst, f))
    # 1. original screens + patches
    names, natives = smos.load_names(), smos.load_natives()
    data, pk, mods = smos.load_all()
    by = {m.name: m for m in mods}
    for mod_name, edits in patches.SMOS.items():
        text = smos.disasm_text(by[mod_name], names, natives)
        for old, new in edits:
            if text.count(old) != 1:
                sys.exit('patch %s: %r found %d times' % (mod_name, old, text.count(old)))
            text = text.replace(old, new)
        open(os.path.join(lst, mod_name + '.txt'), 'w', encoding='utf-8').write(text)
        print('patched', mod_name, '(%d edits)' % len(edits))
    # 2. new screens
    srcs = sorted(os.path.join(HERE, 'fe', f) for f in os.listdir(os.path.join(HERE, 'fe')) if f.endswith('.smc'))
    run([os.path.join(HERE, 'smosc.py')] + srcs + ['--out', lst])
    # 3. package
    run([os.path.join(HERE, 'smos.py'), 'pack', lst, '--strip-debug', '--out', os.path.join(a.out, 'FrontEnd', 'FrontEndScripts.sbn')])
    # 4. Siff text edits (string tables of the scenes, every language)
    if patches.SIFF_TEXT:
        import siff_text
        siff_text.apply(patches.SIFF_TEXT, a.out, os.path.join(a.work, 'siff'))
    # 4b. Siff object moves (scene layout fixes)
    if getattr(patches, 'SIFF_MOVE', None):
        import siff_move
        siff_move.apply(patches.SIFF_MOVE, a.out)
    # 5. GP cup select grid: cup icons + the GP_CUPS_BOT scene in MenuScreen (fe/gp_grid.py)
    sys.path.insert(0, os.path.join(HERE, 'fe'))
    import gp_grid
    gp_grid.apply(a.out, os.path.join(a.work, 'siff'))


if __name__ == '__main__':
    main()
