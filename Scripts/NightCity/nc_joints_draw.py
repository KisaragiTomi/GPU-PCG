# Elevations of sampled joints between two kits on one facade, from nc_joints.py's nc_joints_samples.json: the facade
# 12 m either side of the joint, each cell a box, the left kit blue, the right kit orange, others grey; the title gives
# how far the right kit's outer face stands out from the left kit's and how its storey lines differ.
# Argument: the data folder holding nc_joints_samples.json; writes nc_joints_samples.png there.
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
BLUE, ORANGE, OTHER = '#2a78d6', '#eb6834', '#c3c2b7'
for name in ('Microsoft YaHei', 'SimHei', 'Noto Sans CJK SC'):
    if any(f.name == name for f in font_manager.fontManager.ttflist):
        plt.rcParams['font.sans-serif'] = [name]
        break
plt.rcParams.update({'axes.unicode_minus': False, 'font.size': 10, 'axes.edgecolor': AXIS, 'xtick.color': MUTED, 'ytick.color': MUTED,
                     'figure.facecolor': SURFACE, 'axes.facecolor': SURFACE})

S = [s for s in json.load(open('nc_joints_samples.json', encoding='utf-8')) if s['class'] == 'two kits, two families' and s['side']]
random.seed(int(os.environ.get('NC_JOINTS_SEED', '2')))
pick = random.sample(S, min(6, len(S)))
fig, axs = plt.subplots(2, 3, figsize=(15, 9))
for ax, s in zip(axs.flat, pick):
    ka, kb = s['kits']
    top = 0.0
    for a0, a1, z0, z1, kit, dhi, dlo in s['cells']:
        col = BLUE if kit == ka else ORANGE if kit == kb else OTHER
        ax.add_patch(Rectangle((a0, z0), a1 - a0, z1 - z0, facecolor=col, edgecolor=SURFACE, lw=1.2))
        top = max(top, z1)
    ax.axvline(0, color=INK, lw=1.2, ls=(0, (4, 3)))
    ax.set_xlim(-12, 12)
    ax.set_ylim(-0.5, max(top, 8) + 0.5)
    ax.set_aspect('equal')
    for side in ('top', 'right'):
        ax.spines[side].set_visible(False)
    short = lambda k: k.replace('architecture/common/', '').replace('_building_', ' ')
    step = s['outer_step']
    ax.set_title('%s | %s\n外墙面差 %.0f cm，层线差 %+.0f / %+.0f cm' % (short(ka), short(kb), step if step is not None else -1, s['dz'][0], s['dz'][1]),
                 fontsize=10, color=INK)
fig.text(0.5, 0.02, '立面展开：横轴是沿立面离接缝的距离（m），竖轴是高度（m）；蓝是左边的套件，橙是右边的套件，灰是别的套件；虚线是接缝', ha='center', color=MUTED)
fig.tight_layout(rect=(0, 0.04, 1, 1))
fig.savefig('nc_joints_samples.png', dpi=90, facecolor=SURFACE)
print('drawn', len(pick), 'of', len(S))
