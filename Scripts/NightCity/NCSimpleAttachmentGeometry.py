"""Contact patches and connection frames for the 37 authored NC props; no UE dependency.

Loads only geometry definitions from MakeNCSimpleProps, never its asset/level entry point.
Contact polygons are unions of exposed supporting faces, not bounds or collision footprints.
"""
import ast
import math
from pathlib import Path

EPS = 1e-6


def definitions():
    path = Path(__file__).with_name('MakeNCSimpleProps.py')
    tree = ast.parse(path.read_text(encoding='utf-8-sig'))
    tree.body = [n for n in tree.body if isinstance(n, (ast.FunctionDef, ast.ClassDef)) or
                 (isinstance(n, ast.Assign) and any(isinstance(t, ast.Name) and t.id in ('C', 'PROPS') for t in n.targets))]
    env = dict(math=math, MATTE=0.0, METAL=0.5, GLOW=1.0)
    exec(compile(tree, str(path), 'exec'), env)
    return env


def dot(a, b):
    return sum(x*y for x, y in zip(a, b))


def sub(a, b):
    return tuple(x-y for x, y in zip(a, b))


def cross(a, b):
    return (a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0])


def turn(a, b, c):
    return (b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0])


def area(poly):
    return sum(p[0]*q[1]-p[1]*q[0] for p, q in zip(poly, poly[1:]+poly[:1]))/2


def clean(poly):
    out = []
    for p in poly:
        if not out or max(abs(x-y) for x, y in zip(p, out[-1])) > EPS:
            out.append(tuple(p))
    if len(out) > 1 and max(abs(x-y) for x, y in zip(out[0], out[-1])) < EPS:
        out.pop()
    changed = True
    while changed and len(out) > 3:
        changed = False
        for i in range(len(out)):
            if abs(turn(out[i-1], out[i], out[(i+1) % len(out)])) < EPS:
                out.pop(i)
                changed = True
                break
    if len(out) < 3 or abs(area(out)) < EPS:
        return []
    return out if area(out) > 0 else list(reversed(out))


def clip(poly, a, b, inside=True):
    """Clip a convex polygon by an oriented line."""
    if not poly:
        return []
    result = []
    for p, q in zip(poly, poly[1:]+poly[:1]):
        dp, dq = turn(a, b, p), turn(a, b, q)
        if not inside:
            dp, dq = -dp, -dq
        pin, qin = dp >= -EPS, dq >= -EPS
        if pin:
            result.append(p)
        if pin != qin:
            t = dp/(dp-dq)
            result.append(tuple(p[k]+t*(q[k]-p[k]) for k in range(2)))
    return clean(result)


def intersect(p, q):
    for a, b in zip(q, q[1:]+q[:1]):
        p = clip(p, a, b)
    return p


def subtract(p, q):
    """Convex P minus convex Q as disjoint convex fragments."""
    remaining, result = p, []
    for a, b in zip(q, q[1:]+q[:1]):
        outside = clip(remaining, a, b, False)
        if outside:
            result.append(outside)
        remaining = clip(remaining, a, b)
        if not remaining:
            break
    return result


def union(polygons):
    result = []
    for poly in polygons:
        pieces = [clean(poly)] if clean(poly) else []
        for earlier in result:
            pieces = [part for p in pieces for part in subtract(p, earlier)]
        result += pieces
    return result


def plane_faces(prop, normal, offset):
    """Actual face polygons in source space on dot(P, normal) = offset."""
    return [pts for pts, n, _ in prop.faces if dot(n, normal) > 0.999 and
            all(abs(dot(p, normal)-offset) < EPS for p in pts)]


def bracket_support(prop):
    result = []
    for poly in plane_faces(prop, (0, 0, 1), 0):
        # Upright occupies Y=0..2; its upper screw blocks extend to Y=3 above the arms.
        clipped = clip(clean([(p[0], p[1]) for p in poly]), (-1000, 3), (1000, 3))
        if clipped:
            result.append([(p[0], p[1], 0) for p in clipped])
    return result


