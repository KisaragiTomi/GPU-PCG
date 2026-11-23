# Figures for the street overhang study (originally NightCity_BuildingKit.md section 12), from nc_overhang.py's output: what covers the street overhead by
# distance from the kerb (nc_overhang_profile.png), and street sections where the building reaches past the kerb
# (nc_overhang_sections.png).
# Argument: the data folder holding nc_overhang.json and nc_overhang_samples.json; the figures are written there.
import json
import os
import random
import sys

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib import font_manager
from matplotlib.patches import Rectangle

HERE = os.path.dirname(os.path.abspath(__file__))
os.chdir(sys.argv[1] if len(sys.argv) > 1 else HERE)

SURFACE, INK, INK2, MUTED, GRID, AXIS = '#fcfcfb', '#0b0b0b', '#52514e', '#898781', '#e1e0d9', '#c3c2b7'
# Three categorical slots in fixed order (validated all-pairs): building body, attached shelters, the rest.
GROUPS = [('楼体（墙、楼板、屋面、女儿墙）', '#2a78d6', ('mass',)),
          ('阳台、雨棚、遮篷', '#eb6834', ('balcony', 'canopy', 'awning')),
          ('招牌、空调、连廊、线缆', '#1baf7a', ('sign', 'aircon', 'lantern', 'link', 'cable'))]
for name in ('Microsoft YaHei', 'SimHei', 'Noto Sans CJK SC'):
    if any(f.name == name for f in font_manager.fontManager.ttflist):
        plt.rcParams['font.sans-serif'] = [name]
        break
plt.rcParams.update({'axes.unicode_minus': False, 'font.size': 11, 'axes.edgecolor': AXIS, 'axes.labelcolor': INK2,
                     'xtick.color': MUTED, 'ytick.color': MUTED, 'figure.facecolor': SURFACE, 'axes.facecolor': SURFACE})


def style(ax):
    ax.grid(True, color=GRID, lw=0.8)
    ax.set_axisbelow(True)
    for side in ('top', 'right'):
        ax.spines[side].set_visible(False)


# 1. Cover by distance from the kerb, streets with a far wall: the lowest thing overhead, 2.5-12 m up.
out = json.load(open('nc_overhang.json'))
prof = out['profile_from_kerb']
xs = sorted(int(d) for d in prof)
fig, ax = plt.subplots(figsize=(10, 4.6))
bottom = [0.0] * len(xs)
for label, col, kinds in GROUPS:
    v = [sum(prof[str(d)].get(k + '_low', 0) for k in kinds) / max(1, prof[str(d)].get('n', 0)) * 100.0 for d in xs]
    ax.bar([d + 0.5 for d in xs], v, width=1.0, bottom=bottom, color=col, edgecolor=SURFACE, linewidth=1.5, label=label)
    bottom = [b + x for b, x in zip(bottom, v)]
ax.axvline(0, color=INK, lw=1.5)
ax.text(0.15, max(bottom) * 1.04, '路缘', color=INK, va='bottom')
ax.text(-5.9, max(bottom) * 1.04, '← 人行道（往楼的方向）', color=INK2, va='bottom')
ax.text(13.9, max(bottom) * 1.04, '车行道（往路中）→', color=INK2, va='bottom', ha='right')
ax.set_xlim(min(xs), max(xs) + 1)
ax.set_ylim(0, max(bottom) * 1.15)
ax.set_xlabel('离路缘的距离（m）')
ax.set_ylabel('头顶 2.5–12 m 有东西的断面（%）')
style(ax)
ax.legend(loc='lower left', frameon=False, fontsize=10, labelcolor=INK2)
fig.tight_layout()
fig.savefig('nc_overhang_profile.png', dpi=110, facecolor=SURFACE)
print('profile', [round(b) for b in bottom])

# 2. Street sections where the building reaches past the kerb: four from one side, two across the whole street.
S = json.load(open('nc_overhang_samples.json'))
# Picked by eye from the samples (kerb point, cm): upper floors at or past the kerb over a recessed ground floor, a
# podium past the kerb, a one-storey overhang, and two streets with a building across them.
CHOSEN = [(-158622, -123039), (-51768, -81335), (-180343, -216375), (-63891, 126788), (-159992, -203407), (-210592, -47268)]
pick = [s for xy in CHOSEN for s in S if abs(s['xy'][0] - xy[0]) < 2 and abs(s['xy'][1] - xy[1]) < 2]
if len(pick) < 6:
    random.seed(4)
    one = [s for s in S if s['W'] and 1200 <= s['W'] <= 3200 and s['s'] >= 150 and s['s'] + 100 < s['reach'] < s['W'] / 2.0 - 200]
    span = [s for s in S if s['W'] and 1200 <= s['W'] <= 2600 and s['reach'] >= s['W'] / 2.0 - 100]
    pick = random.sample(one, min(4, len(one))) + random.sample(span, min(2, len(span)))
group_of = {k: i for i, g in enumerate(GROUPS) for k in g[2]}
fig, axs = plt.subplots(2, 3, figsize=(15, 8.4))
for ax, s in zip(axs.flat, pick):
    W = s['W'] / 100.0
    for gi in range(len(GROUPS)):
        for t0, t1, h0, kind, role, h1 in s['spans']:
            if group_of[kind] != gi or h0 > 3000:
                continue
            ax.add_patch(Rectangle((t0 / 100.0, h0 / 100.0), max(0.15, (t1 - t0) / 100.0), max(0.15, (min(h1, 3000) - h0) / 100.0),
                                   facecolor=GROUPS[gi][1], edgecolor=SURFACE, lw=1.0))
    ax.plot([0, 0], [0, 30], color=INK, lw=2.5)
    ax.plot([W, W], [0, 30], color=INK, lw=2.5, ls=(0, (4, 3)))
    ax.plot([s['s'] / 100.0], [0], marker='^', color=INK, ms=9)
    ax.axhline(0, color=AXIS, lw=1)
    ax.set_xlim(-0.5, W + 0.5)
    ax.set_ylim(-0.5, 30)
    if s['reach'] >= s['W'] / 2.0 - 100:
        tail = '上方连过整条街'
    elif s['reach'] > s['s'] + 30:
        tail = '伸出路缘 %.1f m' % ((s['reach'] - s['s']) / 100.0)
    else:
        tail = '伸到人行道上方 %.1f m' % (s['reach'] / 100.0)
    ax.set_title('人行道 %.1f m，楼到楼 %.1f m，%s' % (s['s'] / 100.0, W, tail), fontsize=11, color=INK)
    style(ax)
for ax in axs[1]:
    ax.set_xlabel('离底层墙面的距离（m）')
for ax in axs[:, 0]:
    ax.set_ylabel('路缘以上的高度（m）')
handles = [Rectangle((0, 0), 1, 1, facecolor=c, edgecolor=SURFACE) for _, c, _ in GROUPS]
fig.legend(handles, [g[0] for g in GROUPS], loc='lower center', ncol=3, frameon=False, fontsize=11, labelcolor=INK2)
fig.text(0.5, 0.045, '粗实线：这一侧的底层墙面；虚线：对面的底层墙面；三角：路缘', ha='center', color=MUTED, fontsize=10)
fig.tight_layout(rect=(0, 0.08, 1, 1))
fig.savefig('nc_overhang_sections.png', dpi=90, facecolor=SURFACE)
print('sections', [(round(s['xy'][0]), round(s['xy'][1])) for s in pick])
