"""Agent eval tasks: a prompt, optional setup run before the agent starts, and a check run after it stops.

setup and check are Python run in Lila (ops is lila.ops). check must print one JSON object with "pass" (bool) and
"why" (str).
"""

TASKS = [
    {
        "id": "crate",
        "prompt": "In Lila, model a low-poly wooden crate as one mesh named Crate: a 60 cm cube sitting on the ground "
                  "(bottom at y=0) with bevelled edges. It must be closed, manifold and one shell.",
        "check": """
import json
c = ops.meshCheck('Crate', expectShells=1)
lo, hi = c['box']
size = [hi[i] - lo[i] for i in range(3)]
ok = c['ok'] and all(abs(s - 60) <= 3 for s in size) and abs(lo[1]) <= 1 and c['faces'] > 6
print(json.dumps({'pass': ok, 'why': f"ok={c['ok']} size={size} bottom={lo[1]} faces={c['faces']} issues={c['issues']}"}))
""",
    },
    {
        "id": "table",
        "prompt": "In Lila, model a simple table as ONE closed, manifold mesh named Table: a top 120 cm wide (x), 80 cm deep "
                  "(z) and 4 cm thick whose upper surface is 75 cm above the ground, and four legs reaching the ground at y=0.",
        "check": """
import json
c = ops.meshCheck('Table', expectShells=1)
lo, hi = c['box']
size = [hi[i] - lo[i] for i in range(3)]
top = ops.findComponents('Table', kind='face', normal=(0, 1, 0), angle=5, extreme='+y')
legs = ops.findComponents('Table', kind='face', normal=(0, -1, 0), angle=5, box=[[None, None, None], [None, 1, None]])
ok = c['ok'] and abs(size[0] - 120) <= 3 and abs(size[2] - 80) <= 3 and abs(hi[1] - 75) <= 1.5 and abs(lo[1]) <= 1 and len(legs) >= 4
print(json.dumps({'pass': ok, 'why': f"ok={c['ok']} size={size} top={hi[1]} feet={len(legs)} issues={c['issues']}"}))
""",
    },
    {
        "id": "dress",
        "setup": "ops.newScene()\nops.polyCube(name='Floor', width=400, height=10, depth=400, position=(0, -5, 0))",
        "prompt": "In Lila the scene has a Floor whose top is at y=0. Add three 40 cm cube crates named Crate1, Crate2 and "
                  "Crate3 resting on the floor near the middle, close together but not touching or overlapping each other, "
                  "turned at different angles about y.",
        "check": """
import json
names = ['Crate1', 'Crate2', 'Crate3']
missing = [n for n in names if not ops.objExists(n)]
pairs = ops.contactCheck(*(['Floor'] + [n for n in names if n not in missing]), gap=1.0) if not missing else []
def kind(a, b):
    for p in pairs:
        if {p['a'], p['b']} == {a, b}:
            return p['kind']
    return 'apart'
on = [kind('Floor', n) for n in names] if not missing else []
between = [kind(a, b) for i, a in enumerate(names) for b in names[i + 1:]] if not missing else []
ok = not missing and all(k == 'contact' for k in on) and all(k == 'apart' for k in between)
print(json.dumps({'pass': ok, 'why': f"missing={missing} onFloor={on} between={between}"}))
""",
    },
    {
        "id": "hole",
        "setup": "ops.newScene()\nops.polyCube(name='Plate', width=60, height=4, depth=60)",
        "prompt": "In Lila, cut a round hole about 10 cm across straight through the middle of the mesh named Plate (vertically). "
                  "Keep Plate one closed, manifold mesh.",
        "check": """
import json
c = ops.meshCheck('Plate', expectShells=1)
i = ops.meshInfo('Plate')
euler = i['points'] - i['edges'] + i['faces']
hit = ops.findComponents('Plate', kind='face', near=(0, 0, 0), radius=3)
ok = c['ok'] and euler == 0 and not hit
print(json.dumps({'pass': ok, 'why': f"ok={c['ok']} euler={euler} (0 = one hole) facesAtCentre={len(hit)} issues={c['issues']}"}))
""",
    },
]

