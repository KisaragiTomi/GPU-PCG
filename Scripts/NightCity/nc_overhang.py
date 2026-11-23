# How far Night City's buildings reach out over the sidewalk and the road (originally NightCity_BuildingKit.md section 12; Docs/NightCity_Buildings_Plan.md has what is left to do).
# Kerb pieces (street_a_curb_*, street_curb_commercial_*) mark the kerb. For each kerb point the nearest ground-floor
# wall cell (wall / window / door spanning the ground floor, 0.8-12 m away, the point in front of its span) is the
# building line; the strip from it through the kerb point into the road, 2 m wide, is the street section. Everything
# whose bottom is 2.5-60 m above the kerb and that crosses the strip covers it overhead: building kit pieces as boxes
# from nc_mesh_bounds.json, signs / awnings / lanterns / links / cables as boxes of their nc_sizes.csv extent around
# their pivot (approximate). The far ground-floor wall across the road, parallel within 15 degrees, gives the street
# width building to building. The building's reach: its pieces chained outward from the building line (gaps under
# 3 m), cut at the middle of the street.
# Argument: the data folder (nc_catalog.csv, nc_instances.csv, nc_chunks.csv, nc_rank.json, nc_mesh_bounds.json,
# nc_sizes.csv). Writes nc_overhang.json (numbers), nc_overhang_all.json (every kerb point) and
# nc_overhang_samples.json (the first 1200 with their sections) for nc_overhang_draw.py.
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
random.seed(11)

bounds = json.load(open('nc_mesh_bounds.json'))
rank = json.load(open('nc_rank.json', encoding='utf-8'))
info = {r['asset']: r for r in rank['all']}
cat = {}
with open('nc_catalog.csv', encoding='utf-8') as f:
    rd = csv.reader(f)
    next(rd)
    for row in rd:
        cat[row[0]] = row[2].lower()
sizes = {}
with open('nc_sizes.csv', encoding='utf-8') as f:
    for r in csv.DictReader(f):
        try:
            sizes[r['asset']] = (float(r['sx']), float(r['sy']), float(r['sz']))
        except ValueError:
            pass

PROPS = [
    ('aircon', (), ('aircon', 'air_con', 'airconditioner', 'air_conditioner', 'ac_unit', 'hvac')),
    ('sign', ('advertising' + BS,), ('neon', 'billboard', 'sign_', '_sign', 'signage', 'holo_ad', 'advert')),
    ('awning', (), ('awning', 'canopy')),
    ('lantern', ('misc' + BS + 'hanging',), ('lantern',)),
]


def kind_of(a):
    """Overhead kind of a mesh, whether it has a real box, and whether it is a ground-floor wall cell."""
    r = info.get(a)
    if r is not None and a in bounds:
        if 'bridge' in r['name']:
            return 'link', True
        role = r['role']
        if role == 'balcony':
            return 'balcony', True
        if role == 'canopy':
            return 'canopy', True
        return 'mass', True
    d = cat.get(a, '')
    if not d or a not in sizes:
        return None, False
    leaf = d.split(BS)[-1]
    if 'pedestrian_bridge' in d or 'fire_escape' in d or BS + 'catwalk' + BS in d:
        return 'link', False
    if 'cable_spline' in d or 'military_cables' in d or 'cable_bundle' in d or (BS + 'public_utility' + BS + 'cable' + BS) in d:
        return 'cable', False
    if '/interior' in d or BS + 'int_' in d or 'quest' in d:
        return None, False
    if BS + 'decoration' + BS not in d and BS + 'architecture' + BS not in d:
        return None, False
    for k, folders, names in PROPS:
        if any(fo in d for fo in folders) or any(n in leaf for n in names):
            return k, False
    return None, False


KERB = set()
for a, d in cat.items():
    leaf = d.split(BS)[-1]
    if leaf.startswith('street_a_curb') or leaf.startswith('street_curb_'):
        KERB.add(a)
KIND = {}
for a in set(cat) | set(info):
    k, real = kind_of(a)
    if k:
        KIND[a] = (k, real)
