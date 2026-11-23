# Draws sample corner pairs from nc_facevariety.py (two faces meeting at one building corner) as elevations: every kit
# piece is a box in its mesh's colour (same mesh, same colour on both faces), dressing as dots (blue AC, magenta sign,
# yellow light, grey pipes and cables, green decal, orange small shop). Argument: the data folder, then how many
# pairs (default 6). Writes nc_facevariety_pairs.png there.
import colorsys
import hashlib
import json
import os
import sys

from PIL import Image, ImageDraw, ImageFont

os.chdir(sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__)))
data = json.load(open('nc_facevariety.json'))
S = 6.0                 # pixels per metre
PAD = 18
font = ImageFont.load_default(size=13)


def colour(mesh):
    h = int(hashlib.md5(mesh.encode()).hexdigest()[:8], 16)
    r, g, b = colorsys.hsv_to_rgb((h % 360) / 360.0, 0.45 + (h >> 9) % 40 / 100.0, 0.70 + (h >> 17) % 25 / 100.0)
    return int(r * 255), int(g * 255), int(b * 255)


DRESS = {'ac': (40, 110, 255), 'sign': (255, 40, 200), 'light': (255, 220, 0), 'utility': (90, 90, 90), 'decal': (0, 200, 120), 'small_shops': (255, 120, 0)}


def draw_face(d, im, ox, oy, H):
    dr = ImageDraw.Draw(im)
    pieces = sorted(d['pieces'], key=lambda p: -(p[3] - p[2]) * (p[5] - p[4]))
    for mesh, kind, a0, a1, z0, z1, off in pieces:
        if z1 < -100 or z0 > d['h'] + 200 or a1 < -100 or a0 > d['len'] + 100:
            continue
        x0, x1 = ox + a0 / 100 * S, ox + a1 / 100 * S
        y0, y1 = oy + (H - z1 / 100) * S, oy + (H - z0 / 100) * S
        dr.rectangle([x0, y0, max(x0 + 1, x1), max(y0 + 1, y1)], fill=colour(mesh), outline=(30, 30, 30))
    for kind, s, z in d['dress']:
        c = DRESS.get(kind)
        if c is None:
            continue
        x, y = ox + s / 100 * S, oy + (H - z / 100) * S
        dr.ellipse([x - 3, y - 3, x + 3, y + 3], fill=c, outline=(255, 255, 255))


def coverage(d):
    area = sum((p[3] - p[2]) * (p[5] - p[4]) for p in d['pieces'] if p[1] in ('wall', 'window', 'door'))
    return area / max(1.0, d['len'] * d['h'])


samples = [s for s in data['samples'] if coverage(s['a']) > 0.75 and coverage(s['b']) > 0.75 and s['a']['meshes'] >= 6 and s['b']['meshes'] >= 6]
samples = samples[:int(sys.argv[2]) if len(sys.argv) > 2 else 6]
cols = 2
tiles = []
for s in samples:
    a, b = s['a'], s['b']
    if not a['front'] and b['front']:
        a, b = b, a
    H = max(a['h'], b['h']) / 100 + 2
    w = max(440, int((a['len'] + b['len']) / 100 * S + 3 * PAD))
    h = int(H * S + 2 * PAD + 18)
    im = Image.new('RGB', (w, h), (245, 245, 240))
    draw_face(a, im, PAD, PAD, H)
    draw_face(b, im, 2 * PAD + a['len'] / 100 * S, PAD, H)
    dr = ImageDraw.Draw(im)
    sa = {p[0] for p in a['pieces']}
    sb = {p[0] for p in b['pieces']}
    j = len(sa & sb) / max(1, len(sa | sb))
    short = lambda k: k.split('/')[-1].replace('_building', '')
    dr.text((PAD, h - PAD - 4), '%s: %d meshes   |   %s: %d meshes   |   shared %d%%' % (short(a['kit']), len(sa), short(b['kit']), len(sb), round(j * 100)), fill=(0, 0, 0), font=font)
    tiles.append(im)
rows = (len(tiles) + cols - 1) // cols
colw = [max(t.width for t in tiles[c::cols]) for c in range(cols)]
rowh = [max(t.height for t in tiles[r * cols:(r + 1) * cols]) for r in range(rows)]
sheet = Image.new('RGB', (sum(colw) + 10 * (cols + 1), sum(rowh) + 10 * (rows + 1)), (255, 255, 255))
y = 10
for r in range(rows):
    x = 10
    for c in range(cols):
        k = r * cols + c
        if k < len(tiles):
            sheet.paste(tiles[k], (x, y))
        x += colw[c] + 10
    y += rowh[r] + 10
sheet.save('nc_facevariety_pairs.png')
print(sheet.size)