def anchor(label, role, family, normal, up, polys, origin=None, note=''):
    points = [p for poly in polys for p in poly]
    assert points, (label, 'no supporting faces')
    if origin is None:
        origin = tuple((min(p[k] for p in points)+max(p[k] for p in points))/2 for k in range(3))
    yaxis = cross(up, normal)
    polygons = union([[(dot(sub(p, origin), yaxis), dot(sub(p, origin), up)) for p in poly] for poly in polys])
    vertices, triangles, indices = [], [], {}
    for poly in polygons:
        ids = []
        for p in poly:
            key = tuple(round(x, 7) for x in p)
            if key not in indices:
                indices[key] = len(vertices)
                vertices.append(p)
            ids.append(indices[key])
        triangles += [(ids[0], ids[k], ids[k+1]) for k in range(1, len(ids)-1)]
    assert triangles, label
    for a, b, c in triangles:
        assert turn(vertices[a], vertices[b], vertices[c]) > EPS
    for i, p in enumerate(polygons):
        assert all(abs(area(intersect(p, q))) < 1e-4 for q in polygons[:i]), label
    assert all(abs(dot(sub(p, origin), normal)) < EPS for p in points), label
    return dict(label=label, role=role, interface=family, origin=origin, normal=normal, up=up,
                vertices=vertices, triangles=triangles, area_cm2=sum(area(p) for p in polygons), note=note)


def source_points(a):
    yaxis = cross(a['up'], a['normal'])
    return [tuple(a['origin'][k]+p[0]*yaxis[k]+p[1]*a['up'][k] for k in range(3)) for p in a['vertices']]


def check_exposure(row):
    """Reject contacts occluded by another part of the same prop along their outward direction.

    Ten interior samples per contact triangle, including near-edge and near-vertex probes;
    source faces retain their separate closed-part topology.
    This catches e.g. a bracket arm's top hidden inside its upright, which a normal test alone misses.
    """
    source = [(pts[0], pts[k], pts[k+1]) for pts, _, _ in row['source_faces'] for k in range(1, len(pts)-1)]
    for a in row['anchors']:
        direction, points = a['normal'], source_points(a)
        for tri in a['triangles']:
            for weights in ((1/3, 1/3, 1/3), (.8, .1, .1), (.1, .8, .1), (.1, .1, .8),
                            (.99998, .00001, .00001), (.00001, .99998, .00001), (.00001, .00001, .99998),
                            (.49999, .49999, .00002), (.49999, .00002, .49999), (.00002, .49999, .49999)):
                p = tuple(sum(weights[j]*points[tri[j]][k] for j in range(3)) for k in range(3))
                for q0, q1, q2 in source:
                    e1, e2 = sub(q1, q0), sub(q2, q0)
                    h = cross(direction, e2)
                    determinant = dot(e1, h)
                    if abs(determinant) < EPS:
                        continue
                    s = sub(p, q0)
                    u = dot(s, h)/determinant
                    if u < -EPS or u > 1+EPS:
                        continue
                    q = cross(s, e1)
                    v = dot(direction, q)/determinant
                    distance = dot(e2, q)/determinant
                    assert not (v >= -EPS and u+v <= 1+EPS and distance > .01), (
                        row['name'], a['label'], 'contact hidden by its own mesh', p, distance)