print('kerb meshes', len(KERB), 'overhead meshes', len(KIND), collections.Counter(v[0] for v in KIND.values()))

# Pass 1: kerb points, one per 3 m.
kerb = {}
for fname in ('nc_instances.csv', 'nc_chunks.csv'):
    with open(fname, encoding='utf-8') as f:
        next(f)
        for line in f:
            if line[:19] in KERB:
                p = line.split(',', 6)
                x, y, z = float(p[2]), float(p[3]), float(p[4])
                key = (int(x // 300), int(y // 300))
                if key not in kerb:
                    kerb[key] = (x, y, z)
kerb = list(kerb.values())
n_kerb_all = len(kerb)
random.shuffle(kerb)
kerb = kerb[:int(os.environ.get('NC_OVERHANG_SAMPLES', '100000'))]
print('kerb points', n_kerb_all, 'sampled', len(kerb))
BIG = 2000.0
interest = {}
for x, y, z in kerb:
    for gx in range(int(x // BIG) - 2, int(x // BIG) + 3):
        for gy in range(int(y // BIG) - 2, int(y // BIG) + 3):
            lo, hi = interest.get((gx, gy), (1e9, -1e9))
            interest[(gx, gy)] = (min(lo, z - 400), max(hi, z + 6000))

# Pass 2: pieces near the kerbs. Each: centre, axis a (unit), half sizes along a and its normal, z0, z1, kind, cell.
G = 400.0
grid = collections.defaultdict(list)
P = []
n_cells = 0
for fname in ('nc_instances.csv', 'nc_chunks.csv'):
    with open(fname, encoding='utf-8') as f:
        next(f)
        for line in f:
            a = line[:19]
            kr = KIND.get(a)
            if kr is None:
                continue
            p = line.rstrip().split(',')
            x, y = float(p[2]), float(p[3])
            zr = interest.get((int(x // BIG), int(y // BIG)))
            if zr is None:
                continue
            z, yaw, sx, sy, sz = (float(v) for v in p[4:9])
            k, real = kr
            c, s = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
            if real:
                b = bounds[a]
                lcx, lcy = (b[0] + b[3]) * 0.5 * sx, (b[1] + b[4]) * 0.5 * sy
                hx, hy = (b[3] - b[0]) * 0.5 * abs(sx), (b[4] - b[1]) * 0.5 * abs(sy)
                z0, z1 = sorted((z + b[2] * sz, z + b[5] * sz))
            else:
                e = sizes[a]
                lcx = lcy = 0.0
                hx, hy = e[0] * 0.5 * abs(sx), e[1] * 0.5 * abs(sy)
                z0, z1 = sorted((z, z + e[2] * sz))
            if z1 < zr[0] or z0 > zr[1]:
                continue
            cx, cy = x + lcx * c - lcy * s, y + lcx * s + lcy * c
            if hx >= hy:
                ax, ay, L, T = c, s, hx, hy
            else:
                ax, ay, L, T = -s, c, hy, hx
            role = info[a]['role'] if a in info else ''
            cell = real and role in ('wall', 'window', 'door') and L >= 45 and z1 - z0 >= 150 and T <= 75
            if L > 3000:
                continue
            n_cells += cell
            i = len(P)
            P.append((cx, cy, ax, ay, L, T, z0, z1, k, cell, role))
            ex, ey = L * abs(ax) + T * abs(ay), L * abs(ay) + T * abs(ax)
            for gx in range(int((cx - ex) // G), int((cx + ex) // G) + 1):
                for gy in range(int((cy - ey) // G), int((cy + ey) // G) + 1):
                    grid[(gx, gy)].append(i)
print('pieces', len(P), 'wall cells', n_cells, collections.Counter(q[8] for q in P))


def near(x, y, r):
    out = set()
    for gx in range(int((x - r) // G), int((x + r) // G) + 1):
        for gy in range(int((y - r) // G), int((y + r) // G) + 1):
            out.update(grid.get((gx, gy), ()))
    return out


def ground_cells(ids, kz):
    for i in ids:
        q = P[i]
        if q[9] and kz - 250 <= q[6] <= kz + 150 and q[7] >= kz + 200:
            yield q


KINDS = ('mass', 'balcony', 'canopy', 'sign', 'awning', 'aircon', 'lantern', 'link', 'cable')
BUILDING = ('mass', 'balcony', 'canopy')
samples = []
for kx, ky, kz in kerb:
    best = None
    for q in ground_cells(near(kx, ky, 1250), kz):
        cx, cy, ax, ay, L = q[0], q[1], q[2], q[3], q[4]
        dx, dy = kx - cx, ky - cy
        da = dx * ax + dy * ay
        dn = -dx * ay + dy * ax
        if abs(da) > L + 100 or not 80 <= abs(dn) <= 1200:
            continue
        if best is None or abs(dn) < best[0]:
            best = (abs(dn), q, dn)
    if best is None:
        continue
    s_w, q, dn = best
    nx, ny = -q[3], q[2]                     # the wall's normal
    sg = 1.0 if dn > 0 else -1.0             # kerb on the +normal side: the road is further along +normal
    ex, ey = nx * sg, ny * sg                # from the building line towards the road
    ux, uy = -ey, ex
    fx, fy = kx - ex * s_w, ky - ey * s_w    # foot of the kerb point on the building line
    # The far wall across the road.
    W = None
    for t in range(200, 4600, 400):
        px, py = kx + ex * t, ky + ey * t
        for r in ground_cells(near(px, py, 300), kz):
            if abs(r[2] * q[2] + r[3] * q[3]) < math.cos(math.radians(15)):
                continue
            rx, ry = -r[3], r[2]
            dxx, dyy = r[0] - kx, r[1] - ky
            # Where the line from the kerb point along the road direction meets this wall's plane.
            den = ex * rx + ey * ry
            if abs(den) < 1e-6:
                continue
            tt = (dxx * rx + dyy * ry) / den
            if tt < 100:
                continue
            hx, hy = kx + ex * tt - r[0], ky + ey * tt - r[1]
            if abs(hx * r[2] + hy * r[3]) > r[4] + 100:
                continue
            w = s_w + tt
            if W is None or w < W:
                W = w
        if W is not None and W < s_w + t - 400:
            break
    Tmax = W if W is not None else s_w + 2000
    cells = set()
    t = 0.0
    while t <= Tmax + 200:
        px, py = fx + ex * t, fy + ey * t
        gx, gy = int(px // G), int(py // G)
        for ddx in (-1, 0, 1):
            for ddy in (-1, 0, 1):
                cells.add((gx + ddx, gy + ddy))
        t += 200
    ids = set()
    for cxy in cells:
        ids.update(grid.get(cxy, ()))
    spans = []
    for i in ids:
        r = P[i]
        h = r[6] - kz
        if h < 250 or h > 6000:
            continue
        dxx, dyy = r[0] - fx, r[1] - fy
        cu, ct = dxx * ux + dyy * uy, dxx * ex + dyy * ey
        ru = r[4] * abs(r[2] * ux + r[3] * uy) + r[5] * abs(-r[3] * ux + r[2] * uy)
        if abs(cu) > ru + 100:
            continue
        rt = r[4] * abs(r[2] * ex + r[3] * ey) + r[5] * abs(-r[3] * ex + r[2] * ey)
        t0, t1 = ct - rt, ct + rt
        if t1 < 0 or t0 > Tmax:
            continue
        spans.append((max(t0, 0.0), min(t1, Tmax), h, r[8], r[10], r[7] - kz))
    # Own building above the ground floor, on this half of the street: the outermost upper wall plane (wall / window /
    # door cells, 2.5-30 m up), then the slabs, balconies and canopies that start at or behind it.
    # The building's pieces chained outward from the building line with gaps under 3 m (slabs between a wall plane out
    # front and the wall below may be unique meshes we do not see), on this half of the street (15 m past the kerb
    # when there is no far wall).
    half = W / 2.0 if W is not None else s_w + 1500
    own_all = sorted((sp for sp in spans if sp[3] in BUILDING and sp[2] <= 3000 and sp[0] <= half), key=lambda sp: sp[0])
    reach = 0.0
    reach_kind = None
    own = []
    for sp in own_all:
        if sp[0] > reach + 300:
            break
        own.append(sp)
        if min(sp[1], half) > reach:
            reach, reach_kind = min(sp[1], half), (sp[3] if sp[3] != 'mass' else (sp[4] or 'mass'))
    up_walls = [sp for sp in own if sp[3] == 'mass' and sp[4] in ('wall', 'window', 'door') and sp[1] - sp[0] <= 150]
    t_up = max(((sp[0] + sp[1]) * 0.5 for sp in up_walls), default=0.0)
    reach_h = min((sp[2] for sp in own if sp[1] >= 100), default=None)
    own_h = reach_h
    # Lowest cover every metre from the building line.
    cover = []
    m = 0
    while m * 100 + 50 <= Tmax:
        tc = m * 100 + 50
        lo = None
        for sp in spans:
            if sp[0] <= tc <= sp[1] and (lo is None or sp[2] < lo[0]):
                lo = (sp[2], sp[3])
        cover.append(lo)
        m += 1
    samples.append({'s': s_w, 'W': W, 'reach': reach, 'reach_kind': reach_kind, 'reach_h': reach_h, 'own_h': own_h, 't_up': t_up,
                    'cover': cover, 'kz': kz, 'xy': (kx, ky), 'e': (ex, ey),
                    'spans': [tuple(round(v, 1) if isinstance(v, float) else v for v in sp) for sp in spans if sp[2] < 4000] if len(samples) < 1200 else None})
print('samples', len(samples))


def pct(v, qs=(0.1, 0.25, 0.5, 0.75, 0.9)):
    v = sorted(v)
    return [round(v[min(len(v) - 1, int(q * len(v)))] / 100.0, 1) for q in qs] if v else []


out = {'samples': len(samples), 'kerb_points': n_kerb_all, 'kerb_sampled': len(kerb)}
out['sidewalk_m_p10_25_50_75_90'] = pct([s['s'] for s in samples])
Ws = [s['W'] for s in samples if s['W'] is not None]
out['far_wall_found'] = round(len(Ws) / len(samples), 3)
out['street_width_m_p10_25_50_75_90'] = pct(Ws)


def band(s):
    W = s['W']
    if W is None:
        return 'open'
    return '<12m' if W < 1200 else ('12-20m' if W < 2000 else ('20-30m' if W < 3000 else '30m+'))


by_band = collections.defaultdict(list)
for s in samples:
    by_band[band(s)].append(s)
    by_band['all'].append(s)
res = {}
for b, ss in by_band.items():
    n = len(ss)
    r = {'n': n}
    r['sidewalk_m'] = pct([s['s'] for s in ss])
    up = [s for s in ss if s['t_up'] >= 150]
    r['upper_wall_out_ge_1_5m'] = round(len(up) / n, 3)
    r['upper_wall_out_m'] = pct([s['t_up'] for s in up])
    r['upper_wall_past_kerb'] = round(sum(1 for s in up if s['t_up'] > s['s'] + 30) / n, 3)
    deep = [s for s in ss if s['reach'] >= 150]
    r['own_reach_ge_1_5m'] = round(len(deep) / n, 3)
    r['own_reach_kind'] = {k: round(v / n, 3) for k, v in collections.Counter(s['reach_kind'] for s in deep).most_common(8)}
    r['own_reach_m'] = pct([s['reach'] for s in deep])
    r['own_reach_hist_m'] = {lab: round(sum(1 for s in ss if lo <= s['reach'] < hi) / n, 3) for lab, lo, hi in
                             (('<1.5', -1, 150), ('1.5-3', 150, 300), ('3-6', 300, 600), ('6-9', 600, 900), ('9-12', 900, 1200), ('12+', 1200, 1e9))}
    over = [s for s in deep if s['reach'] > s['s'] + 30]
    r['own_reach_past_kerb'] = round(len(over) / n, 3)
    r['past_kerb_m'] = pct([s['reach'] - s['s'] for s in over])
    walled = [s for s in over if s['W'] is not None]
    r['past_kerb_spanning'] = round(sum(1 for s in walled if s['reach'] >= s['W'] / 2.0 - 100) / max(1, len(walled)), 3)
    one = [s for s in walled if s['reach'] < s['W'] / 2.0 - 100]
    r['past_kerb_one_sided_m'] = pct([s['reach'] - s['s'] for s in one])
    r['reach_vs_kerb_hist_m'] = {lab: round(sum(1 for s in deep if lo <= (s['reach'] - s['s']) < hi) / n, 3) for lab, lo, hi in
                                 (('short of kerb', -1e9, 30), ('0.3-2 past', 30, 200), ('2-4 past', 200, 400), ('4-8 past', 400, 800), ('8+ past', 800, 1e9))}
    r['own_reach_h_m'] = pct([s['reach_h'] for s in deep])
    r['own_lowest_h_m'] = pct([s['own_h'] for s in deep if s['own_h'] is not None])
    # Zone coverage.
    zones = collections.OrderedDict([('sidewalk', []), ('road_0_3m', []), ('road_3_6m', []), ('road_6m_mid', [])])
    for s in ss:
        sw = s['s']
        mid = (s['W'] / 2.0) if s['W'] is not None else sw + 900
        for m, c in enumerate(s['cover']):
            tc = m * 100 + 50
            if tc < 100:
                continue
            if tc < sw:
                z = 'sidewalk'
            elif tc < sw + 300:
                z = 'road_0_3m'
            elif tc < sw + 600:
                z = 'road_3_6m'
            elif tc < max(mid, sw + 600):
                z = 'road_6m_mid'
            else:
                continue
            zones[z].append(c)
    zr = {}
    for z, cs in zones.items():
        if not cs:
            continue
        cov = [c for c in cs if c is not None]
        zr[z] = {'samples': len(cs), 'covered': round(len(cov) / len(cs), 3),
                 'by_kind': {k: round(sum(1 for c in cov if c[1] == k) / len(cs), 3) for k in KINDS},
                 'h_m': pct([c[0] for c in cov]),
                 'covered_below_6m': round(sum(1 for c in cov if c[0] < 600) / len(cs), 3),
                 'covered_below_12m': round(sum(1 for c in cov if c[0] < 1200) / len(cs), 3)}
    r['zones'] = zr
    res[b] = r
out['by_street'] = res

# Profile for the chart: cover by distance from the kerb, -6 .. +15 m, lowest kind; streets with a far wall.
prof = collections.OrderedDict()
for d in range(-6, 15):
    prof[d] = collections.Counter()
for s in samples:
    if s['W'] is None:
        continue
    for m, c in enumerate(s['cover']):
        tc = m * 100 + 50
        if tc < 100 or tc > s['W'] / 2.0 + 100:
            continue
        d = int(math.floor((tc - s['s']) / 100.0))
        if d not in prof:
            continue
        prof[d]['n'] += 1
        if c is not None:
            prof[d][c[1]] += 1
            if c[0] < 1200:
                prof[d][c[1] + '_low'] += 1
out['profile_from_kerb'] = {str(d): dict(v) for d, v in prof.items()}
print(json.dumps({k: v for k, v in out.items() if k != 'profile_from_kerb'}, indent=1))
json.dump(out, open('nc_overhang.json', 'w'), indent=1)
json.dump([s for s in samples if s['spans'] is not None], open('nc_overhang_samples.json', 'w'))
json.dump([{k: s[k] for k in ('s', 'W', 'reach', 'reach_kind', 'reach_h', 't_up', 'kz', 'xy')} for s in samples], open('nc_overhang_all.json', 'w'))
