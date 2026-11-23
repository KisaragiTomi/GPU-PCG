# Night City's pipe pieces for nc_pipes.py: the meshes under decoration\industrial\pipes (nc_catalog.csv; not proxies or
# destroyed ones) with their family and piece -> nc_pipe_meshes.json, and every instance of them with its full orientation
# -> nc_pipe_rot.csv (mesh, actor, x, y, z, its unit X and Z, its axis scales). nc_instances.csv and nc_chunks.csv keep only the
# yaw, which says nothing of a pipe stood on end, so the NightCity_WP external actors are read again with nc_chunks.py's and
# nc_instances.py's parsers, keeping the pipes only. Argument: the data folder (nc_catalog.csv, nc_instances.csv), else this
# script's folder. A few minutes with 8 processes.
import csv
import json
import os
import re
import struct
import sys
from concurrent.futures import ProcessPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import nc_chunks
import nc_instances

BS = chr(92)
PIPES = set()


def pipe_meshes():
    """mesh -> [family, piece]."""
    out = {}
    with open('nc_catalog.csv', encoding='utf-8') as f:
        rd = csv.reader(f)
        next(rd)
        for row in rd:
            d = row[2]
            if not d:
                continue
            p = d.split(BS)
            dl = d.lower()
            if 'proxy' in dl or '_dst' in dl or 'destruction' in dl or 'destroyed' in dl:
                continue
            if len(p) > 5 and p[1] == 'environment' and p[2] == 'decoration' and p[3] == 'industrial' and p[4] == 'pipes':
                out[row[0]] = [p[5], re.sub(r'_\d+_\d_\.mesh$|\.mesh$', '', p[-1])]
    return out


def axes(f, r):
    return (round(f[0] / r[0], 4), round(f[1] / r[0], 4), round(f[2] / r[0], 4), round(f[8] / r[2], 4), round(f[9] / r[2], 4), round(f[10] / r[2], 4))


def init(pipes):
    PIPES.update(pipes)


def scan_chunk(path):
    """A region chunk's runs of instance matrices, each matched to its component's mesh (nc_chunks.scan), the pipes' kept whole."""
    d = open(path, 'rb').read()
    names, after = nc_chunks.name_map(d)
    if not names or 'StaticMesh' not in names:
        return []
    table = nc_chunks.imports(d, names, after)
    if not table:
        return []
    (ox, oy, oz), _ = nc_chunks.root_location(d, names)
    sm_name = struct.pack('<i', names.index('StaticMesh'))
    out, end = [], len(d)
    name = os.path.relpath(path, nc_chunks.ROOT).replace('\\', '/')
    for m in re.finditer(re.escape(nc_chunks.ONE), d):
        o = m.start() - 120
        if o < 0 or (out and o < out[-1][0]) or nc_chunks.valid(d, o) is None:
            continue
        n = struct.unpack_from('<i', d, o - 4)[0]
        if n <= 0 or o + n * 128 > end:
            continue
        run = [nc_chunks.valid(d, o + i * 128) for i in range(n)]
        if any(v is None for v in run):
            continue
        mesh = None
        p = d.rfind(sm_name, 0, o)
        while p >= 0 and mesh is None:
            for q in range(p + 8, min(p + 64, o) - 3):
                v = struct.unpack_from('<i', d, q)[0]
                if v in table:
                    mesh = table[v]
                    break
            if mesh is None:
                p = d.rfind(sm_name, 0, p)
        out.append((o + n * 128, mesh, run))
    rows = []
    for _, mesh, run in out:
        if mesh in PIPES:
            for f, r in run:
                rows.append((mesh, name, round(ox + f[12], 1), round(oy + f[13], 1), round(oz + f[14], 1)) + axes(f, r) + (round(r[0], 4), round(r[1], 4), round(r[2], 4)))
    return rows


def scan_actor(path):
    """A one-mesh HISM actor's run of instance matrices (nc_instances.scan), if its mesh is a pipe."""
    d = open(path, 'rb').read()
    meshes = sorted({m.decode() for m in nc_instances.MESH.findall(d)})
    if len(meshes) != 1 or meshes[0] not in PIPES:
        return []
    best = []
    for m in re.finditer(re.escape(nc_instances.ONE), d):
        o = m.start() - 120
        if nc_instances.valid(d, o) is None:
            continue
        n = struct.unpack_from('<i', d, o - 4)[0] if o >= 4 else 0
        if n <= 0 or o + n * 128 > len(d):
            continue
        run = []
        for i in range(n):
            v = nc_instances.valid(d, o + i * 128)
            if v is None:
                run = []
                break
            run.append(v)
        if len(run) > len(best):
            best = run
        if best:
            break
    name = os.path.relpath(path, nc_instances.ROOT).replace('\\', '/')
    return [(meshes[0], name, round(f[12], 1), round(f[13], 1), round(f[14], 1)) + axes(f, r) + (round(r[0], 4), round(r[1], 4), round(r[2], 4)) for f, r in best]


if __name__ == '__main__':
    os.chdir(sys.argv[1] if len(sys.argv) > 1 else HERE)
    meshes = pipe_meshes()
    json.dump(meshes, open('nc_pipe_meshes.json', 'w'))
    PIPES.update(meshes)
    chunk_actors, single_actors = set(), set()
    with open('nc_instances.csv', encoding='utf-8') as f:
        next(f)
        for line in f:
            mesh, actor = line.split(',', 2)[:2]
            if '|' in mesh:
                chunk_actors.add(actor)
            elif mesh in PIPES:
                single_actors.add(actor)
    total = 0
    with open('nc_pipe_rot.csv', 'w', newline='', encoding='utf-8') as fo, ProcessPoolExecutor(8, initializer=init, initargs=(set(meshes),)) as pool:
        w = csv.writer(fo)
        w.writerow(['mesh', 'actor', 'x', 'y', 'z', 'xx', 'xy', 'xz', 'zx', 'zy', 'zz', 'sx', 'sy', 'sz'])
        for rows in pool.map(scan_actor, [os.path.join(nc_instances.ROOT, a.replace('/', '\\')) for a in sorted(single_actors)], chunksize=16):
            w.writerows(rows)
            total += len(rows)
        for rows in pool.map(scan_chunk, [os.path.join(nc_chunks.ROOT, a.replace('/', '\\')) for a in sorted(chunk_actors)], chunksize=32):
            w.writerows(rows)
            total += len(rows)
    print(len(meshes), 'pipe meshes;', len(single_actors), 'one-mesh actors and', len(chunk_actors), 'chunks;', total, 'instances')