# Harder tasks: several parts, contacts, budgets. They need stated targets, placement and checking to pass reliably.
HARD_TASKS = [
    {
        "id": "stool",
        "prompt": "In Lila, model a bar stool as ONE closed, manifold mesh named Stool: a round seat about 40 cm across whose top is "
                  "75 cm above the ground, four legs splayed outward that reach the ground at y=0, and a footrest ring about 25 cm "
                  "up that joins all four legs.",
        "check": """
import json
c = ops.meshCheck('Stool', expectShells=1)
i = ops.meshInfo('Stool')
lo, hi = c['box']
euler = i['points'] - i['edges'] + i['faces']
seat = ops.findComponents('Stool', kind='face', normal=(0, 1, 0), angle=10, box=[[None, 73, None], [None, None, None]])
feet = ops.findComponents('Stool', kind='face', normal=(0, -1, 0), angle=30, box=[[None, None, None], [None, 1, None]])
ring = ops.findComponents('Stool', kind='face', box=[[None, 20, None], [None, 30, None]])
spread = min(hi[0] - lo[0], hi[2] - lo[2])
ok = c['ok'] and abs(hi[1] - 75) <= 1.5 and abs(lo[1]) <= 1 and euler <= -4 and len(seat) > 0 and len(feet) >= 4 and len(ring) >= 8 and spread >= 40
print(json.dumps({'pass': ok, 'why': f"ok={c['ok']} top={hi[1]} bottom={lo[1]} euler={euler} (<= -4 means legs joined by seat and ring) seatFaces={len(seat)} feet={len(feet)} ringFaces={len(ring)} spread={spread} issues={c['issues']}"}))
""",
    },
    {
        "id": "books",
        "setup": "ops.newScene()\n"
                 "ops.polyCube(name='Floor', width=300, height=10, depth=300, position=(0, -5, 0))\n"
                 "ops.polyCube(name='ShelfLow', width=100, height=2, depth=30, position=(0, 30, 0))\n"
                 "ops.polyCube(name='ShelfMid', width=100, height=2, depth=30, position=(0, 70, 0))\n"
                 "ops.polyCube(name='ShelfTop', width=100, height=2, depth=30, position=(0, 110, 0))\n"
                 "ops.polyCube(name='SideL', width=2, height=120, depth=30, position=(-51, 60, 0))\n"
                 "ops.polyCube(name='SideR', width=2, height=120, depth=30, position=(51, 60, 0))",
        "prompt": "In Lila there is a bookshelf with three boards: ShelfLow, ShelfMid and ShelfTop, between the sides SideL and SideR. "
                  "Stand six books named Book1 to Book6 upright on ShelfMid: each a box 4 cm thick, 24 cm tall and 17 cm deep, in a "
                  "row along the shelf. Each book must rest on ShelfMid. Books may touch each other but must not overlap each other, "
                  "the sides or the shelf above.",
        "check": """
import json
names = [f'Book{i}' for i in range(1, 7)]
missing = [n for n in names if not ops.objExists(n)]
bad = []
if not missing:
    pairs = ops.contactCheck(*(names + ['ShelfMid', 'ShelfTop', 'SideL', 'SideR']), only=True, gap=0.5)
    kinds = {frozenset((p['a'].lstrip('|'), p['b'].lstrip('|'))): p['kind'] for p in pairs}
    for n in names:
        if kinds.get(frozenset((n, 'ShelfMid'))) != 'contact':
            bad.append(f"{n} not on ShelfMid ({kinds.get(frozenset((n, 'ShelfMid')), 'apart')})")
        lo, hi = ops.meshCheck(n, expectShells=0)['box']
        size = sorted(round(hi[k] - lo[k], 1) for k in range(3))
        if any(abs(a - b) > 1 for a, b in zip(size, [4, 17, 24])):
            bad.append(f"{n} size {size}")
        if hi[1] - lo[1] < 22:
            bad.append(f"{n} not upright")
    for k, v in kinds.items():
        if v in ('intersecting', 'inside'):
            bad.append(f"{'/'.join(sorted(k))} {v}")
ok = not missing and not bad
print(json.dumps({'pass': ok, 'why': f"missing={missing} problems={bad[:6]}"}))
""",
    },
    {
        "id": "chairs",
        "setup": "ops.newScene()\n"
                 "ops.polyCube(name='Floor', width=500, height=10, depth=500, position=(0, -5, 0))\n"
                 "ops.polyCube(name='Table', width=120, height=75, depth=120, position=(0, 37.5, 0))",
        "prompt": "In Lila there is a square Table (120 by 120 cm, top at 75 cm) in the middle of a Floor. Model a simple chair (seat "
                  "about 45 cm high, a backrest reaching about 90 cm, four legs) as one closed mesh named Chair1, then make Chair2, "
                  "Chair3 and Chair4. Put one chair on each side of the table, standing on the floor, facing the table, 10 to 30 cm "
                  "from the table's edge. Chairs must not touch the table or each other.",
        "check": """
import json
names = [f'Chair{i}' for i in range(1, 5)]
missing = [n for n in names if not ops.objExists(n)]
bad, sides = [], set()
if not missing:
    pairs = ops.contactCheck(*(names + ['Table', 'Floor']), only=True, gap=0.5)
    kinds = {frozenset((p['a'].lstrip('|'), p['b'].lstrip('|'))): p['kind'] for p in pairs}
    for n in names:
        c = ops.meshCheck(n, expectShells=0)
        lo, hi = c['box']
        if c['borderEdges'] or c['nonManifoldEdges']:
            bad.append(f"{n} not closed")
        if abs(lo[1]) > 1:
            bad.append(f"{n} bottom {lo[1]}")
        if not (80 <= hi[1] <= 100):
            bad.append(f"{n} top {hi[1]}")
        if kinds.get(frozenset((n, 'Table'))) is not None:
            bad.append(f"{n} {kinds[frozenset((n, 'Table'))]} Table")
        cx, cz = (lo[0] + hi[0]) / 2, (lo[2] + hi[2]) / 2
        side = ('+x' if cx > 0 else '-x') if abs(cx) > abs(cz) else ('+z' if cz > 0 else '-z')
        sides.add(side)
        axis = 0 if side.endswith('x') else 2
        gap = (lo[axis] - 60) if side[0] == '+' else (-60 - hi[axis])
        if not (8 <= gap <= 32):
            bad.append(f"{n} {round(gap, 1)} cm from the table")
        top = ops.componentInfo(n, kind='face', fields=['center'], ids=ops.findComponents(n, kind='face', box=[[None, hi[1] - 15, None], [None, None, None]]))
        if top:
            bx = sum(f['center'][0] for f in top) / len(top) - cx
            bz = sum(f['center'][2] for f in top) / len(top) - cz
            away = (bx if axis == 0 else bz) * (1 if side[0] == '+' else -1)
            if away <= 0:
                bad.append(f"{n} backrest toward the table")
    for k, v in kinds.items():
        if v in ('intersecting', 'inside', 'contact') and 'Table' not in k and 'Floor' not in k:
            bad.append(f"{'/'.join(sorted(k))} {v}")
ok = not missing and not bad and len(sides) == 4
print(json.dumps({'pass': ok, 'why': f"missing={missing} sides={sorted(sides)} problems={bad[:6]}"}))
""",
    },
    {
        "id": "chest",
        "prompt": "In Lila, model a low-poly treasure chest as ONE closed, manifold mesh named Chest, under 600 triangles: a box body "
                  "60 cm wide (x), 40 cm deep (z) and 35 cm tall sitting on the ground, with an arched (rounded) lid on top that "
                  "brings the total height to about 55 cm.",
        "check": """
import json
c = ops.meshCheck('Chest', expectShells=1)
lo, hi = c['box']
size = [hi[k] - lo[k] for k in range(3)]
top = ops.componentInfo('Chest', kind='face', fields=['normal'], ids=ops.findComponents('Chest', kind='face', box=[[None, 36, None], [None, None, None]]))
slopes = sorted({round(f['normal'][1], 1) for f in top if f['normal'][1] > 0.05})
ok = c['ok'] and c['triangles'] < 600 and abs(size[0] - 60) <= 3 and abs(size[2] - 40) <= 3 and abs(size[1] - 55) <= 4 and abs(lo[1]) <= 1 and len(slopes) >= 3
print(json.dumps({'pass': ok, 'why': f"ok={c['ok']} tris={c['triangles']} size={[round(v, 1) for v in size]} bottom={lo[1]} lidSlopes={slopes} issues={c['issues']}"}))
""",
    },
]

