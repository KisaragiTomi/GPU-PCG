# How Night City runs its pipes on facades (FCSCityFacadePipes, CSCityFacadeKit.h): every pipe piece (nc_pipe_instances.py:
# decoration\industrial\pipes, full orientations; their bounds from nc_pipe_bounds.py) is put on the nearest building face
# (faces as in nc_facevariety.py: kit wall/window/door cells cut into planes), its pieces chained into straight runs, and the
# runs measured: which way they go, how far off the wall, where they start and end, how they bunch, how many a face has, over
# windows or not, by a module joint or not, on a street front or not, and what is at their ends.
# Argument: the data folder (nc_catalog.csv, nc_instances.csv, nc_chunks.csv, nc_rank.json, nc_mesh_bounds.json,
# nc_pipe_meshes.json, nc_pipe_rot.csv, nc_pipe_bounds.json), else this script's folder. Prints the numbers; writes
# nc_pipes.json (numbers + sample face elevations for nc_pipes_draw.py; NC_PIPES_SEED picks other samples).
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
random.seed(int(os.environ.get("NC_PIPES_SEED", "11")))

# --- The pipe pieces: family, which local axis is the pipe's, its diameter and length -------------------------------
pbounds = json.load(open('nc_pipe_bounds.json'))
piece_of = {m: tuple(fp) for m, fp in json.load(open('nc_pipe_meshes.json')).items()}


def shape(mesh):
    """(axis, lo, hi, diameter, centre of the other two axes, kind): the odd one out of the three extents is the pipe's
    axis; kind 'straight' when it is the longest by a third, 'fitting' otherwise (elbows, flanges, brackets)."""
    b = pbounds[mesh]
    e = [b[3] - b[0], b[4] - b[1], b[5] - b[2]]
    best = None
    for k in range(3):
        o = [e[j] for j in range(3) if j != k]
        spread = abs(o[0] - o[1]) / max(o[0], o[1], 1e-3)
        if best is None or spread < best[0]:
            best = (spread, k)
    k = best[1]
    o = [j for j in range(3) if j != k]
    dia = 0.5 * (e[o[0]] + e[o[1]])
    centre = {j: 0.5 * (b[j] + b[j + 3]) for j in o}
    kind = 'straight' if e[k] >= 1.3 * dia else 'fitting'
    return k, b[k], b[k + 3], dia, centre, kind


SHAPES = {m: shape(m) for m in pbounds}
GROUPS = {'pipes_smallest_01': 'thin', 'cable_bundle_pipe': 'conduit', 'pipes_small_01': 'small', 'pipe_medium_01': 'medium',
          'entropy_pipe_01': 'medium', 'air_pipe': 'medium', 'pipe_round_01': 'duct', 'pipe_large_01': 'large'}


def group(mesh):
    return GROUPS.get(piece_of[mesh][0], 'other')


pipes = []      # dict per instance
with open('nc_pipe_rot.csv', encoding='utf-8') as f:
    for r in csv.DictReader(f):
        m = r['mesh']
        if m not in SHAPES:
            continue
        X = (float(r['xx']), float(r['xy']), float(r['xz']))
        Z = (float(r['zx']), float(r['zy']), float(r['zz']))
        Y = (Z[1] * X[2] - Z[2] * X[1], Z[2] * X[0] - Z[0] * X[2], Z[0] * X[1] - Z[1] * X[0])
        rows = (X, Y, Z)
        sc = (float(r['sx']), float(r['sy']), float(r['sz']))
        P = (float(r['x']), float(r['y']), float(r['z']))
        k, lo, hi, dia, centre, kind = SHAPES[m]
        # The axis line: through the cross-section's centre, from lo to hi along axis k.
        off = [0.0, 0.0, 0.0]
        for j, c in centre.items():
            for i in range(3):
                off[i] += rows[j][i] * c * sc[j]
        A = [P[i] + off[i] + rows[k][i] * lo * sc[k] for i in range(3)]
        B = [P[i] + off[i] + rows[k][i] * hi * sc[k] for i in range(3)]
        d = [B[i] - A[i] for i in range(3)]
        L = math.sqrt(sum(v * v for v in d)) or 1e-3
        u = [v / L for v in d]
        o = [j for j in range(3) if j != k]
        pipes.append({'mesh': m, 'g': group(m), 'kind': kind, 'A': A, 'B': B, 'dir': u, 'len': L,
                      'dia': dia * 0.5 * (abs(sc[o[0]]) + abs(sc[o[1]])), 'mid': [0.5 * (A[i] + B[i]) for i in range(3)]})
