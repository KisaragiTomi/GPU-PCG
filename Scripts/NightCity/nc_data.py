# Night City's building kit cut into faces, shared by nc_facevariety.py and nc_links.py. From the data folder (the current one):
# the kit's meshes (nc_rank.json, without the megabuildings and bridges), their bounds (nc_mesh_bounds.json), the catalogue's depot
# paths (nc_catalog.csv), and every placed piece (nc_instances.csv, nc_chunks.csv) sorted into the wall, window and door cells big
# enough to count (90 cm wide, 1.5 m high), the other kit pieces and the dressing a facade can carry (dressing()). A face is the cells
# on one plane (5 degree directions, 1 m plane buckets, neighbouring buckets merged), contiguous along it (gaps under 1 m), at least
# 6 m long, 8 m high and 6 cells.
import collections
import csv
import json
import math
import types

BS = chr(92)
CELL_ROLES = ('wall', 'window', 'door')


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


def load():
    """The kit, its cells, the other pieces and the faces, from the current folder. Prints how many of each (cell, kit and dressing
    meshes; cells and other pieces; faces) as it goes."""
    bounds = json.load(open('nc_mesh_bounds.json'))
    rank = json.load(open('nc_rank.json', encoding='utf-8'))
    info = {r['asset']: r for r in rank['all'] if 'megabuilding' not in r['kit'] and 'bridge' not in r['name']}
    cat = {}
    with open('nc_catalog.csv', encoding='utf-8') as f:
        rd = csv.reader(f)
        next(rd)
        for row in rd:
            cat[row[0]] = row[2].lower()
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

    return types.SimpleNamespace(bounds=bounds, rank=rank, info=info, cat=cat, kit_assets=kit_assets, cells_assets=cells_assets, dress=dress,
                                 cells=cells, others=others, F=F)
