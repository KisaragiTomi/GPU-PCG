# -*- coding: utf-8 -*-
"""Reads NCRoadCover.py's pairs: where the ground stands over the roads, by slot, as world rectangles (CSCityGround.h).

  python NCRoadCoverReport.py <Saved/NCRoadCover/<level>> [out dir]

Plain Python (numpy, scipy, PIL). Writes report.json and, for each square with ground over a road, cover_<i>_<j>.png: the roads as
captured, the ground over them in its slot's colour, everything else dimmed.
"""
import json
import os
import sys

import numpy as np
from PIL import Image
from scipy import ndimage

SRC = sys.argv[1]
OUT = sys.argv[2] if len(sys.argv) > 2 else SRC
os.makedirs(OUT, exist_ok=True)
meta = json.load(open(os.path.join(SRC, "squares.json"), encoding="utf-8"))
P = meta["pixels"]
S = meta["square"] / P
names = list(meta["colours"].keys())
# A slot's colour as a pattern of its channels: high, middling or low against the brightest.
def pattern(rgb):
    return tuple("H" if c >= 0.75 else ("L" if c <= 0.25 else "M") for c in rgb)
PATTERNS = {pattern(meta["colours"][n]): n for n in names}


def classify(img):
    """Each pixel's slot index (into names), or -1: saturated, its channels in a slot's pattern."""
    f = img.astype(np.float32)
    top = f.max(axis=2)
    low = f.min(axis=2)
    out = np.full(top.shape, -1, np.int32)
    ok = (top > 60) & ((top - low) > 0.5 * top)
    rel = f / np.maximum(top, 1.0)[..., None]
    code = np.where(rel >= 0.75, 2, np.where(rel <= 0.25, 0, 1))
    key = code[..., 0] * 9 + code[..., 1] * 3 + code[..., 2]
    for pat, name in PATTERNS.items():
        k = {"L": 0, "M": 1, "H": 2}
        value = k[pat[0]] * 9 + k[pat[1]] * 3 + k[pat[2]]
        out[ok & (key == value)] = names.index(name)
    return out


report = {"squares": [], "clusters": [], "by_slot": {n: 0.0 for n in names}}
for square in meta["squares"]:
    i, j, cx, cy = square["i"], square["j"], square["x"], square["y"]
    road_path = os.path.join(SRC, "road_{}_{}.png".format(i, j))
    both_path = os.path.join(SRC, "both_{}_{}.png".format(i, j))
    if not (os.path.exists(road_path) and os.path.exists(both_path)):
        continue
    road = np.asarray(Image.open(road_path).convert("RGB"))
    both = np.asarray(Image.open(both_path).convert("RGB"))
    # The roads: anything drawn where the ground is hidden (the sky writes no base colour).
    on_road = road.astype(np.int32).sum(axis=2) > 24
    slot = classify(both)
    changed = np.abs(both.astype(np.int32) - road.astype(np.int32)).sum(axis=2) > 30
    over = on_road & (slot >= 0) & changed
    road_px = int(on_road.sum())
    over_px = int(over.sum())
    report["squares"].append({"i": i, "j": j, "x": cx, "y": cy, "road_px": road_px, "over_px": over_px})
    if over_px == 0:
        continue
    labels, count = ndimage.label(over, structure=np.ones((3, 3)))
    for index, region in enumerate(ndimage.find_objects(labels)):
        mask = labels[region] == index + 1
        px = int(mask.sum())
        slots = slot[region][mask]
        dominant = names[int(np.bincount(slots).argmax())]
        v0, v1 = region[0].start, region[0].stop
        u0, u1 = region[1].start, region[1].stop
        # Pixel (u, v): x = cx + (P/2 - v - 0.5) * s, y = cy + (u + 0.5 - P/2) * s.
        xa, xb = cx + (P / 2 - v1) * S, cx + (P / 2 - v0) * S
        ya, yb = cy + (u0 - P / 2) * S, cy + (u1 - P / 2) * S
        report["clusters"].append({"square": [i, j], "px": px, "area_cm2": round(px * S * S), "slot": dominant,
                                   "x": [round(xa), round(xb)], "y": [round(ya), round(yb)], "uv": [int(u0), int(v0), int(u1), int(v1)]})
        report["by_slot"][dominant] += px * S * S
    # The picture: the roads dimmed, the ground over them in full.
    view = (road.astype(np.float32) * 0.45).astype(np.uint8)
    view[over] = both[over]
    Image.fromarray(view).save(os.path.join(OUT, "cover_{}_{}.png".format(i, j)))

report["clusters"].sort(key=lambda c: -c["px"])
report["by_slot"] = {k: round(v / 10000.0, 3) for k, v in report["by_slot"].items() if v > 0}
report["total_m2"] = round(sum(report["by_slot"].values()), 3)
report["road_m2"] = round(sum(s["road_px"] for s in report["squares"]) * S * S / 10000.0, 1)
with open(os.path.join(OUT, "report.json"), "w", encoding="utf-8") as f:
    json.dump(report, f, indent=1)
print("road {} m2, ground over it {} m2 in {} clusters; by slot (m2): {}".format(report["road_m2"], report["total_m2"], len(report["clusters"]), report["by_slot"]))
for c in report["clusters"][:25]:
    print(c)
