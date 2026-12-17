"""Contact sheet of GL composite dumps (frame_N_gl.bmp): glsheet.py <out.png> <dir> [cols] [tile_w]."""
import glob, os, sys
from PIL import Image, ImageDraw
out, d = sys.argv[1], sys.argv[2]
cols = int(sys.argv[3]) if len(sys.argv) > 3 else 2
tw = int(sys.argv[4]) if len(sys.argv) > 4 else 640
fs = sorted(glob.glob(os.path.join(d, "*_gl.bmp")))
if not fs: sys.exit("no *_gl.bmp in " + d)
w0, h0 = Image.open(fs[0]).size
th = tw * h0 // w0
rows = (len(fs) + cols - 1) // cols
sheet = Image.new("RGB", (tw * cols, th * rows), (40, 0, 40))
dr = ImageDraw.Draw(sheet)
for i, f in enumerate(fs):
    x, y = (i % cols) * tw, (i // cols) * th
    sheet.paste(Image.open(f).convert("RGB").resize((tw, th), Image.BILINEAR), (x, y))
    dr.rectangle([x, y, x + 46, y + 11], fill=(0, 0, 0))
    dr.text((x + 2, y), os.path.basename(f)[6:12], fill=(255, 255, 0))
sheet.save(out)
print(f"{len(fs)} frames -> {out}")
