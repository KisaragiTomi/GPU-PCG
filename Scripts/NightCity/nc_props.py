# Night City's street and facade props (umbrellas, carts and stalls, air conditioners, signs, and the other common
# attachments) ranked by placements (world HISM + region chunks), with their sizes and bounds.
# Data folder: argv[1], else this script's folder. Output: nc_props.json and a summary on stdout.
import collections
import csv
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
os.chdir(sys.argv[1] if len(sys.argv) > 1 else HERE)
BS = chr(92)

counts = collections.Counter()
for name in ('nc_instances.csv', 'nc_chunks.csv'):
    with open(name, encoding='utf-8') as f:
        next(f)
        for line in f:
            counts[line[:line.index(',')]] += 1

sizes = {}
for r in csv.DictReader(open('nc_sizes.csv', encoding='utf-8')):
    try:
        sizes[r['asset']] = tuple(int(round(float(r[k]))) for k in ('sx', 'sy', 'sz'))
    except ValueError:
        pass

# Category -> (folder fragments, name fragments); a mesh goes to the first category that matches.
CATEGORIES = [
    ('umbrella', (), ('umbrella', 'parasol')),
    ('aircon', (), ('aircon', 'air_con', 'airconditioner', 'air_conditioner', 'ac_unit', 'hvac')),
    ('cart_stall', ('small_shops/stands', 'food/street_food'), ('cart', 'stall', 'kiosk', 'food_truck', 'foodtruck', 'vendor', 'booth', 'stand_')),
    ('sign', ('advertising/signage', 'advertising/digital', 'advertising/frames', 'public_utility/signages', 'advertising/posters'), ('neon', 'billboard', 'sign_', '_sign', 'signage', 'holo_ad', 'advert')),
    ('vent_fan', ('public_utility/vents',), ('vent', 'exhaust', 'fan_')),
    ('pipe', ('industrial/pipes',), ('pipe',)),
    ('antenna_dish', (), ('antenna', 'satellite', 'dish')),
    ('tank', ('containers/tanks',), ('water_tank', 'watertank', 'tank')),
    ('awning', (), ('awning', 'canopy')),
    ('street_light', ('lighting/street',), ('street_lamp', 'streetlamp', 'lamppost', 'street_light')),
    ('bin', ('garbage/bins', 'garbage/trash'), ('trash_can', 'dumpster', 'trashcan')),
    ('bench_table', ('furniture/outdoor',), ('bench', 'picnic')),
    ('planter', ('containers/planter',), ('planter', 'flower_pot', 'flowerpot')),
    ('vending', (), ('vending',)),
    ('lantern_hanging', ('misc/hanging',), ('lantern',)),
]


def category(depot):
    folder = depot
    name = depot.split('/')[-1]
    for cat, folders, names in CATEGORIES:
        if any(f in folder for f in folders) or any(n in name for n in names):
            return cat
    return None


rows = []
for r in csv.DictReader(open('nc_catalog.csv', encoding='utf-8')):
    depot = r['depot'].replace(BS, '/').lower()
    if '/decoration/' not in depot and '/architecture/' not in depot:
        continue
    if '/interior' in depot or '/int_' in depot or 'quest' in depot:
        continue
    cat = category(depot)
    if not cat:
        continue
    n = counts.get(r['asset'], 0)
    if n == 0:
        continue
    rows.append({'asset': r['asset'], 'cat': cat, 'name': depot.split('/')[-1].replace('.mesh', ''), 'folder': '/'.join(depot.split('/')[2:5]),
                 'count': n, 'size': sizes.get(r['asset'])})

by_cat = collections.defaultdict(list)
for r in rows:
    by_cat[r['cat']].append(r)
summary = []
for cat, lst in by_cat.items():
    lst.sort(key=lambda r: -r['count'])
    summary.append((sum(r['count'] for r in lst), cat, len(lst)))
summary.sort(reverse=True)
json.dump({cat: sorted(lst, key=lambda r: -r['count'])[:60] for cat, lst in by_cat.items()}, open('nc_props.json', 'w', encoding='utf-8'), indent=1, ensure_ascii=False)
print('category placements meshes')
for total, cat, n in summary:
    print('  {:16s} {:8d} {:5d}'.format(cat, total, n))
for total, cat, n in summary:
    print('\n== {} ({} placements, {} meshes)'.format(cat, total, n))
    for r in by_cat[cat][:14]:
        print('  {:7d}  {:62s} {:14s} {}'.format(r['count'], r['name'][:62], 'x'.join(map(str, r['size'])) if r['size'] else '?', r['folder']))
