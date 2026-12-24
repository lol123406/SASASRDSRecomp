"""Packs a mod folder into one zip that the game reads from its mods folder (runtime/src/modzip.c).

zip_pack.py build/mkds_packs/mkds "build/mkds_packs/Mario Kart DS.zip"

The game's own files are mostly compressed already: only what shrinks by a third is, so the start stays quick. Same input, same zip."""
import sys
import zipfile
import zlib
from pathlib import Path


def pack(folder, out):
    files = sorted(p for p in folder.rglob('*') if p.is_file())
    part = out.with_suffix('.part')
    with zipfile.ZipFile(part, 'w') as z:
        for p in files:
            data = p.read_bytes()
            info = zipfile.ZipInfo(p.relative_to(folder).as_posix())        # 1980-01-01
            info.compress_type = zipfile.ZIP_DEFLATED if len(zlib.compress(data)) < len(data) * 0.67 else zipfile.ZIP_STORED
            z.writestr(info, data)
    part.replace(out)
    print(f'{out}: {len(files)} files, {out.stat().st_size / 1e6:.1f} MB')


if __name__ == '__main__':
    pack(Path(sys.argv[1]), Path(sys.argv[2]))
