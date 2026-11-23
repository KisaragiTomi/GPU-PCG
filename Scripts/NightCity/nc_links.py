# Connections between Night City buildings (Docs/NightCity_Buildings_Plan.md section 6.1): finds facing faces (parallel
# planes 2-40 m apart, overlapping >= 3 m along and >= 4 m in height; faces as in nc_facevariety.py), then counts the
# catwalk, pipe, cable, bridge and fire-escape pieces in the gap between them - crossing (more than 1.5 m from both
# walls) or along a wall - with their height above the lower face's bottom. Pieces of one kind within 3 m along and
# 3 m in height are one connection. Argument: the data folder (nc_catalog.csv, nc_instances.csv, nc_chunks.csv,
# nc_rank.json, nc_mesh_bounds.json), else this script's folder. Prints and writes nc_links.json.
import collections
import csv
import json
import math
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
os.chdir(sys.argv[1] if len(sys.argv) > 1 else HERE)
BS = chr(92)
random.seed(7)

bounds = json.load(open('nc_mesh_bounds.json'))
rank = json.load(open('nc_rank.json', encoding='utf-8'))
info = {r['asset']: r for r in rank['all'] if 'megabuilding' not in r['kit'] and 'bridge' not in r['name']}
cat = {}
with open('nc_catalog.csv', encoding='utf-8') as f:
    rd = csv.reader(f)
    next(rd)
    for row in rd:
        cat[row[0]] = row[2].lower()


def dressing(depot):
    """Category of a non-kit mesh that can sit on a facade, or None."""
    if not depot:
        return None
    p = depot.split(BS)
    if len(p) < 4 or p[0] not in ('base', 'ep1') or p[1] not in ('environment', 'worlds'):
        return None
    if p[1] == 'worlds':
        return 'unique'
    if p[2] == 'architecture':
        if p[3] == 'common' and len(p) > 4 and p[4] in ('int', 'catwalk', 'pier', 'crane', 'electric_tower', 'overpass_highway', 'retaining_wall', 'riverbank', 'sewer_pipe', 'tank_industrial', 'station_metro', 'construction_site'):
            return None
        if 'interior' in depot or p[-1].startswith('int_'):
            return None
        return 'arch:' + (p[4] if p[3] == 'common' and len(p) > 5 else p[3])
    if p[2] != 'decoration' or len(p) < 5:
        return None
    sub = p[4] if len(p) > 5 else ''
    top = p[3]
    if top == 'electronics' and sub == 'attachments':
        return 'ac' if 'airconditioner' in depot else 'utility'
    if top == 'advertising':
        return 'sign'
    if top == 'lighting':
        return 'light'
    if top == 'decals':
        return 'decal'
    if (top == 'public_utility' and sub in ('cable', 'vents')) or (top == 'industrial' and sub == 'pipes'):
        return 'utility'
    if top in ('windows', 'small_shops'):
        return top
    return None


CELL_ROLES = ('wall', 'window', 'door')
cells_assets = {a for a, r in info.items() if r['role'] in CELL_ROLES and a in bounds}
kit_assets = set(info)
dress = {}
for a, d in cat.items():
    if a in kit_assets:
        continue
    c = dressing(d)
    if c:
        dress[a] = c
print('cell meshes', len(cells_assets), 'kit meshes', len(kit_assets), 'dressing meshes', len(dress))

cells = []      # (asset, yq, along0, along1, plane, z0, z1)
others = []     # (asset, x, y, z) kit pieces that are not cells, and dressing
for fname in ('nc_instances.csv', 'nc_chunks.csv'):
    with open(fname, encoding='utf-8') as f:
        next(f)
        for line in f:
            a = line[:19]
            if a in cells_assets:
                p = line.rstrip().split(',')
                x, y, z, yaw, sx, sy, sz = (float(v) for v in p[2:9])
                b = bounds[a]
                w = (b[3] - b[0]) * abs(sx)
                h = (b[5] - b[2]) * abs(sz)
                if w < 90 or h < 150:
                    others.append((a, x, y, z, yaw, sx, sy, sz))
                    continue
                yq = int(round(yaw / 5.0)) % 72
                t = math.radians(yq * 5.0)
                ux, uy = math.cos(t), math.sin(t)
                nx, ny = -uy, ux
                s0 = x * ux + y * uy + b[0] * sx
                s1 = x * ux + y * uy + b[3] * sx
                cells.append((a, yq, min(s0, s1), max(s0, s1), x * nx + y * ny, z + b[2] * sz, z + b[5] * sz))
            elif a in kit_assets:
                p = line.rstrip().split(',')
                others.append((a,) + tuple(float(v) for v in p[2:9]))
            elif a in dress:
                p = line.split(',', 6)
                others.append((a, float(p[2]), float(p[3]), float(p[4]), 0.0, 1.0, 1.0, 1.0))
print('cells', len(cells), 'others', len(others))

# Runs along each (direction, 1 m plane bucket), then merge runs in neighbouring plane buckets that overlap along.
lines = collections.defaultdict(list)
for i, c in enumerate(cells):
    lines[(c[1], int(math.floor(c[4] / 100.0)))].append(i)
run_of = [0] * len(cells)
runs = []           # (key, a0, a1, [cell ids])
for key, ids in lines.items():
    ids.sort(key=lambda i: cells[i][2])
    cur = None
    for i in ids:
        c = cells[i]
        if cur is not None and c[2] <= cur[2] + 100.0:
            cur[2] = max(cur[2], c[3])
            cur[3].append(i)
        else:
            cur = [key, c[2], c[3], [i]]
            runs.append(cur)
        run_of[i] = len(runs) - 1
parent = list(range(len(runs)))


def find(i):
    while parent[i] != i:
        parent[i] = parent[parent[i]]
        i = parent[i]
    return i


by_key = collections.defaultdict(list)
for r, run in enumerate(runs):
    by_key[run[0]].append(r)
for (yq, pb), rs in by_key.items():
    nb = by_key.get((yq, pb + 1), [])
    for r in rs:
        for q in nb:
            if runs[q][1] <= runs[r][2] + 100.0 and runs[r][1] <= runs[q][2] + 100.0:
                ra, rb = find(r), find(q)
                if ra != rb:
                    parent[ra] = rb

faces = collections.defaultdict(list)
for r, run in enumerate(runs):
    faces[find(r)].extend(run[3])

F = []
for fid, ids in faces.items():
    cs = [cells[i] for i in ids]
    a0 = min(c[2] for c in cs)
    a1 = max(c[3] for c in cs)
    z0 = min(c[5] for c in cs)
    z1 = max(c[6] for c in cs)
    if a1 - a0 < 600 or z1 - z0 < 800 or len(cs) < 6:
        continue
    yq = cs[0][1]
    plane = sum(c[4] for c in cs) / len(cs)
    F.append({'yq': yq, 'a0': a0, 'a1': a1, 'z0': z0, 'z1': z1, 'plane': plane, 'cells': ids,
              'mesh': collections.Counter(c[0] for c in cs), 'extra': collections.Counter(), 'dress': collections.Counter(),
              'dress_mesh': set()})
print('faces', len(F))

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