def specs():
    env = definitions()
    props = {name: maker() for name, (maker, _, _) in env['PROPS'].items()}
    down, up, front, back = (0, 0, -1), (0, 0, 1), (0, 1, 0), (0, -1, 0)
    body_bracket = {'AC_D_W83':'AC_Bracket_W88', 'AC_A_W142':'AC_Bracket_W88', 'AC_E_W150':'AC_Bracket_W138'}
    result = []
    for name, (_, where, _) in env['PROPS'].items():
        prop, anchors, notes = props[name], [], []
        all_points = [p for face, _, _ in prop.faces for p in face]
        if name in body_bracket:
            bracket = body_bracket[name]
            family = 'NCSimple.AC.' + bracket.removeprefix('AC_')
            body_faces = [[(p[0], p[1]) for p in poly] for poly in plane_faces(prop, down, 0)]
            bearing = []
            for poly in bracket_support(props[bracket]):
                for body in body_faces:
                    # Body moves +1 cm in Y to clear the upper screw blocks ending at Y=3.
                    piece = intersect(clean([(p[0], p[1]-1) for p in poly]), clean(body))
                    if piece:
                        bearing.append([(p[0], p[1], 0) for p in piece])
            anchors.append(anchor('BracketPlug', 'Plug', family, down, front, bearing, (0, 0, 0)))
            notes.append('Requires ' + bracket + '; only the bracket carries a wall mount. Body translates +1 cm in Y to clear the upright screw blocks; refrigerant pipe ends then stop 1 cm off the wall.')
        else:
            normal = back if where == 'wall' else up if where == 'hanging' else down
            axis_up = up if where == 'wall' else front
            offset = max(dot(p, normal) for p in all_points)
            polys = plane_faces(prop, normal, offset)
            label = {'wall':'WallMount', 'hanging':'CeilingMount', 'roof':'RoofMount', 'ground':'GroundMount'}[where]
            if name == 'Cart_Food_W230':
                # Authored polygonal wheels bottom out above the two legs. Include their projected contact faces,
                # explicitly retaining PendingReview instead of pretending the model has four coplanar supports.
                wheel_faces = [pts for pts, n, _ in prop.faces if dot(n, down) > 0.999 and
                               max(p[2] for p in pts) < 3 and min(p[2] for p in pts) > EPS]
                polys += [[(p[0], p[1], 0) for p in face] for face in wheel_faces]
                assert wheel_faces, 'Cart wheel gap assumption changed'
                notes.append('Pending: polygonal wheel bottoms are {:.4f} cm above the feet. Wheel contacts are projected to Z=0; fix/review wheel support before Ready.'.format(wheel_faces[0][0][2]))
            anchors.append(anchor(label, 'SurfaceMount', 'Surface.' + where.title(), normal, axis_up, polys))
            if abs(offset) > EPS and where in ('ground', 'roof'):
                notes.append('Actual bottom plane Z={:.6f} cm; LocalFrame includes it, so alignment removes the source pivot gap.'.format(-offset))
        if name.startswith('AC_Bracket_'):
            anchors.append(anchor('BodySocket', 'Socket', 'NCSimple.AC.'+name.removeprefix('AC_'), up, front,
                                  bracket_support(prop), (0, 1, 0)))
        if name in ('Vent_Duct_W48', 'Pipe_Drain_H400', 'Pipe_Bundle_H400'):
            height = 100 if name == 'Vent_Duct_W48' else 400
            family = 'NCSimple.Segment.'+name
            for label, normal, z, role in [('Bottom', down, 0, 'Plug'), ('Top', up, height, 'Socket')]:
                anchors.append(anchor(label, role, family, normal, front, plane_faces(prop, normal, z*normal[2])))
        if name == 'Sign_Board_W300':
            anchors.append(anchor('LanternSocket', 'Socket', 'NCSimple.Hanging.Lantern', down, front,
                                  plane_faces(prop, down, 0), (0, 10, 0)))
        if name == 'Lantern_D56':
            anchors.append(anchor('HangerPlug', 'Plug', 'NCSimple.Hanging.Lantern', up, front,
                                  plane_faces(prop, up, 0), (0, 0, 0)))
            notes.append('CeilingMount and HangerPlug are alternative installation modes; select exactly one for an instance.')
        result.append(dict(name=name, where=where, state='PendingReview' if name == 'Cart_Food_W230' else 'Ready',
                           anchors=anchors, notes=notes, source_faces=prop.faces))
    return result


if __name__ == '__main__':
    rows = specs()
    print('{} props, {} anchors, {} contact triangles'.format(len(rows), sum(len(r['anchors']) for r in rows),
          sum(len(a['triangles']) for r in rows for a in r['anchors'])))
    for r in rows:
        check_exposure(r)
        print(r['name'], r['state'], [(a['label'], len(a['triangles'])) for a in r['anchors']])
