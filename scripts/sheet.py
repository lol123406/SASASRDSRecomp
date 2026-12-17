"""Contact sheet of host frame dumps: sheet.py <out.png> [dir] [cols] [scale]. Each tile is labelled with its frame number."""
import glob, os, sys
from PIL import Image, ImageDraw
out = sys.argv[1]
d = sys.argv[2] if len(sys.argv) > 2 else "build/frames"
cols = int(sys.argv[3]) if len(sys.argv) > 3 else 8
scale = float(sys.argv[4]) if len(sys.argv) > 4 else 1.0
fs = sorted(glob.glob(os.path.join(d, "*.bmp")))
W, H = int(256 * scale), int(384 * scale)
rows = max(1, (len(fs) + cols - 1) // cols)
sheet = Image.new("RGB", (W * cols, H * rows), (40, 0, 40))
dr = ImageDraw.Draw(sheet)
for i, f in enumerate(fs):
    im = Image.open(f).convert("RGB").resize((W, H))
    x, y = (i % cols) * W, (i // cols) * H
    sheet.paste(im, (x, y))
    dr.rectangle([x, y, x + 46, y + 11], fill=(0, 0, 0))
    dr.text((x + 2, y), os.path.basename(f)[6:12], fill=(255, 255, 0))
sheet.save(out)
print(f"{len(fs)} frames -> {out}")