print('pipe instances', len(pipes), collections.Counter(p['g'] for p in pipes))

# --- Faces (nc_facevariety.py's cut) and the air conditioners ----------------------------------------------------------
bounds = json.load(open('nc_mesh_bounds.json'))
rank = json.load(open('nc_rank.json', encoding='utf-8'))
info = {r['asset']: r for r in rank['all'] if 'megabuilding' not in r['kit'] and 'bridge' not in r['name']}
cat = {}
with open('nc_catalog.csv', encoding='utf-8') as f:
    rd = csv.reader(f)
    next(rd)
    for row in rd:
        cat[row[0]] = row[2].lower()
cells_assets = {a for a, r in info.items() if r['role'] in ('wall', 'window', 'door') and a in bounds}
ac_assets = {a for a, d in cat.items() if 'electronics' + BS + 'attachments' in d and 'airconditioner' in d}
# Kerb pieces mark the street's edge (nc_overhang.py): one point a 3 m square.
kerb_assets = {a for a, d in cat.items() if d.split(BS)[-1].startswith(('street_a_curb', 'street_curb_'))}
cells = []      # (asset, yq, along0, along1, plane, z0, z1, n_lo, n_hi)
acs = []
kerb = {}
for fname in ('nc_instances.csv', 'nc_chunks.csv'):
    with open(fname, encoding='utf-8') as f:
        next(f)
        for line in f:
            a = line[:19]
            if a in kerb_assets:
                p = line.split(',', 6)
                x, y = float(p[2]), float(p[3])
                kerb.setdefault((int(x // 300), int(y // 300)), (x, y, float(p[4])))
                continue
            if a in cells_assets:
                p = line.rstrip().split(',')
                x, y, z, yaw, sx, sy, sz = (float(v) for v in p[2:9])
                b = bounds[a]
                w = (b[3] - b[0]) * abs(sx)
                h = (b[5] - b[2]) * abs(sz)
                if w < 90 or h < 150:
                    continue
                yq = int(round(yaw / 5.0)) % 72
                t = math.radians(yq * 5.0)
                ux, uy = math.cos(t), math.sin(t)
                nx, ny = -uy, ux
                s0 = x * ux + y * uy + b[0] * sx
                s1 = x * ux + y * uy + b[3] * sx
                pl = x * nx + y * ny
                n0, n1 = pl + b[1] * sy, pl + b[4] * sy
                cells.append((a, yq, min(s0, s1), max(s0, s1), pl, z + b[2] * sz, z + b[5] * sz, min(n0, n1), max(n0, n1)))
            elif a in ac_assets:
                p = line.split(',', 6)
                acs.append((float(p[2]), float(p[3]), float(p[4])))
print('cells', len(cells), 'air conditioners', len(acs))

lines = collections.defaultdict(list)
for i, c in enumerate(cells):
    lines[(c[1], int(math.floor(c[4] / 100.0)))].append(i)
runs = []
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
    for r in rs:
        for q in by_key.get((yq, pb + 1), []):
            if runs[q][1] <= runs[r][2] + 100.0 and runs[r][1] <= runs[q][2] + 100.0:
                ra, rb = find(r), find(q)
                if ra != rb:
                    parent[ra] = rb
faces_ids = collections.defaultdict(list)
for r, run in enumerate(runs):
    faces_ids[find(r)].extend(run[3])


def median(v):
    v = sorted(v)
    return v[len(v) // 2] if v else 0.0


def pct(v, q):
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))] if v else 0.0


F = []
for ids in faces_ids.values():
    cs = [cells[i] for i in ids]
    a0 = min(c[2] for c in cs)
    a1 = max(c[3] for c in cs)
    z0 = min(c[5] for c in cs)
    z1 = max(c[6] for c in cs)
    if a1 - a0 < 600 or z1 - z0 < 800 or len(cs) < 6:
        continue
    t = math.radians(cs[0][1] * 5.0)
    F.append({'u': (math.cos(t), math.sin(t)), 'n': (-math.sin(t), math.cos(t)), 'a0': a0, 'a1': a1, 'z0': z0, 'z1': z1,
              'plane': sum(c[4] for c in cs) / len(cs), 'lo': median([c[7] for c in cs]), 'hi': median([c[8] for c in cs]),
              'cells': [(c[2], c[3], c[5], c[6]) for c in cs], 'roles': [info[c[0]]['role'] for c in cs], 'pipes': [], 'acs': []})
print('faces', len(F), 'kerb points', len(kerb))

GRID = 800.0
grid = collections.defaultdict(list)
for fi, f in enumerate(F):
    (ux, uy), (nx, ny) = f['u'], f['n']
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


def nearest_face(x, y, z, reach):
    """(face, along, signed distance past its outer side, the side +1/-1) of the nearest face within reach of its wall."""
    best = None
    for fi in grid.get((int(math.floor(x / GRID)), int(math.floor(y / GRID))), ()):
        f = F[fi]
        d = x * f['n'][0] + y * f['n'][1]
        s = x * f['u'][0] + y * f['u'][1]
        if s < f['a0'] - 50.0 or s > f['a1'] + 50.0 or z < f['z0'] - 150.0 or z > f['z1'] + 200.0:
            continue
        # Distance off the wall slab (0 inside it), and which side.
        if d > f['hi']:
            gap, side = d - f['hi'], 1
        elif d < f['lo']:
            gap, side = f['lo'] - d, -1
        else:
            gap, side = 0.0, 0
        if gap > reach:
            continue
        if best is None or gap < best[2]:
            best = (fi, s, gap, side)
    return best


for pi, p in enumerate(pipes):
    hit = nearest_face(p['mid'][0], p['mid'][1], p['mid'][2], 150.0)
    if hit:
        fi, s, gap, side = hit
        p['face'] = fi
        p['gap'] = gap
        p['side'] = side
        F[fi]['pipes'].append(pi)
for ac in acs:
    hit = nearest_face(ac[0], ac[1], ac[2], 120.0)
    if hit:
        F[hit[0]]['acs'].append((hit[1], ac[2]))

# Each face's outside: the side most of its pipes are on.
for f in F:
    sides = collections.Counter(pipes[pi]['side'] for pi in f['pipes'] if pipes[pi]['side'])
    f['out'] = sides.most_common(1)[0][0] if sides else 0

S = {}
on = [p for p in pipes if 'face' in p]
S['instances'] = len(pipes)
S['on_faces_pct'] = round(100.0 * len(on) / max(len(pipes), 1), 1)
S['on_faces_by_group_pct'] = {g: round(100.0 * sum(1 for p in on if p['g'] == g) / max(1, sum(1 for p in pipes if p['g'] == g)), 1)
                              for g in sorted({p['g'] for p in pipes})}


def way(p):
    f = F[p['face']]
    u = p['dir']
    if abs(u[2]) > 0.95:
        return 'vertical'
    if abs(u[2]) < 0.1:
        along = abs(u[0] * f['u'][0] + u[1] * f['u'][1])
        return 'along' if along > 0.95 else 'into' if along < 0.2 else 'slant'
    return 'sloped'


ways = collections.defaultdict(collections.Counter)
for p in on:
    if p['kind'] == 'straight':
        p['way'] = way(p)
        ways[p['g']][p['way']] += 1
S['straight_ways_pct'] = {g: {w: round(100.0 * n / sum(c.values()), 1) for w, n in c.most_common()} for g, c in ways.items()}

# --- Runs: collinear straight pieces on one face (their lines within 6 cm across, either way), gaps up to 60 cm bridged
# (couplings, brackets) -------------------------------------------------------------------------------------------------
def lines_of(ids, across):
    """Pieces whose cross positions (two numbers) are within 6 cm of a neighbour's, chained; single-link clusters."""
    ids = sorted(ids, key=lambda i: across(i)[0])
    out = []
    for i in ids:
        a = across(i)
        for c in out:
            if abs(a[0] - c['a'][0]) <= 6.0 and abs(a[1] - c['a'][1]) <= 6.0 and pipes[i]['g'] == c['g']:
                c['ids'].append(i)
                n = len(c['ids'])
                c['a'] = ((c['a'][0] * (n - 1) + a[0]) / n, (c['a'][1] * (n - 1) + a[1]) / n)
                break
        else:
            out.append({'a': a, 'ids': [i], 'g': pipes[i]['g']})
    return out


vruns, hruns = [], []
for fi, f in enumerate(F):
    vids, hids = [], []
    for pi in f['pipes']:
        p = pipes[pi]
        if p['kind'] != 'straight':
            continue
        if p.get('way') == 'vertical':
            vids.append(pi)
        elif p.get('way') == 'along':
            hids.append(pi)

    def s_of(i, f=f):
        return pipes[i]['mid'][0] * f['u'][0] + pipes[i]['mid'][1] * f['u'][1]

    for line in lines_of(vids, lambda i: (s_of(i), pipes[i]['gap'])):
        segs = sorted((min(pipes[i]['A'][2], pipes[i]['B'][2]), max(pipes[i]['A'][2], pipes[i]['B'][2]), i) for i in line['ids'])
        cur = None
        for z0, z1, i in segs:
            if cur and z0 <= cur['z1'] + 60.0:
                cur['z1'] = max(cur['z1'], z1)
                cur['ids'].append(i)
            else:
                cur = {'face': fi, 's': line['a'][0], 'gap': line['a'][1], 'g': line['g'], 'z0': z0, 'z1': z1, 'ids': [i]}
                vruns.append(cur)
    for line in lines_of(hids, lambda i: (pipes[i]['mid'][2], pipes[i]['gap'])):
        segs = []
        for i in line['ids']:
            sa = pipes[i]['A'][0] * f['u'][0] + pipes[i]['A'][1] * f['u'][1]
            sb = pipes[i]['B'][0] * f['u'][0] + pipes[i]['B'][1] * f['u'][1]
            segs.append((min(sa, sb), max(sa, sb), i))
        segs.sort()
        cur = None
        for s0, s1, i in segs:
            if cur and s0 <= cur['s1'] + 60.0:
                cur['s1'] = max(cur['s1'], s1)
                cur['ids'].append(i)
            else:
                cur = {'face': fi, 'z': line['a'][0], 'gap': line['a'][1], 'g': line['g'], 's0': s0, 's1': s1, 'ids': [i]}
                hruns.append(cur)
for r in vruns:
    r['dia'] = median([pipes[i]['dia'] for i in r['ids']])
for r in hruns:
    r['dia'] = median([pipes[i]['dia'] for i in r['ids']])
print('vertical runs', len(vruns), 'horizontal runs', len(hruns))

FACADE = ('thin', 'conduit', 'small', 'medium')


def summarise_v(rs):
    out = {'runs': len(rs)}
    if not rs:
        return out
    L = [r['z1'] - r['z0'] for r in rs]
    out['length_m_p10_50_90'] = [round(pct(L, q) / 100.0, 1) for q in (0.1, 0.5, 0.9)]
    out['diameter_cm_median'] = round(median([r['dia'] for r in rs]), 1)
    out['gap_off_wall_cm_p10_50_90'] = [round(pct([r['gap'] for r in rs], q)) for q in (0.1, 0.5, 0.9)]
    top = [F[r['face']]['z1'] - r['z1'] for r in rs]
    bot = [r['z0'] - F[r['face']]['z0'] for r in rs]
    out['top_within_1m_of_face_top_pct'] = round(100.0 * sum(1 for t in top if t < 100.0) / len(rs), 1)
    out['top_above_face_top_pct'] = round(100.0 * sum(1 for t in top if t < -20.0) / len(rs), 1)
    out['bottom_within_1m_of_face_bottom_pct'] = round(100.0 * sum(1 for b in bot if abs(b) < 100.0) / len(rs), 1)
    out['bottom_within_3m_of_face_bottom_pct'] = round(100.0 * sum(1 for b in bot if b < 300.0) / len(rs), 1)
    out['full_height_pct'] = round(100.0 * sum(1 for t, b in zip(top, bot) if t < 150.0 and b < 300.0) / len(rs), 1)
    ends = [min(r['s'] - F[r['face']]['a0'], F[r['face']]['a1'] - r['s']) for r in rs]
    out['to_face_end_m_p10_50_90'] = [round(pct(ends, q) / 100.0, 1) for q in (0.1, 0.5, 0.9)]
    out['within_1m_of_face_end_pct'] = round(100.0 * sum(1 for e in ends if e < 100.0) / len(rs), 1)
    out['within_0_5m_of_face_end_pct'] = round(100.0 * sum(1 for e in ends if e < 50.0) / len(rs), 1)
    return out


S['vertical'] = {g: summarise_v([r for r in vruns if r['g'] == g]) for g in sorted({r['g'] for r in vruns})}
S['vertical_facade_pipes'] = summarise_v([r for r in vruns if r['g'] in FACADE])


def summarise_h(rs):
    out = {'runs': len(rs)}
    if not rs:
        return out
    L = [r['s1'] - r['s0'] for r in rs]
    out['length_m_p10_50_90'] = [round(pct(L, q) / 100.0, 1) for q in (0.1, 0.5, 0.9)]
    out['diameter_cm_median'] = round(median([r['dia'] for r in rs]), 1)
    out['gap_off_wall_cm_p10_50_90'] = [round(pct([r['gap'] for r in rs], q)) for q in (0.1, 0.5, 0.9)]
    h = [r['z'] - F[r['face']]['z0'] for r in rs]
    out['height_m_p10_50_90'] = [round(pct(h, q) / 100.0, 1) for q in (0.1, 0.5, 0.9)]
    top = [F[r['face']]['z1'] - r['z'] for r in rs]
    out['within_1_5m_under_face_top_pct'] = round(100.0 * sum(1 for t in top if 0.0 <= t < 150.0) / len(rs), 1)
    # Height within a 4 m storey band counted from the face's bottom: where along a storey the run lies.
    band = [((r['z'] - F[r['face']]['z0']) % 400.0) / 400.0 for r in rs]
    out['storey_fraction_histogram_tenths'] = [sum(1 for b in band if k / 10.0 <= b < (k + 1) / 10.0) for k in range(10)]
    span = [(r['s1'] - r['s0']) / max(F[r['face']]['a1'] - F[r['face']]['a0'], 1.0) for r in rs]
    out['share_of_face_length_p10_50_90'] = [round(pct(span, q), 2) for q in (0.1, 0.5, 0.9)]
    return out


S['horizontal'] = {g: summarise_h([r for r in hruns if r['g'] == g]) for g in sorted({r['g'] for r in hruns})}
S['horizontal_facade_pipes'] = summarise_h([r for r in hruns if r['g'] in FACADE])

# --- Bundles: vertical facade runs side by side (centres within their radii + 40 cm, overlapping half the shorter) ----
fr = [r for r in vruns if r['g'] in FACADE and r['z1'] - r['z0'] >= 200.0]
bp = list(range(len(fr)))


def bfind(i):
    while bp[i] != i:
        bp[i] = bp[bp[i]]
        i = bp[i]
    return i


byface = collections.defaultdict(list)
for i, r in enumerate(fr):
    byface[r['face']].append(i)
spacing = []
for ids in byface.values():
    ids.sort(key=lambda i: fr[i]['s'])
    for a in range(len(ids)):
        for b in range(a + 1, len(ids)):
            ra, rb = fr[ids[a]], fr[ids[b]]
            ds = rb['s'] - ra['s']
            if ds > 0.5 * (ra['dia'] + rb['dia']) + 40.0:
                break
            ov = min(ra['z1'], rb['z1']) - max(ra['z0'], rb['z0'])
            if ov >= 0.5 * min(ra['z1'] - ra['z0'], rb['z1'] - rb['z0']):
                bp[bfind(ids[a])] = bfind(ids[b])
                spacing.append(ds)
bsize = collections.Counter()
members = collections.Counter(bfind(i) for i in range(len(fr)))
for root, n in members.items():
    bsize[min(n, 5)] += 1
S['bundles'] = {'sizes_1_2_3_4_5plus': [bsize[k] for k in range(1, 6)],
                'runs_in_bundles_pct': round(100.0 * sum(n for n in members.values() if n > 1) / max(1, len(fr)), 1),
                'centre_spacing_cm_p10_50_90': [round(pct(spacing, q)) for q in (0.1, 0.5, 0.9)]}

# --- Faces: how many have pipes, how many runs per 10 m, by face height ---------------------------------------------
with_runs = collections.Counter(r['face'] for r in fr)
S['faces'] = len(F)
S['faces_with_vertical_facade_run_pct'] = round(100.0 * len(with_runs) / max(1, len(F)), 1)
per10 = [n / max((F[fi]['a1'] - F[fi]['a0']) / 1000.0, 0.6) for fi, n in with_runs.items()]
S['vertical_runs_per_10m_on_faces_with_any_p10_50_90'] = [round(pct(per10, q), 2) for q in (0.1, 0.5, 0.9)]
hgt = collections.defaultdict(lambda: [0, 0])
for fi, f in enumerate(F):
    band = min(int((f['z1'] - f['z0']) / 1000.0), 5)
    hgt[band][0] += 1
    hgt[band][1] += 1 if fi in with_runs else 0
S['faces_with_runs_pct_by_height_10m_bands'] = {f'{b * 10}-{b * 10 + 10}m': round(100.0 * v[1] / max(1, v[0]), 1) for b, v in sorted(hgt.items())}

# --- What is at the ends of vertical facade runs: a fitting within 50 cm, an air conditioner within 1.5 m ------------
fit_grid = collections.defaultdict(list)
for pi, p in enumerate(pipes):
    if p['kind'] == 'fitting':
        fit_grid[(int(p['mid'][0] // 200), int(p['mid'][1] // 200), int(p['mid'][2] // 200))].append(pi)


def fitting_near(x, y, z, reach):
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1):
            for dz in (-1, 0, 1):
                for pi in fit_grid.get((int(x // 200) + dx, int(y // 200) + dy, int(z // 200) + dz), ()):
                    m = pipes[pi]['mid']
                    if (m[0] - x) ** 2 + (m[1] - y) ** 2 + (m[2] - z) ** 2 <= reach * reach:
                        return pipes[pi]['mesh']
    return None


top_fit = bot_fit = top_ac = 0
top_fit_pieces = collections.Counter()
for r in fr:
    f = F[r['face']]
    x = f['u'][0] * r['s'] + f['n'][0] * f['plane']
    y = f['u'][1] * r['s'] + f['n'][1] * f['plane']
    # The run's own line sits off the plane: use a piece's midpoint for x, y.
    m = pipes[r['ids'][0]]['mid']
    t = fitting_near(m[0], m[1], r['z1'], 60.0)
    if t:
        top_fit += 1
        top_fit_pieces[piece_of[t][1]] += 1
    if fitting_near(m[0], m[1], r['z0'], 60.0):
        bot_fit += 1
    if any(abs(s - r['s']) < 150.0 and -50.0 < z - r['z1'] < 200.0 for s, z in f['acs']):
        top_ac += 1
n = max(1, len(fr))
S['ends'] = {'top_fitting_pct': round(100.0 * top_fit / n, 1), 'bottom_fitting_pct': round(100.0 * bot_fit / n, 1),
             'top_fittings': top_fit_pieces.most_common(8), 'top_at_air_conditioner_pct': round(100.0 * top_ac / n, 1)}

# Horizontal runs that meet a vertical one on the same face (an L or a T): their ends within 60 cm of a vertical run.
meet = 0
vby = collections.defaultdict(list)
for r in fr:
    vby[r['face']].append(r)
fh = [r for r in hruns if r['g'] in FACADE and r['s1'] - r['s0'] >= 150.0]
for h in fh:
    if any((abs(v['s'] - h['s0']) < 60.0 or abs(v['s'] - h['s1']) < 60.0 or h['s0'] < v['s'] < h['s1']) and v['z0'] - 60.0 <= h['z'] <= v['z1'] + 60.0
           for v in vby.get(h['face'], ())):
        meet += 1
S['horizontal_meeting_vertical_pct'] = round(100.0 * meet / max(1, len(fh)), 1)

# --- Where on the face: over windows or wall, on a module joint or not (against random places on the same face) -----
def cell_at(f, s, z):
    for k, (a0, a1, z0, z1) in enumerate(f['cells']):
        if a0 <= s <= a1 and z0 <= z <= z1:
            return k
    return None


def joint_distance(f, s, z):
    best = 1e9
    for a0, a1, z0, z1 in f['cells']:
        if z0 <= z <= z1:
            best = min(best, abs(s - a0), abs(s - a1))
    return best


over_window = [0, 0]
over_window_base = [0, 0]
joints, joints_base = [], []
for r in fr:
    f = F[r['face']]
    for k in range(5):
        z = r['z0'] + (r['z1'] - r['z0']) * (k + 0.5) / 5.0
        c = cell_at(f, r['s'], z)
        if c is not None:
            over_window[0] += 1
            over_window[1] += f['roles'][c] == 'window'
        sb = random.uniform(f['a0'], f['a1'])
        c = cell_at(f, sb, z)
        if c is not None:
            over_window_base[0] += 1
            over_window_base[1] += f['roles'][c] == 'window'
    zm = 0.5 * (r['z0'] + r['z1'])
    joints.append(joint_distance(f, r['s'], zm))
    joints_base.append(joint_distance(f, random.uniform(f['a0'], f['a1']), zm))
S['position'] = {'over_window_pct': round(100.0 * over_window[1] / max(1, over_window[0]), 1),
                 'over_window_random_pct': round(100.0 * over_window_base[1] / max(1, over_window_base[0]), 1),
                 'to_module_joint_cm_p10_50_90': [round(pct(joints, q)) for q in (0.1, 0.5, 0.9)],
                 'to_module_joint_random_cm_p10_50_90': [round(pct(joints_base, q)) for q in (0.1, 0.5, 0.9)],
                 'within_30cm_of_joint_pct': round(100.0 * sum(1 for j in joints if j < 30.0) / max(1, len(joints)), 1),
                 'within_30cm_of_joint_random_pct': round(100.0 * sum(1 for j in joints_base if j < 30.0) / max(1, len(joints_base)), 1)}

# --- Stacks: runs on one line with gaps up to 2.5 m (tees, branches, brackets) as one riser ---------------------------
stacks = []
byline = collections.defaultdict(list)
for r in fr:
    byline[(r['face'], r['g'])].append(r)
for (fi, g), rs in byline.items():
    rs.sort(key=lambda r: (r['s'], r['z0']))
    used = [False] * len(rs)
    for i, r in enumerate(rs):
        if used[i]:
            continue
        line = [r]
        used[i] = True
        for j in range(i + 1, len(rs)):
            if not used[j] and abs(rs[j]['s'] - r['s']) <= 6.0 and abs(rs[j]['gap'] - r['gap']) <= 6.0:
                line.append(rs[j])
                used[j] = True
        line.sort(key=lambda q: q['z0'])
        cur = None
        for q in line:
            if cur and q['z0'] <= cur['z1'] + 250.0:
                cur['z1'] = max(cur['z1'], q['z1'])
            else:
                cur = {'face': fi, 'g': g, 's': q['s'], 'z0': q['z0'], 'z1': q['z1']}
                stacks.append(cur)
SL = [s['z1'] - s['z0'] for s in stacks]
S['stacks'] = {'count': len(stacks), 'length_m_p10_50_90': [round(pct(SL, q) / 100.0, 1) for q in (0.1, 0.5, 0.9)],
               'longer_than_8m_pct': round(100.0 * sum(1 for v in SL if v > 800.0) / max(1, len(SL)), 1),
               'reaching_face_top_pct': round(100.0 * sum(1 for s in stacks if F[s['face']]['z1'] - s['z1'] < 150.0) / max(1, len(stacks)), 1),
               'from_lowest_3m_pct': round(100.0 * sum(1 for s in stacks if s['z0'] - F[s['face']]['z0'] < 300.0) / max(1, len(stacks)), 1),
               'mid_height_as_share_of_face_p10_50_90': [round(pct([(0.5 * (s['z0'] + s['z1']) - F[s['face']]['z0']) / max(F[s['face']]['z1'] - F[s['face']]['z0'], 1.0) for s in stacks], q), 2) for q in (0.1, 0.5, 0.9)]}

# --- Street fronts: a kerb within 12 m in front of the face (either side), over at least a third of its length -------
kgrid = collections.defaultdict(list)
for p in kerb.values():
    kgrid[(int(p[0] // 1500), int(p[1] // 1500))].append(p)


def street_front(f):
    hits = set()
    steps = max(int((f['a1'] - f['a0']) / 300.0), 1)
    for k in range(steps):
        s = f['a0'] + (k + 0.5) * (f['a1'] - f['a0']) / steps
        x, y = f['u'][0] * s + f['n'][0] * f['plane'], f['u'][1] * s + f['n'][1] * f['plane']
        for dx in (-1, 0, 1):
            for dy in (-1, 0, 1):
                for p in kgrid.get((int(x // 1500) + dx, int(y // 1500) + dy), ()):
                    along = (p[0] - x) * f['u'][0] + (p[1] - y) * f['u'][1]
                    across = abs((p[0] - x) * f['n'][0] + (p[1] - y) * f['n'][1])
                    if abs(along) < 150.0 and across < 1200.0:
                        hits.add(k)
    return len(hits) >= max(1, steps / 3.0)


street = [street_front(f) for f in F]
with_any = set(with_runs)
ns = sum(street)
S['street_fronts'] = {'faces_on_a_street_pct': round(100.0 * ns / max(1, len(F)), 1),
                      'street_faces_with_risers_pct': round(100.0 * sum(1 for i, f in enumerate(F) if street[i] and i in with_any) / max(1, ns), 1),
                      'other_faces_with_risers_pct': round(100.0 * sum(1 for i, f in enumerate(F) if not street[i] and i in with_any) / max(1, len(F) - ns), 1),
                      'facade_pieces_on_street_faces_pct': round(100.0 * sum(1 for p in on if p['g'] in FACADE and street[p['face']]) / max(1, sum(1 for p in on if p['g'] in FACADE)), 1)}

# --- Samples for drawing: faces with several facade runs -------------------------------------------------------------
cands = sorted(with_runs, key=lambda fi: -with_runs[fi])[:40]
random.shuffle(cands)
samples = []
for fi in cands[:12]:
    f = F[fi]

    def proj(P, f=f):
        return (P[0] * f['u'][0] + P[1] * f['u'][1], P[2])

    samples.append({'a0': f['a0'], 'a1': f['a1'], 'z0': f['z0'], 'z1': f['z1'], 'cells': f['cells'],
                    'pieces': [proj(pipes[pi]['A']) + proj(pipes[pi]['B']) + (pipes[pi]['dia'], pipes[pi]['g'], pipes[pi]['kind'], round(pipes[pi]['gap']))
                               for pi in f['pipes']],
                    'v': [(r['s'], r['z0'], r['z1'], r['dia'], r['g']) for r in vruns if r['face'] == fi],
                    'h': [(r['s0'], r['s1'], r['z'], r['dia'], r['g']) for r in hruns if r['face'] == fi],
                    'acs': f['acs']})

for k, v in S.items():
    print(k, json.dumps(v, ensure_ascii=False))
json.dump({'summary': S, 'samples': samples}, open('nc_pipes.json', 'w'))
print('wrote nc_pipes.json')
