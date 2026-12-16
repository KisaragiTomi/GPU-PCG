# Connections between Night City buildings (Docs/NightCity_Buildings_Plan.md section 6.1): finds facing faces (parallel
# planes 2-40 m apart, overlapping >= 3 m along and >= 4 m in height; faces as in nc_data.py), then counts the
# catwalk, pipe, cable, bridge and fire-escape pieces in the gap between them - crossing (more than 1.5 m from both
# walls) or along a wall - with their height above the lower face's bottom. Pieces of one kind within 3 m along and
# 3 m in height are one connection. Argument: the data folder (nc_catalog.csv, nc_instances.csv, nc_chunks.csv,
# nc_rank.json, nc_mesh_bounds.json), else this script's folder. Prints and writes nc_links.json.
import collections
import json
import math
import os
import sys

import nc_data

HERE = os.path.dirname(os.path.abspath(__file__))
os.chdir(sys.argv[1] if len(sys.argv) > 1 else HERE)

# The kit's faces (nc_data.py, shared with nc_facevariety.py).
data = nc_data.load()
BS, cat, F = nc_data.BS, data.cat, data.F

# ---- Connections between facing faces ----
# Facing pairs: two faces on parallel planes (same or opposite 5 deg direction), 2-40 m apart, overlapping >= 3 m along
# and >= 4 m in height. The gap between them is a box; connection pieces in it are counted as crossing (more than
# 1.5 m from both walls) or along a wall (within 1.5 m of one), at their height above the lower face bottom.
def plane_line(f):
    t = math.radians(f['yq'] * 5.0)
    return (math.cos(t), math.sin(t)), (-math.sin(t), math.cos(t))


for f in F:
    f['u'], f['n'] = plane_line(f)

byq = collections.defaultdict(list)
for fi, f in enumerate(F):
    byq[f['yq'] % 36].append(fi)
pairs = []
for yq, ids in byq.items():
    # Bucket by plane value in the canonical direction (yq % 36) so opposite-facing faces compare on one axis.
    t = math.radians(yq * 5.0)
    nx, ny = -math.sin(t), math.cos(t)
    ux, uy = math.cos(t), math.sin(t)
    rows = []
    for fi in ids:
        f = F[fi]
        sgn = 1.0 if f['yq'] == yq else -1.0
        p = f['plane'] * sgn
        a0, a1 = (f['a0'], f['a1']) if sgn > 0 else (-f['a1'], -f['a0'])
        rows.append((p, a0, a1, fi))
    rows.sort()
    for i in range(len(rows)):
        p, a0, a1, fi = rows[i]
        best = None
        for j in range(i + 1, len(rows)):
            q, b0, b1, gi = rows[j]
            if q - p > 4000:
                break
            if q - p < 200:
                continue
            ov = min(a1, b1) - max(a0, b0)
            zo = min(F[fi]['z1'], F[gi]['z1']) - max(F[fi]['z0'], F[gi]['z0'])
            if ov >= 300 and zo >= 400:
                best = (q - p, gi, max(a0, b0), min(a1, b1))
                break       # the nearest facing face across the gap only
        if best:
            pairs.append((fi, best[1], p, p + best[0], best[2], best[3], yq))
print('facing pairs', len(pairs))

# Connection pieces.
def link_kind(d):
    if 'pedestrian_bridge' in d:
        return 'bridge'
    if 'fire_escape' in d:
        return 'fire_escape'
    if BS + 'catwalk' + BS in d:
        return 'catwalk'
    if 'cable_spline' in d:
        return 'cable_span'
    if 'public_utility' + BS + 'cable' in d or 'military_cables' in d or 'cable_bundle' in d:
        return 'cable_run'
    if 'industrial' + BS + 'pipes' in d or 'industrial_pipe_structure' in d:
        return 'pipe'
    return None


lk = {a: link_kind(d) for a, d in cat.items() if d and link_kind(d)}
links = []
for fname in ('nc_instances.csv', 'nc_chunks.csv'):
    with open(fname, encoding='utf-8') as f:
        next(f)
        for line in f:
            a = line[:19]
            if a in lk:
                p = line.split(',', 6)
                links.append((lk[a], float(p[2]), float(p[3]), float(p[4])))
