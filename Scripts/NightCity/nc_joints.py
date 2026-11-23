# Whether Night City's facade modules fit where they meet: every pair of wall / window / door cells side by side on one
# facade (along it, touching within 30 cm, overlapping in height by half) and every pair stacked one on the other, split
# into the same mesh, the same kit and two different kits. For each pair: do the storey lines meet (bottom and top within
# 5 cm), do the faces line up (the outer side of the two boxes, the pivots), and is the joint covered by a pillar, corner
# or trim piece. Cells of both turns (yaw and yaw + 180) on one plane count as one facade; the outer side of a facade is
# the one away from its building's roof tiles and floor / ceiling tiles.
# Argument: the data folder (nc_catalog.csv, nc_instances.csv, nc_chunks.csv, nc_rank.json, nc_mesh_bounds.json).
# Writes nc_joints.json.
import bisect
import collections
import json
import math
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
os.chdir(sys.argv[1] if len(sys.argv) > 1 else HERE)

bounds = json.load(open('nc_mesh_bounds.json'))
rank = json.load(open('nc_rank.json', encoding='utf-8'))
info = {r['asset']: r for r in rank['all'] if 'megabuilding' not in r['kit'] and 'bridge' not in r['name'] and r['asset'] in bounds}
CELL_ROLES = ('wall', 'window', 'door')
COVER_ROLES = ('pillar', 'corner_convex', 'corner_concave', 'other')
INSIDE_ROLES = ('roof', 'floor')

cells = []      # dicts
pieces = []     # (cx, cy, yaw, hx, hy, z0, z1, role, kit)
for fname in ('nc_instances.csv', 'nc_chunks.csv'):
    with open(fname, encoding='utf-8') as f:
        next(f)
        for line in f:
            a = line[:19]
            r = info.get(a)
            if r is None:
                continue
            p = line.rstrip().split(',')
            x, y, z, yaw, sx, sy, sz = (float(v) for v in p[2:9])
            b = bounds[a]
            role = r['role']
            if role in CELL_ROLES:
                w = (b[3] - b[0]) * abs(sx)
                h = (b[5] - b[2]) * abs(sz)
                th = (b[4] - b[1]) * abs(sy)
                if w >= 90 and h >= 150 and th <= 150:
                    yq = int(round(yaw / 5.0)) % 72
                    ax = yq % 36
                    sg = 1.0 if yq < 36 else -1.0
                    t = math.radians(ax * 5.0)
                    ux, uy, nx, ny = math.cos(t), math.sin(t), -math.sin(t), math.cos(t)
                    s, pl = x * ux + y * uy, x * nx + y * ny
                    a0, a1 = sorted((s + sg * b[0] * sx, s + sg * b[3] * sx))
                    p0, p1 = sorted((pl + sg * b[1] * sy, pl + sg * b[4] * sy))
                    z0, z1 = sorted((z + b[2] * sz, z + b[5] * sz))
                    ly0, ly1 = sorted((b[1] * sy, b[4] * sy))
                    cells.append({'a': a, 'kit': r['kit'], 'role': role, 'ax': ax, 'sg': sg, 'a0': a0, 'a1': a1, 'p0': p0, 'p1': p1,
                                  'pv': pl, 'z0': z0, 'z1': z1, 'x': x, 'y': y, 'yaw': yaw, 'ly0': ly0, 'ly1': ly1})
                    continue
            if role in COVER_ROLES or role in INSIDE_ROLES:
                c, s_ = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
                lcx, lcy = (b[0] + b[3]) * 0.5 * sx, (b[1] + b[4]) * 0.5 * sy
                z0, z1 = sorted((z + b[2] * sz, z + b[5] * sz))
                pieces.append((x + lcx * c - lcy * s_, y + lcx * s_ + lcy * c, yaw, (b[3] - b[0]) * 0.5 * abs(sx), (b[4] - b[1]) * 0.5 * abs(sy),
                               z0, z1, role, r['kit']))
