# Elevations of the sample faces nc_pipes.py keeps (nc_pipes.json): the face's kit cells in grey, every pipe piece on it
# as a line as thick as the pipe (colour by kind: thin / conduit / small / medium / duct / large; fittings as dots), and
# its air conditioners as squares. Arguments: the data folder, the output PNG.
import json
import os
import sys

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle

os.chdir(sys.argv[1])
data = json.load(open('nc_pipes.json'))
samples = data['samples']
COLOURS = {'thin': '#d62728', 'conduit': '#1f77b4', 'small': '#ff7f0e', 'medium': '#2ca02c', 'duct': '#9467bd', 'large': '#8c564b', 'other': '#7f7f7f'}
cols = 4
rows = (len(samples) + cols - 1) // cols
fig, axes = plt.subplots(rows, cols, figsize=(5.0 * cols, 6.0 * rows))
for k, s in enumerate(samples):
    ax = axes[k // cols][k % cols]
    for a0, a1, z0, z1 in s['cells']:
        ax.add_patch(Rectangle(((a0 - s['a0']) / 100.0, (z0 - s['z0']) / 100.0), (a1 - a0) / 100.0, (z1 - z0) / 100.0, fill=True, facecolor='#eeeeee', edgecolor='#bbbbbb', lw=0.4))
    for sa, za, sb, zb, dia, g, kind, gap in s['pieces']:
        x0, y0, x1, y1 = (sa - s['a0']) / 100.0, (za - s['z0']) / 100.0, (sb - s['a0']) / 100.0, (zb - s['z0']) / 100.0
        if kind == 'fitting':
            ax.plot([(x0 + x1) / 2], [(y0 + y1) / 2], 'o', ms=2.5, color=COLOURS.get(g, 'k'))
        else:
            ax.plot([x0, x1], [y0, y1], '-', lw=max(0.8, min(dia / 12.0, 8.0)), color=COLOURS.get(g, 'k'), solid_capstyle='butt')
    for sx, z in s['acs']:
        ax.add_patch(Rectangle(((sx - s['a0']) / 100.0 - 0.4, (z - s['z0']) / 100.0 - 0.3), 0.8, 0.6, fill=False, edgecolor='#17becf', lw=0.8))
    ax.set_xlim(-1, (s['a1'] - s['a0']) / 100.0 + 1)
    ax.set_ylim(-1, (s['z1'] - s['z0']) / 100.0 + 2)
    ax.set_aspect('equal')
    ax.set_title(f"face {k}: {(s['a1'] - s['a0']) / 100.0:.0f} x {(s['z1'] - s['z0']) / 100.0:.0f} m, {len(s['pieces'])} pieces", fontsize=9)
    ax.tick_params(labelsize=7)
for k in range(len(samples), rows * cols):
    axes[k // cols][k % cols].axis('off')
handles = [plt.Line2D([0], [0], color=c, lw=3, label=g) for g, c in COLOURS.items() if g != 'other']
handles.append(plt.Line2D([0], [0], marker='s', color='#17becf', lw=0, fillstyle='none', label='air conditioner'))
fig.legend(handles=handles, loc='upper center', ncol=len(handles), fontsize=10)
fig.savefig(sys.argv[2], dpi=90, bbox_inches='tight')
print('saved', sys.argv[2])