print('link pieces', len(links), collections.Counter(l[0] for l in links))

lgrid = collections.defaultdict(list)
for li, (k, x, y, z) in enumerate(links):
    lgrid[(int(x // 2000), int(y // 2000))].append(li)

KINDS = ('bridge', 'fire_escape', 'catwalk', 'cable_span', 'cable_run', 'pipe')
band_of = lambda s: '2-6m' if s < 600 else ('6-12m' if s < 1200 else ('12-20m' if s < 2000 else '20-40m'))
stat = collections.defaultdict(lambda: {'pairs': 0, 'len_m': 0.0, 'cross': collections.Counter(), 'cross_pairs': collections.Counter(), 'wall': collections.Counter(), 'h': collections.defaultdict(list), 'conn': collections.Counter()})
for fi, gi, p, q, s0, s1, yq in pairs:
    sep = q - p
    st = stat[band_of(sep)]
    st['pairs'] += 1
    st['len_m'] += (s1 - s0) / 100.0
    t = math.radians(yq * 5.0)
    ux, uy = math.cos(t), math.sin(t)
    nx, ny = -math.sin(t), math.cos(t)
    zb = max(F[fi]['z0'], F[gi]['z0'])
    zt = min(F[fi]['z1'], F[gi]['z1'])
    # Grid cells covering the gap box.
    corners = [(ux * s + nx * pl, uy * s + ny * pl) for s in (s0, s1) for pl in (p, q)]
    gx0 = int(min(c[0] for c in corners) // 2000)
    gx1 = int(max(c[0] for c in corners) // 2000)
    gy0 = int(min(c[1] for c in corners) // 2000)
    gy1 = int(max(c[1] for c in corners) // 2000)
    seen = set()
    crossing = []
    for gx in range(gx0, gx1 + 1):
        for gy in range(gy0, gy1 + 1):
            for li in lgrid.get((gx, gy), ()):
                k, x, y, z = links[li]
                pl = x * nx + y * ny
                s = x * ux + y * uy
                if pl < p - 50 or pl > q + 50 or s < s0 or s > s1 or z < zb + 250 or z > zt + 200:
                    continue
                if min(pl - p, q - pl) > 150:
                    st['cross'][k] += 1
                    seen.add(k)
                    crossing.append((k, s, z))
                    st['h'][k].append((z - zb) / 100.0)
                else:
                    st['wall'][k] += 1
    for k in seen:
        st['cross_pairs'][k] += 1
    if seen:
        st['cross_pairs']['any'] += 1
    # Connections: crossing pieces of one kind within 3 m along and 3 m in height are one connection.
    groups = []
    for k, s, z in sorted(crossing, key=lambda c: (c[0], c[1])):
        for g in groups:
            if g[0] == k and abs(g[1] - s) < 300 and abs(g[2] - z) < 300:
                break
        else:
            groups.append((k, s, z))
    for k, s, z in groups:
        st['conn'][k] += 1
        st['conn']['any'] += 1


def pct(v, q):
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))] if v else 0


out = {}
for band in ('2-6m', '6-12m', '12-20m', '20-40m'):
    st = stat[band]
    if not st['pairs']:
        continue
    out[band] = {'pairs': st['pairs'], 'overlap_m': round(st['len_m']),
                 'pairs_with_crossing': {k: round(st['cross_pairs'][k] / st['pairs'], 3) for k in KINDS},
                 'crossing_per_100m': {k: round(st['cross'][k] / st['len_m'] * 100.0, 2) for k in KINDS},
                 'any_crossing_pairs': round(st['cross_pairs']['any'] / st['pairs'], 3),
                 'connections_per_100m': {k: round(st['conn'][k] / st['len_m'] * 100.0, 2) for k in KINDS + ('any',)},
                 'along_wall_per_100m': {k: round(st['wall'][k] / st['len_m'] * 100.0, 2) for k in KINDS},
                 'crossing_height_m_p25_50_75': {k: [round(pct(st['h'][k], q), 1) for q in (0.25, 0.5, 0.75)] for k in KINDS if st['h'][k]}}
print(json.dumps(out, indent=1))
json.dump(out, open('nc_links.json', 'w'), indent=1)