HARD_TASKS.append({
    "id": "sylph",
    "prompt": "In Lila, build a game-ready blockout of the Hanaoka Sylph, a fictional early-1990s Japanese four-door compact sedan "
              "(after a 1991 Nissan Sunny B13). It is 421 cm long, 167 cm wide without mirrors and 138 cm tall, with a wheelbase of "
              "about 243 cm. Lila's axes are cm, +Z forward, X across, Y up. Put everything under one group named HanaokaSylph: "
              "Body, one closed mesh shaped as a three-box sedan with a lower bonnet, a cabin and a lower boot, and wheel arches "
              "around the wheels; four wheels WheelFL, WheelFR, WheelRL and WheelRR, each a closed mesh about 56 cm across and "
              "18 cm wide with its axle along X, standing on the ground at y=0; and the glass as separate meshes Windscreen and "
              "RearScreen. The body must not touch or cross the wheels, its lowest point is about 15 cm off the ground, and the car "
              "is symmetric left to right.",
    "check": """
import json
bad = []
names = ['Body', 'WheelFL', 'WheelFR', 'WheelRL', 'WheelRR', 'Windscreen', 'RearScreen']
missing = [n for n in ['HanaokaSylph'] + names if not ops.objExists(n)]
def box(n):
    return ops.meshCheck(n, expectShells=0)['box']
if not missing:
    under = set(ops.listRelatives('HanaokaSylph', allDescendents=True) or [])
    for n in names:
        if not any(u.split('|')[-1] == n for u in under):
            bad.append(f"{n} not under HanaokaSylph")
    lo = [min(box(n)[0][k] for n in names) for k in range(3)]
    hi = [max(box(n)[1][k] for n in names) for k in range(3)]
    size = [round(hi[k] - lo[k], 1) for k in range(3)]
    if abs(size[2] - 421) > 6 or abs(size[0] - 167) > 4 or abs(size[1] - 138) > 4:
        bad.append(f"size x,y,z {size} (want 167, 138, 421)")
    if abs(lo[1]) > 1:
        bad.append(f"lowest point {round(lo[1], 1)}")
    b = ops.meshCheck('Body', expectShells=1)
    if b['borderEdges'] or b['nonManifoldEdges']:
        bad.append(f"Body not closed ({b['borderEdges']} open, {b['nonManifoldEdges']} non-manifold)")
    if not (11 <= b['box'][0][1] <= 20):
        bad.append(f"Body bottom {round(b['box'][0][1], 1)}")
    if abs((b['box'][0][0] + b['box'][1][0]) / 2) > 1.5:
        bad.append("Body off centre")
    wheels = {}
    for w in ['WheelFL', 'WheelFR', 'WheelRL', 'WheelRR']:
        c = ops.meshCheck(w, expectShells=0)
        wl, wh = c['box']
        ws = [wh[k] - wl[k] for k in range(3)]
        if c['borderEdges'] or c['nonManifoldEdges']:
            bad.append(f"{w} not closed")
        if abs(ws[0] - 18) > 4 or abs(ws[1] - 56) > 5 or abs(ws[2] - 56) > 5:
            bad.append(f"{w} size {[round(v, 1) for v in ws]}")
        if abs(wl[1]) > 1:
            bad.append(f"{w} bottom {round(wl[1], 1)}")
        wheels[w] = [(wl[k] + wh[k]) / 2 for k in range(3)]
    if len(wheels) == 4:
        fz = (wheels['WheelFL'][2] + wheels['WheelFR'][2]) / 2
        rz = (wheels['WheelRL'][2] + wheels['WheelRR'][2]) / 2
        if fz <= rz:
            bad.append("front wheels not toward +Z")
        if abs((fz - rz) - 243) > 8:
            bad.append(f"wheelbase {round(fz - rz, 1)}")
        for a, c in (('WheelFL', 'WheelFR'), ('WheelRL', 'WheelRR')):
            if abs(wheels[a][0] + wheels[c][0]) > 2 or abs(wheels[a][0]) < 50:
                bad.append(f"{a}/{c} not a symmetric pair across X")
    pairs = ops.contactCheck('Body', 'WheelFL', 'WheelFR', 'WheelRL', 'WheelRR', only=True, gap=0.5)
    for p in pairs:
        if 'Body' in (p['a'].split('|')[-1], p['b'].split('|')[-1]) and p['kind'] in ('intersecting', 'inside', 'contact'):
            bad.append(f"Body {p['kind']} {p['a'] if 'Wheel' in p['a'] else p['b']}")
    bl, bh = b['box']
    length = bh[2] - bl[2]
    def top_in(z0, z1):
        ids = ops.findComponents('Body', kind='face', normal=(0, 1, 0), angle=40, box=[[None, None, z0], [None, None, z1]])
        info = ops.componentInfo('Body', kind='face', ids=ids, fields=['center']) if ids else []
        return max((f['center'][1] for f in info), default=None)
    bonnet = top_in(bh[2] - 0.2 * length, bh[2])
    roof = top_in(bl[2] + 0.4 * length, bl[2] + 0.6 * length)
    boot = top_in(bl[2], bl[2] + 0.15 * length)
    if None in (bonnet, roof, boot) or not (roof - bonnet >= 30 and roof - boot >= 25):
        bad.append(f"not three-box: bonnet {bonnet}, roof {roof}, boot {boot}")
    ws, rs = box('Windscreen'), box('RearScreen')
    if not (ws[0][1] > 80 and (ws[0][2] + ws[1][2]) / 2 > (rs[0][2] + rs[1][2]) / 2):
        bad.append("Windscreen/RearScreen placement")
ok = not missing and not bad
print(json.dumps({'pass': ok, 'why': f"missing={missing} problems={bad[:8]}"}))
""",
})

