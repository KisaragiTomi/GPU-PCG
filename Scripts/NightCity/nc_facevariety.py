# Facade variety in Night City (CSCityFacadeKit.h's rulings; originally NightCity_BuildingKit.md section 11): cuts the building kit pieces into faces (one
# plane, contiguous along it), then measures how many different meshes a face uses, how much a building's front and
# side / neighbouring faces share, how a long face changes every 12 m, the row and column patterns inside a face, how
# many kits mix in each 128 m square, and the dressing (AC, signs, lights, pipes, decals) on each face.
# Argument: the data folder (nc_catalog.csv, nc_instances.csv, nc_chunks.csv, nc_rank.json, nc_mesh_bounds.json from the
# section 1 and 5 scripts), else this script's folder. Prints the numbers; writes nc_facevariety.json (numbers + sample
# corner pairs for nc_facevariety_draw.py).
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

# Attach the other pieces to the nearest face within 3 m of its plane (either side), inside its extent.
GRID = 800.0
grid = collections.defaultdict(list)
for fi, f in enumerate(F):
    t = math.radians(f['yq'] * 5.0)
    ux, uy = math.cos(t), math.sin(t)
    nx, ny = -uy, ux
    f['u'] = (ux, uy)
    f['n'] = (nx, ny)
    steps = int((f['a1'] - f['a0']) / 400.0) + 2
    seen = set()
    for k in range(steps + 1):
        s = f['a0'] + (f['a1'] - f['a0']) * k / steps
        px, py = ux * s + nx * f['plane'], uy * s + ny * f['plane']
        for dx in (-1, 0, 1):
            for dy in (-1, 0, 1):
                g = (int(math.floor(px / GRID)) + dx, int(math.floor(py / GRID)) + dy)
                if g not in seen:
                    seen.add(g)
                    grid[g].append(fi)
attached = 0
for oi, (a, x, y, z, _yaw, _sx, _sy, _sz) in enumerate(others):
    best = None
    for fi in grid.get((int(math.floor(x / GRID)), int(math.floor(y / GRID))), ()):
        f = F[fi]
        d = abs(x * f['n'][0] + y * f['n'][1] - f['plane'])
        if d > 300.0:
            continue
        s = x * f['u'][0] + y * f['u'][1]
        if s < f['a0'] - 50.0 or s > f['a1'] + 50.0 or z < f['z0'] - 100.0 or z > f['z1'] + 150.0:
            continue
        if best is None or d < best[0]:
            best = (d, fi)
    if best is None:
        continue
    attached += 1
    f = F[best[1]]
    f.setdefault('olist', []).append(oi)
    if a in kit_assets:
        f['extra'][a] += 1
    else:
        f['dress'][dress[a]] += 1
        f['dress_mesh'].add(a)
print('attached', attached)


def kit_of(a):
    return info[a]['kit'] if a in info else 'other'


def arch_of(a):
    return info[a]['role'] + ':' + info[a]['arch'] if a in info else 'other'


def meshset(f):
    return set(f['mesh']) | set(f['extra'])


def jac(s, t):
    return len(s & t) / max(1, len(s | t))


def pct(v, q):
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))] if v else 0


summary = {}
nm = [len(meshset(f)) for f in F]
ncell = [len(f['mesh']) for f in F]
narch = [len({arch_of(a) for a in meshset(f)}) for f in F]
nkit = [len({kit_of(a) for a in meshset(f)}) for f in F]
area = [(f['a1'] - f['a0']) * (f['z1'] - f['z0']) / 10000.0 for f in F]
summary['faces'] = len(F)
summary['face_len_m'] = [pct([(f['a1'] - f['a0']) / 100 for f in F], q) for q in (0.25, 0.5, 0.75, 0.9)]
summary['face_h_m'] = [pct([(f['z1'] - f['z0']) / 100 for f in F], q) for q in (0.25, 0.5, 0.75, 0.9)]
summary['distinct_meshes'] = [pct(nm, q) for q in (0.25, 0.5, 0.75, 0.9)]
summary['distinct_cell_meshes'] = [pct(ncell, q) for q in (0.25, 0.5, 0.75, 0.9)]
summary['distinct_archetypes'] = [pct(narch, q) for q in (0.25, 0.5, 0.75, 0.9)]
summary['kits_per_face'] = dict(collections.Counter(min(k, 5) for k in nkit))
summary['dominant_kit_share'] = [pct([max(collections.Counter(kit_of(a) for a in f['mesh'].elements()).values()) / sum(f['mesh'].values()) for f in F], q) for q in (0.1, 0.25, 0.5)]