print('cells', len(cells), 'pieces', len(pieces))

G = 800.0
pgrid = collections.defaultdict(list)
for i, q in enumerate(pieces):
    pgrid[(int(q[0] // G), int(q[1] // G))].append(i)


def pieces_near(x, y, r):
    for gx in range(int((x - r) // G), int((x + r) // G) + 1):
        for gy in range(int((y - r) // G), int((y + r) // G) + 1):
            yield from pgrid.get((gx, gy), ())


def in_frame(q, ax):
    """A piece's centre and half sizes along and across facade axis ax."""
    t = math.radians(ax * 5.0)
    ux, uy, nx, ny = math.cos(t), math.sin(t), -math.sin(t), math.cos(t)
    d = math.radians(q[2]) - t
    cd, sd = abs(math.cos(d)), abs(math.sin(d))
    return q[0] * ux + q[1] * uy, q[0] * nx + q[1] * ny, q[3] * cd + q[4] * sd, q[3] * sd + q[4] * cd


# Facades: cells on one axis, runs along it in 1 m plane buckets (gaps under 1 m), runs in neighbouring buckets that overlap merged.
lines = collections.defaultdict(list)
for i, c in enumerate(cells):
    lines[(c['ax'], int(math.floor(c['pv'] / 100.0)))].append(i)
runs = []
for key, ids in lines.items():
    ids.sort(key=lambda i: cells[i]['a0'])
    cur = None
    for i in ids:
        c = cells[i]
        if cur is not None and c['a0'] <= cur[2] + 100.0:
            cur[2] = max(cur[2], c['a1'])
            cur[3].append(i)
        else:
            cur = [key, c['a0'], c['a1'], [i]]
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
for (ax, pb), rs in by_key.items():
    for q in by_key.get((ax, pb + 1), []):
        for r in rs:
            if runs[q][1] <= runs[r][2] + 100.0 and runs[r][1] <= runs[q][2] + 100.0:
                ra, rb = find(r), find(q)
                if ra != rb:
                    parent[ra] = rb
faces = collections.defaultdict(list)
for r, run in enumerate(runs):
    faces[find(r)].extend(run[3])
faces = [ids for ids in faces.values() if len(ids) >= 2]
print('facades', len(faces))

# Outer side of each facade: away from roof and floor / ceiling tiles near it (0.5-10 m from its plane, within its span).
outer_of = {}
known = 0
for fi, ids in enumerate(faces):
    ax = cells[ids[0]]['ax']
    a0 = min(cells[i]['a0'] for i in ids)
    a1 = max(cells[i]['a1'] for i in ids)
    z0 = min(cells[i]['z0'] for i in ids)
    z1 = max(cells[i]['z1'] for i in ids)
    pv = sum(cells[i]['pv'] for i in ids) / len(ids)
    t = math.radians(ax * 5.0)
    ux, uy, nx, ny = math.cos(t), math.sin(t), -math.sin(t), math.cos(t)
    mid = (a0 + a1) * 0.5
    cx, cy = ux * mid + nx * pv, uy * mid + ny * pv
    votes = [0, 0]
    seen = set()
    for qi in pieces_near(cx, cy, min((a1 - a0) * 0.5 + 1000, 5000)):
        if qi in seen:
            continue
        seen.add(qi)
        q = pieces[qi]
        if q[7] not in INSIDE_ROLES or q[5] > z1 + 300 or q[6] < z0 - 100:
            continue
        s, p, rs, rp = in_frame(q, ax)
        if s < a0 or s > a1:
            continue
        d = p - pv
        if 50 <= abs(d) <= 1000:
            votes[d > 0] += 1
    if votes[0] != votes[1]:
        outer_of[fi] = -1.0 if votes[1] > votes[0] else 1.0      # roofs on + side: outside is -
        known += 1
print('facades with a known outer side', known)


def planes(ci, cj):
    """The pivots' planes and the boxes' faces (min, max) of both cells across the facade, in the first cell's own frame
    (its true yaw, the facade's sign): the 5-degree facade axis would put up to 13 cm of slant into a 3 m bay."""
    t = math.radians(ci['yaw'])
    nx, ny = -math.sin(t) * ci['sg'], math.cos(t) * ci['sg']
    out = []
    for c in (ci, cj):
        tc = math.radians(c['yaw'])
        s = 1.0 if (-math.sin(tc) * nx + math.cos(tc) * ny) >= 0.0 else -1.0
        pv = c['x'] * nx + c['y'] * ny
        lo, hi = sorted((s * c['ly0'], s * c['ly1']))
        out.append((pv, pv + lo, pv + hi))
    return out


def family(kit):
    return 'common/backwall' if kit.startswith('architecture/common') else '_'.join(kit.split('_')[:2])


def near_pieces(ax, s_j, p_j, roles, zb, zt, s_half, p_reach, need):
    """Roles of pieces of the given roles at along s_j (within s_half), within p_reach of plane p_j, covering need of zb..zt."""
    t = math.radians(ax * 5.0)
    ux, uy, nx, ny = math.cos(t), math.sin(t), -math.sin(t), math.cos(t)
    x, y = ux * s_j + nx * p_j, uy * s_j + ny * p_j
    found = set()
    for qi in pieces_near(x, y, 400 + s_half):
        q = pieces[qi]
        if q[7] not in roles:
            continue
        if min(q[6], zt) - max(q[5], zb) < need * (zt - zb):
            continue
        s, p, rs, rp = in_frame(q, ax)
        if abs(s - s_j) <= rs + s_half and abs(p - p_j) <= rp + p_reach:
            found.add(q[7])
    return found


def cls(ci, cj):
    if ci['a'] == cj['a']:
        return 'same mesh'
    if ci['kit'] == cj['kit']:
        return 'same kit'
    if family(ci['kit']) == family(cj['kit']):
        return 'two kits, one family'
    return 'two kits, two families'


CLASSES = ('same mesh', 'same kit', 'two kits, one family', 'two kits, two families')
random.seed(5)
samples = []    # joints between two kits, a reservoir: (facade, left cell, right cell, outer step)
H = collections.defaultdict(lambda: collections.defaultdict(list))
V = collections.defaultdict(lambda: collections.defaultdict(list))
pairs = collections.defaultdict(lambda: collections.defaultdict(list))
for fi, ids in enumerate(faces):
    side = outer_of.get(fi)
    ax = cells[ids[0]]['ax']
    ids.sort(key=lambda i: cells[i]['a0'])
    starts = [cells[i]['a0'] for i in ids]
    for i in ids:
        ci = cells[i]
        # Side by side: the next cell along that starts where this one ends.
        k = bisect.bisect_left(starts, ci['a1'] - 30)
        best = None
        while k < len(ids) and starts[k] <= ci['a1'] + 30:
            j = ids[k]
            k += 1
            if j == i:
                continue
            cj = cells[j]
            ov = min(ci['z1'], cj['z1']) - max(ci['z0'], cj['z0'])
            if ov < 0.5 * min(ci['z1'] - ci['z0'], cj['z1'] - cj['z0']) or abs(ci['pv'] - cj['pv']) > 150:
                continue
            if best is None or abs(cj['a0'] - ci['a1']) < abs(cells[best]['a0'] - ci['a1']):
                best = j
        if best is not None:
            cj = cells[best]
            k_ = cls(ci, cj)
            st = H[k_]
            (pvi, loi, hii), (pvj, loj, hij) = planes(ci, cj)
            st['dz0'].append(abs(ci['z0'] - cj['z0']))
            st['dz1'].append(abs(ci['z1'] - cj['z1']))
            st['dpv'].append(abs(pvi - pvj))
            st['gap'].append(cj['a0'] - ci['a1'])
            st['dth'].append(abs((hii - loi) - (hij - loj)))
            dout = None
            if side is not None:
                dout = abs(hii - hij) if side > 0 else abs(loi - loj)
                st['dout'].append(dout)
                st['din'].append(abs(loi - loj) if side > 0 else abs(hii - hij))
            st['dany'].append(min(abs(hii - hij), abs(loi - loj)))
            cov = None
            if len(st['cover']) < 30000:
                zb, zt = max(ci['z0'], cj['z0']), min(ci['z1'], cj['z1'])
                cov = tuple(sorted(near_pieces(ax, (ci['a1'] + cj['a0']) * 0.5, (pvi + pvj) * 0.5, COVER_ROLES, zb, zt, 10, 100, 0.5)))
                st['cover'].append(cov)
            if k_.startswith('two kits'):
                if len(samples) < 400:
                    samples.append((fi, i, best, dout))
                elif random.random() < 400.0 / (len(H['two kits, one family']['dz0']) + len(H['two kits, two families']['dz0'])):
                    samples[random.randrange(400)] = (fi, i, best, dout)
                key = ' | '.join(sorted((ci['kit'], cj['kit'])))
                pr = pairs[key]
                pr['dz'].append(max(abs(ci['z0'] - cj['z0']), abs(ci['z1'] - cj['z1'])))
                if dout is not None:
                    pr['dout'].append(dout)
                if cov is not None:
                    pr['cover'].append(bool(cov))
    # Stacked: the cell right above that overlaps this one along by half.
    zs = sorted(ids, key=lambda i: cells[i]['z0'])
    z0s = [cells[i]['z0'] for i in zs]
    for i in ids:
        ci = cells[i]
        k = bisect.bisect_left(z0s, ci['z1'] - 30)
        best = None
        bov = 0.0
        while k < len(zs) and z0s[k] <= ci['z1'] + 30:
            j = zs[k]
            k += 1
            if j == i:
                continue
            cj = cells[j]
            ov = min(ci['a1'], cj['a1']) - max(ci['a0'], cj['a0'])
            if ov >= 0.5 * min(ci['a1'] - ci['a0'], cj['a1'] - cj['a0']) and ov > bov:
                best, bov = j, ov
        if best is not None:
            cj = cells[best]
            k_ = cls(ci, cj)
            st = V[k_]
            (pvi, loi, hii), (pvj, loj, hij) = planes(ci, cj)
            st['da'].append(max(abs(ci['a0'] - cj['a0']), abs(ci['a1'] - cj['a1'])))
            st['dw'].append(abs((ci['a1'] - ci['a0']) - (cj['a1'] - cj['a0'])))
            st['gapz'].append(cj['z0'] - ci['z1'])
            st['dpv'].append(abs(pvi - pvj))
            if side is not None:
                st['dout'].append(abs(hii - hij) if side > 0 else abs(loi - loj))
            if k_ != 'same mesh' and len(st['band']) < 30000:
                zj = (ci['z1'] + cj['z0']) * 0.5
                a0, a1 = max(ci['a0'], cj['a0']), min(ci['a1'], cj['a1'])
                st['band'].append(tuple(sorted(near_pieces(ax, (a0 + a1) * 0.5, (pvi + pvj) * 0.5, ('parapet', 'other', 'floor', 'roof'),
                                                           zj - 30, zj + 30, (a1 - a0) * 0.25, 150, 0.0))))


def share(v, f):
    return round(sum(1 for x in v if f(x)) / len(v), 3) if v else None


def pct(v, qs=(0.5, 0.9)):
    v = sorted(v)
    return [round(v[min(len(v) - 1, int(q * len(v)))], 1) for q in qs] if v else []


out = {'cells': len(cells), 'facades': len(faces), 'facades_outer_known': known, 'side_by_side': {}, 'stacked': {}, 'kit_pairs': []}
for k in CLASSES:
    st = H[k]
    n = len(st['dz0'])
    cov = collections.Counter(r for c in st['cover'] for r in c)
    out['side_by_side'][k] = {
        'joints': n,
        'storey_lines_meet': share(list(zip(st['dz0'], st['dz1'])), lambda d: d[0] <= 5 and d[1] <= 5),
        'bottoms_meet': share(st['dz0'], lambda d: d <= 5),
        'pivots_in_line_3cm': share(st['dpv'], lambda d: d <= 3),
        'outer_in_line_3cm': share(st['dout'], lambda d: d <= 3),
        'outer_step_cm_p50_p90': pct(st['dout']),
        'outer_step_over_30cm': share(st['dout'], lambda d: d > 30),
        'inner_in_line_3cm': share(st['din'], lambda d: d <= 3),
        'one_face_in_line_3cm': share(st['dany'], lambda d: d <= 3),
        'thickness_same_3cm': share(st['dth'], lambda d: d <= 3),
        'gap_cm_p50_p90': pct(st['gap']),
        'covered': share(st['cover'], lambda c: bool(c)),
        'covered_by': {r: round(v / max(1, len(st['cover'])), 3) for r, v in cov.most_common()},
    }
for k in CLASSES:
    st = V[k]
    band = collections.Counter(r for c in st['band'] for r in c)
    out['stacked'][k] = {
        'joints': len(st['da']),
        'edges_meet_5cm': share(st['da'], lambda d: d <= 5),
        'same_width_5cm': share(st['dw'], lambda d: d <= 5),
        'touch_5cm': share(st['gapz'], lambda d: abs(d) <= 5),
        'pivots_in_line_3cm': share(st['dpv'], lambda d: d <= 3),
        'outer_in_line_3cm': share(st['dout'], lambda d: d <= 3),
        'outer_step_cm_p50_p90': pct(st['dout']),
        'band_at_joint': share(st['band'], lambda c: bool(c)),
        'band_by': {r: round(v / max(1, len(st['band'])), 3) for r, v in band.most_common()},
    }
for key, pr in sorted(pairs.items(), key=lambda kv: -len(kv[1]['dz']))[:25]:
    out['kit_pairs'].append({'kits': key, 'joints': len(pr['dz']), 'storey_lines_meet': share(pr['dz'], lambda d: d <= 5),
                             'outer_in_line_3cm': share(pr['dout'], lambda d: d <= 3), 'covered': share(pr['cover'], lambda c: c)})
print(json.dumps(out, indent=1, ensure_ascii=False))
json.dump(out, open('nc_joints.json', 'w', encoding='utf-8'), indent=1, ensure_ascii=False)

# The sampled joints with the facade's cells 12 m either side, for nc_joints_draw.py: along / height in metres from the joint.
S = []
for fi, i, j, dout in samples:
    ci, cj = cells[i], cells[j]
    s0 = (ci['a1'] + cj['a0']) * 0.5
    zb = min(ci['z0'], cj['z0'])
    near = []
    for k in faces[fi]:
        c = cells[k]
        if c['a1'] < s0 - 1200 or c['a0'] > s0 + 1200:
            continue
        (pv0, lo0, hi0), (pv1, lo1, hi1) = planes(ci, c)
        near.append((round((c['a0'] - s0) / 100.0, 2), round((c['a1'] - s0) / 100.0, 2), round((c['z0'] - zb) / 100.0, 2),
                     round((c['z1'] - zb) / 100.0, 2), c['kit'], round(hi1 - hi0, 1), round(lo1 - lo0, 1)))
    S.append({'kits': [ci['kit'], cj['kit']], 'class': cls(ci, cj), 'outer_step': dout, 'side': outer_of.get(fi), 'cells': near,
              'joint_z': [round((max(ci['z0'], cj['z0']) - zb) / 100.0, 2), round((min(ci['z1'], cj['z1']) - zb) / 100.0, 2)],
              'dz': [round(cj['z0'] - ci['z0'], 1), round(cj['z1'] - ci['z1'], 1)]})
json.dump(S, open('nc_joints_samples.json', 'w', encoding='utf-8'), ensure_ascii=False)
