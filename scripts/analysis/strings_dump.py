"""Minimal `strings` replacement: print printable ASCII runs (offset, text)."""
import re, sys
data = open(sys.argv[1], 'rb').read()
n = int(sys.argv[2]) if len(sys.argv) > 2 else 5
for m in re.finditer(rb'[\x20-\x7e]{%d,}' % n, data):
    print(f'{m.start():08x} {m.group().decode()}')