# Variants: per face and archetype, how many different meshes of that archetype appear.
var = collections.Counter()
for f in F:
    groups = collections.defaultdict(set)
    for a in meshset(f):
        if a in info:
            groups[(info[a]['kit'], arch_of(a))].add(a)
    for g, s in groups.items():
        var[min(len(s), 4)] += 1
summary['variants_per_face_archetype'] = dict(var)
kv = collections.Counter()
for (k, ar), n in collections.Counter((r['kit'], r['role'] + ':' + r['arch']) for r in info.values()).items():
    kv[min(n, 6)] += 1
summary['variants_per_kit_archetype_in_catalogue'] = dict(kv)

# Dressing per 100 m2 of face.
dk = ('ac', 'sign', 'light', 'utility', 'decal', 'unique', 'windows', 'small_shops')
summary['dressing_per_100m2'] = {k: round(sum(f['dress'][k] for f in F) / max(1e-6, sum(area)) * 100.0, 2) for k in dk}
summary['faces_with'] = {k: round(sum(1 for f in F if f['dress'][k] > 0) / len(F), 3) for k in dk}
summary['extra_arch_share'] = round(sum(sum(f['extra'].values()) for f in F) / max(1, sum(sum(f['mesh'].values()) + sum(f['extra'].values()) for f in F)), 3)
summary['distinct_dressing_meshes'] = [pct([len(f['dress_mesh']) for f in F], q) for q in (0.25, 0.5, 0.75, 0.9)]

# Pairs. Neighbours on one street wall: same direction, planes within 3 m, gap along 0-12 m. Corners: perpendicular
# faces whose ends meet within 3 m. Baseline: random face pairs within 150 m.
def ends(f):
    p = []
    for s in (f['a0'], f['a1']):
        p.append((f['u'][0] * s + f['n'][0] * f['plane'], f['u'][1] * s + f['n'][1] * f['plane']))
    return p