# Tasks that call for the agent tools: no dimensions given (reference), and parts that must sit on each other (placement).
HARD_TASKS += [
    {
        "id": "vending",
        "setup": "ops.newScene()\n"
                 "ops.polyCube(name='Floor', width=400, height=10, depth=400, position=(0, -5, 0))\n"
                 "ops.polyCube(name='Wall', width=400, height=300, depth=10, position=(0, 150, -105))",
        "prompt": "In Lila, model a Japanese drinks vending machine as one closed mesh named Vending, at its real size, standing on "
                  "the Floor with its back against the Wall (the wall's face is at z = -100) and its front facing +Z.",
        "check": """
import json
bad = []
if not ops.objExists('Vending'):
    bad.append('missing')
else:
    c = ops.meshCheck('Vending', expectShells=0)
    lo, hi = c['box']
    size = [round(hi[k] - lo[k], 1) for k in range(3)]
    if c['borderEdges'] or c['nonManifoldEdges']:
        bad.append('not closed')
    if not (170 <= size[1] <= 200 and 85 <= size[0] <= 120 and 55 <= size[2] <= 95):
        bad.append(f"size x,y,z {size} (a Japanese drinks machine is about 100 wide, 183 tall, 70 deep)")
    kinds = {}
    for p in ops.contactCheck('Vending', 'Floor', 'Wall', only=True, gap=0.5):
        other = p['b'] if p['a'].lstrip('|') == 'Vending' else p['a']
        kinds[other.lstrip('|')] = p['kind']
    for o in ('Floor', 'Wall'):
        if kinds.get(o) != 'contact':
            bad.append(f"{kinds.get(o, 'apart')} {o} (want resting against it)")
print(json.dumps({'pass': not bad, 'why': f"problems={bad}"}))
""",
    },
    {
        "id": "stack",
        "setup": "ops.newScene()\n"
                 "ops.polyCube(name='Floor', width=400, height=10, depth=400, position=(0, -5, 0))\n"
                 "ops.polyCube(name='Pallet', width=120, height=15, depth=100, position=(30, 7.5, -20))\n"
                 "ops.polyCube(name='Beam', width=300, height=20, depth=20, position=(0, 190, -20))",
        "prompt": "In Lila, stack four crates on the Pallet, largest at the bottom: Crate1 is 80 wide, 40 tall and 60 deep, Crate2 "
                  "70 by 40 by 50, Crate3 60 by 35 by 45 and Crate4 50 by 30 by 40 (cm, width along X, depth along Z). Each crate "
                  "rests on the one below it, centred on it within 2 cm, and the stack must not touch the Beam above.",
        "check": """
import json
names = ['Pallet', 'Crate1', 'Crate2', 'Crate3', 'Crate4']
sizes = {'Crate1': (80, 40, 60), 'Crate2': (70, 40, 50), 'Crate3': (60, 35, 45), 'Crate4': (50, 30, 40)}
bad = [f'{n} missing' for n in names if not ops.objExists(n)]
if not bad:
    pairs = ops.contactCheck(*(names + ['Beam']), only=True, gap=0.5)
    kinds = {frozenset((p['a'].lstrip('|'), p['b'].lstrip('|'))): p['kind'] for p in pairs}
    boxes = {n: ops.meshCheck(n, expectShells=0)['box'] for n in names}
    for below, above in zip(names, names[1:]):
        if kinds.get(frozenset((below, above))) != 'contact':
            bad.append(f"{above} on {below}: {kinds.get(frozenset((below, above)), 'apart')}")
        lo, hi = boxes[above]
        blo, bhi = boxes[below]
        off = [abs((lo[k] + hi[k]) / 2 - (blo[k] + bhi[k]) / 2) for k in (0, 2)]
        if max(off) > 2:
            bad.append(f"{above} off centre by {round(max(off), 1)}")
        want = sizes[above]
        got = (hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2])
        if any(abs(a - b) > 1 for a, b in zip(got, want)):
            bad.append(f"{above} size {[round(v, 1) for v in got]}")
    for k, v in kinds.items():
        if 'Beam' in k and v in ('contact', 'intersecting', 'inside'):
            bad.append(f"{'/'.join(sorted(k))} {v}")
        elif v in ('intersecting', 'inside'):
            bad.append(f"{'/'.join(sorted(k))} {v}")
print(json.dumps({'pass': not bad, 'why': f"problems={bad[:6]}"}))
""",
    },
]