cell_grid = collections.defaultdict(list)
for fi, f in enumerate(F):
    for (px, py) in ends(f):
        cell_grid[(int(px // 2000), int(py // 2000))].append(fi)


def near(fi):
    out = set()
    for (px, py) in ends(F[fi]):
        gx, gy = int(px // 2000), int(py // 2000)
        for dx in (-1, 0, 1):
            for dy in (-1, 0, 1):
                out.update(cell_grid.get((gx + dx, gy + dy), ()))
    out.discard(fi)
    return out


neigh, corner, rand = [], [], []
neigh_kit, corner_kit, rand_kit = [], [], []
cpairs = []
centres = []
for f in F:
    s = (f['a0'] + f['a1']) / 2
    centres.append((f['u'][0] * s + f['n'][0] * f['plane'], f['u'][1] * s + f['n'][1] * f['plane']))


def domkit(f):
    return collections.Counter(kit_of(a) for a in f['mesh'].elements()).most_common(1)[0][0]


samples = []
for fi, f in enumerate(F):
    for gi in near(fi):
        if gi < fi:
            continue
        g = F[gi]
        dyq = (g['yq'] - f['yq']) % 72
        if dyq == 0 and abs(g['plane'] - f['plane']) < 300:
            gap = max(g['a0'] - f['a1'], f['a0'] - g['a1'])
            if -100 <= gap <= 1200:
                neigh.append(jac(meshset(f), meshset(g)))
                neigh_kit.append(domkit(f) == domkit(g))
                if len(samples) < 400:
                    samples.append(('neighbour', fi, gi))
        elif dyq in (17, 18, 19, 53, 54, 55):
            e = min(math.dist(p, q) for p in ends(f) for q in ends(g))
            if e < 300:
                corner.append(jac(meshset(f), meshset(g)))
                corner_kit.append(domkit(f) == domkit(g))
                if len(samples) < 800:
                    samples.append(('corner', fi, gi))
                cpairs.append((fi, gi))
# Baseline: random pairs of faces whose centres are within 150 m (sampled through a 150 m grid).
cgrid = collections.defaultdict(list)
for fi, c in enumerate(centres):
    cgrid[(int(c[0] // 15000), int(c[1] // 15000))].append(fi)
for _ in range(40000):
    fi = random.randrange(len(F))
    gx, gy = int(centres[fi][0] // 15000), int(centres[fi][1] // 15000)
    pool = []
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1):
            pool.extend(cgrid.get((gx + dx, gy + dy), ()))
    gi = random.choice(pool)
    if gi != fi and math.dist(centres[fi], centres[gi]) < 15000:
        rand.append(jac(meshset(F[fi]), meshset(F[gi])))
        rand_kit.append(domkit(F[fi]) == domkit(F[gi]))


def stats(v):
    return {'n': len(v), 'mean': round(sum(v) / max(1, len(v)), 3), 'q25': round(pct(v, 0.25), 3), 'median': round(pct(v, 0.5), 3), 'q75': round(pct(v, 0.75), 3)}


summary['jaccard_neighbour'] = stats(neigh)
summary['jaccard_corner'] = stats(corner)
summary['jaccard_random_150m'] = stats(rand)
summary['same_kit_neighbour'] = round(sum(neigh_kit) / max(1, len(neigh_kit)), 3)
summary['same_kit_corner'] = round(sum(corner_kit) / max(1, len(corner_kit)), 3)
summary['same_kit_random_150m'] = round(sum(rand_kit) / max(1, len(rand_kit)), 3)

# Long street walls: 12 m windows along the face, consecutive windows compared.
win = collections.defaultdict(list)
for f in F:
    L = f['a1'] - f['a0']
    if L < 3600:
        continue
    k = int(L // 1200)
    sets = [set() for _ in range(k)]
    for i in f['cells']:
        c = cells[i]
        j = int(((c[2] + c[3]) / 2 - f['a0']) // 1200)
        if 0 <= j < k:
            sets[j].add(c[0])
    for d in (1, 2, 4):
        for j in range(k - d):
            if sets[j] and sets[j + d]:
                win[d].append(jac(sets[j], sets[j + d]))
summary['jaccard_12m_windows'] = {str(d * 12) + 'm': stats(v) for d, v in win.items()}


def is_front(f):
    return any(info[a]['role'] == 'door' or '_gf' in info[a]['name'] or 'shop' in info[a]['name'] for a in f['mesh'])


# Which articulation pieces sit on a face, and how many cell widths and heights it mixes. (Window share is not used:
# many wall meshes carry their window openings.)
def piece_kind(a, w, h):
    r = info[a]['role']
    if r in ('wall', 'window') and w < 90:
        return 'strip'
    if r == 'wall' and h < 250:
        return 'band'
    return r


def face_profile(f):
    kinds = collections.Counter()
    for oi in f.get('olist', ()):
        o = others[oi]
        a = o[0]
        if a in info and a in bounds:
            b = bounds[a]
            kinds[piece_kind(a, (b[3] - b[0]) * abs(o[5]), (b[5] - b[2]) * abs(o[7]))] += 1
        elif a in info:
            kinds[info[a]['role']] += 1
    area = (f['a1'] - f['a0']) * (f['z1'] - f['z0']) / 10000.0
    flags = set()
    for k, lim in (('balcony', 1.0), ('canopy', 0.5), ('pillar', 1.0), ('band', 1.0), ('strip', 1.0), ('parapet', 0.3), ('corner_convex', 0.5)):
        if kinds[k] / area * 100.0 >= lim:
            flags.add(k)
    widths = {round((cells[i][3] - cells[i][2]) / 100.0) for i in f['cells']}
    heights = {round((cells[i][6] - cells[i][5]) / 100.0) for i in f['cells']}
    return None, flags, None, kinds, widths, heights


prof = [face_profile(f) for f in F]
fl = collections.Counter()
for p in prof:
    for k in p[1]:
        fl[k] += 1
summary['face_flags_share'] = {k: round(v / len(F), 3) for k, v in fl.most_common()}
summary['face_flag_count'] = dict(collections.Counter(len(p[1]) for p in prof))
summary['cell_widths_per_face'] = dict(collections.Counter(min(len(p[4]), 4) for p in prof))
summary['cell_heights_per_face'] = dict(collections.Counter(min(len(p[5]), 4) for p in prof))
kinds_all = collections.Counter()
for p in prof:
    kinds_all.update(p[3])
tot = sum(kinds_all.values()) + sum(sum(f['mesh'].values()) for f in F)
summary['piece_mix_on_faces'] = {'cells(wall/window/door)': round(sum(sum(f['mesh'].values()) for f in F) / tot, 3)}
summary['piece_mix_on_faces'].update({k: round(v / tot, 3) for k, v in kinds_all.most_common(12)})

# Corner pairs: does the face around the corner carry other articulation?
diff_flags = sum(prof[fi][1] != prof[gi][1] for fi, gi in cpairs)
summary['corner_pairs'] = {'n': len(cpairs), 'different_articulation': round(diff_flags / max(1, len(cpairs)), 3)}

# Kit pools: distinct dominant kits among the faces in each 128 m square (squares with 8+ faces).
pool = collections.defaultdict(collections.Counter)
for fi, f in enumerate(F):
    pool[(int(centres[fi][0] // 12800), int(centres[fi][1] // 12800))][domkit(f)] += 1
kp = [len(c) for c in pool.values() if sum(c.values()) >= 8]
top = [c.most_common(1)[0][1] / sum(c.values()) for c in pool.values() if sum(c.values()) >= 8]
summary['kits_per_128m'] = {'squares': len(kp), 'q25': pct(kp, 0.25), 'median': pct(kp, 0.5), 'q75': pct(kp, 0.75), 'top_kit_share_median': round(pct(top, 0.5), 3)}

summary['distinct_meshes_front_vs_other'] = {'front_median': pct([len(meshset(f)) for f in F if is_front(f)], 0.5), 'other_median': pct([len(meshset(f)) for f in F if not is_front(f)], 0.5)}
print(json.dumps(summary, indent=1))


# Sample corner pairs for drawing: every kit piece on both faces as an along/z box, plus the dressing positions.
def face_dump(f):
    out = {'yq': f['yq'], 'kit': domkit(f), 'meshes': len(meshset(f)), 'front': is_front(f), 'pieces': [], 'dress': []}
    for i in f['cells']:
        c = cells[i]
        out['pieces'].append((c[0], info[c[0]]['role'], c[2] - f['a0'], c[3] - f['a0'], c[5] - f['z0'], c[6] - f['z0'], c[4] - f['plane']))
    ux, uy = f['u']
    nx, ny = f['n']
    for oi in f.get('olist', ()):
        a, x, y, z, yaw, sx, sy, sz = others[oi]
        s = x * ux + y * uy
        if a in info and a in bounds:
            b = bounds[a]
            t = math.radians(yaw)
            # Box along the face: project the rotated local box corners.
            xs = []
            for lx in (b[0] * sx, b[3] * sx):
                for ly in (b[1] * sy, b[4] * sy):
                    wx = x + lx * math.cos(t) - ly * math.sin(t)
                    wy = y + lx * math.sin(t) + ly * math.cos(t)
                    xs.append(wx * ux + wy * uy)
            out['pieces'].append((a, piece_kind(a, (b[3] - b[0]) * abs(sx), (b[5] - b[2]) * abs(sz)), min(xs) - f['a0'], max(xs) - f['a0'], z + b[2] * sz - f['z0'], z + b[5] * sz - f['z0'], x * nx + y * ny - f['plane']))
        elif a in dress:
            out['dress'].append((dress[a], s - f['a0'], z - f['z0']))
    out['len'] = f['a1'] - f['a0']
    out['h'] = f['z1'] - f['z0']
    return out


pick = []
used = set()
for fi, gi in cpairs:
    fa, fb = F[fi], F[gi]
    if fi in used or gi in used:
        continue
    ha, hb = (fa['z1'] - fa['z0']) / 100, (fb['z1'] - fb['z0']) / 100
    la, lb = (fa['a1'] - fa['a0']) / 100, (fb['a1'] - fb['a0']) / 100
    if 14 <= ha <= 45 and 14 <= hb <= 45 and 10 <= la <= 40 and 8 <= lb <= 40 and (is_front(fa) or is_front(fb)):
        pick.append((fi, gi))
        used.update((fi, gi))
random.shuffle(pick)
pick = pick[:24]
json.dump({'summary': summary, 'samples': [{'a': face_dump(F[i]), 'b': face_dump(F[j]), 'centre': centres[i]} for i, j in pick]}, open('nc_facevariety.json', 'w'))

# Rows and columns inside a face: what patterns do storey rows follow, and how many column types does a face have?
row_pat = collections.Counter()
rows_same_as_below = []
coltypes = []
for f in F:
    rows = collections.defaultdict(list)
    for i in f['cells']:
        c = cells[i]
        rows[round(c[5] / 50.0)].append((c[2], c[0]))
    seqs = []
    for z in sorted(rows):
        r = [m for _, m in sorted(rows[z])]
        if len(r) < 3:
            continue
        seqs.append(r)
        u = set(r)
        if len(u) == 1:
            row_pat['uniform'] += 1
        elif len(u) == 2 and all(r[k] != r[k + 1] for k in range(len(r) - 1)):
            row_pat['alternating ABAB'] += 1
        elif r == r[::-1]:
            row_pat['symmetric'] += 1
        elif len(set(r[1:-1])) == 1 and len(r) >= 4:
            row_pat['ends differ'] += 1
        elif len(u) == 2:
            row_pat['two meshes, grouped'] += 1
        else:
            row_pat['3+ meshes, other'] += 1
    for k in range(len(seqs) - 1):
        rows_same_as_below.append(seqs[k] == seqs[k + 1])
    cols = collections.defaultdict(list)
    for i in f['cells']:
        c = cells[i]
        cols[round(c[2] / 50.0)].append((c[5], c[0]))
    sig = set()
    for k, v in cols.items():
        v.sort()
        if len(v) >= 3:
            sig.add(tuple(m for _, m in v[1:]))   # skip the ground floor
    if sig:
        coltypes.append(len(sig))
tot = sum(row_pat.values())
print('row patterns:', {k: round(v / tot, 3) for k, v in row_pat.most_common()}, 'rows', tot)
print('row identical to the one below:', round(sum(rows_same_as_below) / max(1, len(rows_same_as_below)), 3))
print('column types per face (ground floor skipped):', sorted(collections.Counter(min(c, 5) for c in coltypes).items()))

# When the corner changes kit, what does the side switch to?
trans = collections.Counter()
for fi, gi in cpairs:
    ka, kb = domkit(F[fi]), domkit(F[gi])
    if ka != kb:
        trans[tuple(sorted((ka.split('/')[-1], kb.split('/')[-1])))] += 1
print('corner kit changes:', sum(trans.values()), trans.most_common(10))
bw = sum(1 for f in F if 'backwall' in domkit(f))
print('faces whose main kit is common/backwall:', bw, round(bw / len(F), 3))
both = [len(meshset(F[fi]) | meshset(F[gi])) for fi, gi in cpairs]
print('distinct kit meshes on two faces of a corner:', [pct(both, q) for q in (0.25, 0.5, 0.75, 0.9)])
