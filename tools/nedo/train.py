"""Trains NeDO weights for Lila from scratch, following appendix A of the paper, against Tailor's own energies.

    python -I train.py --garments X:/LilaData/nedo/garments --reference X:/LilaData/nedo/ref --out runs/<name>

Unsupervised: the loss is the incremental potential after one network update. A pool of simulation instances
(a Tailor garment on a mannequin driven by a CMU or ACCAD clip, or a garment sewing itself shut on a still body)
advances one optimizer iteration each time it is sampled, commits the step after its iteration budget, and is
reinitialised after its horizon. Horizons follow the curriculum {1, 2, 4, ..., 128}, unlocking one every
`unlock` steps, at most six live at once. Backward gradients are normalised per instance; Muon updates the
matrices, AdamW the rest, on a cosine schedule.

Energies (matching extensions/Tailor/ClothSolver.cpp's NeDO path): inertia, Tailor's orthotropic membrane, hinge
bending with rest angles, seams and strain limits as penalties, cubic body contact with smoothed friction, and
cubic cloth-cloth contact. Collision detection and the cloth-cloth contact gradient use the reference
implementation's Warp kernels (https://github.com/zhojyu/nedo, Apache-2.0), imported from --reference. Its
checkpoint is never read.
"""

import argparse
import json
import math
import random
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np
import torch
import warp as wp

sys.path.insert(0, str(Path(__file__).resolve().parent))  # siblings, also under python -I
import body as bodylib
from network import History, LearnedOptimizer, MeshGraph

H = 1.0 / 300.0
GRAVITY = torch.tensor([0.0, -9.81, 0.0])
BODY_K = 2e3
CLOTH_K = 1e3
FRICTION_VELOCITY = 0.01
SEAM_K = 1.0
STRAIN_K = 10.0
SEAM_CLOSE_SUBSTEPS = 5  # Tailor closes seams per 1/60 s frame: every 5 steps of 1/300 s
DAMPING_SCALE = 0.01  # Tailor's kDampingScale
HORIZONS = [1, 2, 4, 8, 16, 32, 64, 128]
BUDGETS = [10, 20, 30]


# Garments ---------------------------------------------------------------------------------------------------------

@dataclass
class Garment:
    name: str
    body: str
    sizes: dict
    tris: torch.Tensor
    memb: torch.Tensor      # T x 8: b00 b01 b10 b11 area kWarp kWeft kShear
    hinges: torch.Tensor    # H x 4 long
    hinge_k: torch.Tensor
    hinge_rest: torch.Tensor
    links: torch.Tensor     # L x 2 long
    link_closed: torch.Tensor
    link_limit: torch.Tensor
    link_rest: torch.Tensor
    link_k: torch.Tensor
    link_seam: torch.Tensor
    mass: torch.Tensor
    damping: torch.Tensor   # per vertex, seconds (fabric damping times Tailor's 0.01)
    friction: torch.Tensor
    radius: torch.Tensor    # body contact radius per vertex
    self_radius: float
    movable: torch.Tensor
    edges: torch.Tensor
    drape: torch.Tensor
    start: torch.Tensor | None
    start_links: dict | None
    seam_close_rate: float
    rest: torch.Tensor
    graph: MeshGraph = None
    ref_model: object = None
    contact_static: dict = None
    skin: torch.Tensor = None
    tets: torch.Tensor = None       # T x 4, solids only
    tet_dminv: torch.Tensor = None  # T x 3 x 3
    tet_vol: torch.Tensor = None


def _tensor(v, device, dtype=torch.float32):
    return torch.as_tensor(np.asarray(v), dtype=dtype, device=device)


def load_garment(path, entry, device):
    d = json.loads(Path(path).read_text())
    hinges = np.asarray(d["hinges"], np.float64).reshape(-1, 6)
    links = np.asarray(d["links"], np.float64).reshape(-1, 7)
    thickness = np.asarray(d["thickness"], np.float32)
    ct = float(d["collisionThickness"])
    g = Garment(
        name=Path(path).stem, body=entry["body"], sizes={k: entry[k] for k in ("height", "chest", "waist", "hip")},
        tris=_tensor(d["triangles"], device, torch.long),
        memb=_tensor(d["membranes"], device),
        hinges=_tensor(hinges[:, :4], device, torch.long), hinge_k=_tensor(hinges[:, 4], device),
        hinge_rest=_tensor(hinges[:, 5], device),
        links=_tensor(links[:, :2], device, torch.long), link_seam=_tensor(links[:, 2] == 0, device, torch.bool),
        link_closed=_tensor(links[:, 3] > 0, device, torch.bool), link_limit=_tensor(links[:, 4], device),
        link_rest=_tensor(links[:, 5], device), link_k=_tensor(links[:, 6], device),
        mass=_tensor(d["mass"], device), damping=_tensor(np.asarray(d["damping"]) * DAMPING_SCALE, device),
        friction=_tensor(d["friction"], device),
        radius=_tensor(ct + 0.5 * thickness, device), self_radius=ct + float(thickness.mean()),
        movable=_tensor(d["movable"], device, torch.bool),
        edges=_tensor(d["edges"], device, torch.long),
        drape=_tensor(d["positions"], device), start=None, start_links=None,
        seam_close_rate=float(d.get("seamCloseRate", 0.25)), rest=_tensor(d["rest"], device),
    )
    start_path = Path(path).with_name(Path(path).stem + "_start.json")
    if start_path.exists():
        s = json.loads(start_path.read_text())
        sl = np.asarray(s["links"], np.float64).reshape(-1, 7)
        if len(sl) == len(links):
            g.start = _tensor(s["positions"], device)
            g.start_links = dict(closed=_tensor(sl[:, 3] > 0, device, torch.bool), limit=_tensor(sl[:, 4], device))
    seam = g.links[g.link_seam]
    graph_edges = torch.cat([g.edges, seam]).T
    g.graph = MeshGraph.from_edges(graph_edges, len(g.mass))
    return g


def make_solid(rng, device):
    """A box of tets (six per cube, as src/nedo's TetLattice) of random size and cell, for soft-body instances."""
    nx, ny, nz = rng.randint(2, 7), rng.randint(2, 7), rng.randint(2, 7)
    cell = rng.uniform(0.02, 0.06)
    grid = np.stack(np.meshgrid(np.arange(nx + 1), np.arange(ny + 1), np.arange(nz + 1), indexing="ij"), -1).reshape(-1, 3)
    index = {tuple(p): i for i, p in enumerate(grid)}
    paths = [(0, 1, 2), (0, 2, 1), (1, 0, 2), (1, 2, 0), (2, 0, 1), (2, 1, 0)]
    pts = grid.astype(np.float64) * cell
    tets = []
    for x in range(nx):
        for y in range(ny):
            for z in range(nz):
                for path in paths:
                    c = [x, y, z]
                    t = [index[tuple(c)]]
                    for axis in path:
                        c[axis] += 1
                        t.append(index[tuple(c)])
                    a, b, cc, d = (pts[i] for i in t)
                    if np.linalg.det(np.stack([b - a, cc - a, d - a], 1)) < 0:
                        t[2], t[3] = t[3], t[2]
                    tets.append(t)
    from scipy.spatial.transform import Rotation
    rot = Rotation.random(random_state=rng.randint(0, 2**31 - 1)).as_matrix()
    pts = (pts - pts.mean(0)) @ rot.T
    pts[:, 1] += -pts[:, 1].min() + rng.uniform(0.0, 0.3)
    x = torch.as_tensor(pts, dtype=torch.float32, device=device)
    t = torch.as_tensor(np.asarray(tets), dtype=torch.long, device=device)
    Dm = torch.stack([x[t[:, 1]] - x[t[:, 0]], x[t[:, 2]] - x[t[:, 0]], x[t[:, 3]] - x[t[:, 0]]], -1)
    vol = torch.linalg.det(Dm).abs() / 6
    n = len(x)
    mass = torch.zeros(n, device=device).index_add_(0, t.reshape(-1), (vol / 4).repeat_interleave(4)) * 1000.0
    pairs = torch.tensor([[0, 1], [0, 2], [0, 3], [1, 2], [1, 3], [2, 3]], device=device)
    edges = torch.unique(torch.sort(t[:, pairs].reshape(-1, 2), 1).values, dim=0)
    empty = lambda *shape, dtype=torch.float32: torch.zeros(shape, dtype=dtype, device=device)
    g = Garment(name="solid", body="regular", sizes={}, tris=empty(0, 3, dtype=torch.long), memb=empty(0, 8),
                hinges=empty(0, 4, dtype=torch.long), hinge_k=empty(0), hinge_rest=empty(0),
                links=empty(0, 2, dtype=torch.long), link_closed=empty(0, dtype=torch.bool), link_limit=empty(0),
                link_rest=empty(0), link_k=empty(0), link_seam=empty(0, dtype=torch.bool), mass=mass,
                damping=torch.full((n,), 1e-4, device=device), friction=torch.full((n,), 0.5, device=device),
                radius=torch.full((n,), 0.004, device=device), self_radius=0.004,
                movable=torch.ones(n, dtype=torch.bool, device=device), edges=edges, drape=x, start=None,
                start_links=None, seam_close_rate=0.25, rest=x)
    g.tets, g.tet_dminv, g.tet_vol = t, torch.linalg.inv(Dm), vol
    g.graph = MeshGraph.from_edges(edges.T, n)
    return g


def make_prop(rng, device, under):
    """A static box or sphere for cloth to drape over: centred under the given points, its top just below them."""
    lo, hi = under.min(0).values, under.max(0).values
    centre = (0.5 * (lo + hi)).cpu().numpy()
    width = float(max(hi[0] - lo[0], hi[2] - lo[2]))
    top = float(lo[1]) - rng.uniform(0.005, 0.05)
    if rng.random() < 0.5:
        hx, hz = (rng.uniform(0.15, 0.6) * width for _ in range(2))
        corners = np.array([[sx * hx, sy, sz * hz] for sx in (-1, 1) for sy in (0, 1) for sz in (-1, 1)], dtype=np.float64)
        corners[:, 1] = np.where(corners[:, 1] > 0, top, top - rng.uniform(0.2, 0.5))
        faces = [[0, 1, 3], [0, 3, 2], [4, 6, 7], [4, 7, 5], [0, 4, 5], [0, 5, 1],
                 [2, 3, 7], [2, 7, 6], [0, 2, 6], [0, 6, 4], [1, 5, 7], [1, 7, 3]]
        pts = corners + np.array([centre[0], 0.0, centre[2]])
    else:
        r = rng.uniform(0.15, 0.5) * width
        nu, nv = 24, 12
        pts = [[0.0, r, 0.0]]
        for j in range(1, nv):
            th = math.pi * j / nv
            for i in range(nu):
                ph = 2 * math.pi * i / nu
                pts.append([r * math.sin(th) * math.cos(ph), r * math.cos(th), r * math.sin(th) * math.sin(ph)])
        pts.append([0.0, -r, 0.0])
        faces = [[0, 1 + (i + 1) % nu, 1 + i] for i in range(nu)]
        for j in range(nv - 2):
            for i in range(nu):
                a, b = 1 + j * nu + i, 1 + j * nu + (i + 1) % nu
                faces += [[a, b, b + nu], [a, b + nu, a + nu]]
        last = len(pts) - 1
        faces += [[last, 1 + (nv - 2) * nu + i, 1 + (nv - 2) * nu + (i + 1) % nu] for i in range(nu)]
        pts = np.asarray(pts) + np.array([centre[0], top - r, centre[2]])
    # Outward winding: flip any face whose normal points at the centre of mass.
    pts = np.asarray(pts, dtype=np.float64)
    faces = np.asarray(faces)
    mid = pts.mean(0)
    a, b, c = pts[faces[:, 0]], pts[faces[:, 1]], pts[faces[:, 2]]
    inward = (np.cross(b - a, c - a) * ((a + b + c) / 3 - mid)).sum(-1) < 0
    faces[inward] = faces[inward][:, [0, 2, 1]]
    return (torch.as_tensor(pts, dtype=torch.float32, device=device),
            torch.as_tensor(faces, dtype=torch.int32, device=device))


def reference_model(g, ref):
    """The reference implementation's model, used only for contact detection and its contact kernels; seam partners
    are welded so their contact is filtered out."""
    from nedo.model import ModelBuilder
    from nedo.config import Material, PhysicsConfig
    seam = g.links[g.link_seam]
    stitches = (torch.stack([seam[:, 0], seam[:, 1], seam[:, 1]], 1), torch.zeros(len(seam), device=seam.device))
    # Only the topology matters here; any placement with no zero-area triangle will do.
    torch.manual_seed(0)
    for rest in (g.rest, g.drape, g.rest + 1e-5 * torch.randn_like(g.rest)):
        try:
            builder = ModelBuilder(rest, g.tris, stitches=stitches if len(seam) else None)
            return builder.build(Material(), PhysicsConfig(), filter_rings=2)
        except ValueError:
            continue
    raise ValueError(f"{g.name}: no placement without degenerate triangles")


# Energy -----------------------------------------------------------------------------------------------------------

@dataclass
class Material:
    stretch: float = 1.0
    bend: float = 1.0
    density: float = 1.0
    friction: float = 0.5
    youngs: float = 2e4
    poisson: float = 0.35


def wrap(a):
    return torch.atan2(torch.sin(a), torch.cos(a))


def dihedral(a, b, c, d):
    e = b - a
    n1 = torch.linalg.cross(e, c - a)
    n2 = torch.linalg.cross(d - a, e)
    u1 = n1 / n1.norm(dim=-1, keepdim=True).clamp_min(1e-12)
    u2 = n2 / n2.norm(dim=-1, keepdim=True).clamp_min(1e-12)
    el = e.norm(dim=-1).clamp_min(1e-12)
    return torch.atan2((torch.linalg.cross(u1, u2) * e).sum(-1) / el, (u1 * u2).sum(-1))


class Pack:
    """Several instances concatenated into one set of arrays, so each energy term is a handful of kernels."""

    def __init__(self, instances, device):
        self.instances = instances
        counts = [len(i.g.mass) for i in instances]
        self.offsets = np.concatenate([[0], np.cumsum(counts)[:-1]]).astype(np.int64)
        self.count_list = counts
        self.counts = torch.as_tensor(counts, device=device)
        self.objects = torch.cat([torch.full((c,), k, device=device, dtype=torch.long) for k, c in enumerate(counts)])
        cat = torch.cat

        def per_vertex(f):
            return cat([f(i) for i in instances])

        def shifted(f):
            return cat([f(i) + int(o) for i, o in zip(instances, self.offsets)])

        def per_element(f, n):
            return cat([torch.full((n(i),), float(f(i)), device=device) for i in instances])

        self.mass = per_vertex(lambda i: i.g.mass * i.mat.density)
        self.movable = per_vertex(lambda i: i.g.movable)
        self.free = self.movable.float()
        self.held = per_vertex(lambda i: i.held)
        # Each instance's network frame (identity unless rotated), so world axes, gravity's included, are not special.
        self.rot = per_vertex(lambda i: getattr(i, "rot", None).expand(len(i.g.mass), 3, 3) if getattr(i, "rot", None) is not None
                              else torch.eye(3, device=device).expand(len(i.g.mass), 3, 3))
        self.y = per_vertex(lambda i: i.y)
        self.x_start = per_vertex(lambda i: i.x_start)
        self.radius = per_vertex(lambda i: i.g.radius)
        self.mu = per_element(lambda i: i.mat.friction, lambda i: len(i.g.mass))
        self.floor = per_element(lambda i: -1e9 if i.floor is None else i.floor, lambda i: len(i.g.mass))
        self.tris = shifted(lambda i: i.g.tris)
        self.tri_kd = cat([i.g.damping[i.g.tris[:, 0]] / H for i in instances])
        self.memb = cat([i.g.memb for i in instances])
        # Sliver rest triangles (aspect past ~50) are left out, as the solver's NeDO path does.
        b = self.memb
        self.memb_on = ((b[:, 0] ** 2 + b[:, 1] ** 2 + b[:, 2] ** 2 + b[:, 3] ** 2) * b[:, 4] <= 50.0).float()
        self.stretch = per_element(lambda i: i.mat.stretch, lambda i: len(i.g.tris))
        self.hinges = shifted(lambda i: i.g.hinges)
        self.hinge_k = cat([i.g.hinge_k * i.mat.bend for i in instances])
        self.hinge_rest = cat([i.g.hinge_rest for i in instances])
        self.hinge_kd = cat([i.g.damping[i.g.hinges[:, 0]] / H for i in instances]) if any(len(i.g.hinges) for i in instances)             else torch.zeros(0, device=device)
        self.links = shifted(lambda i: i.g.links)
        self.link_k = cat([i.g.link_k * i.mat.stretch for i in instances])
        self.link_closed = cat([i.link_closed for i in instances])
        self.link_limit = cat([i.link_limit for i in instances])
        self.plane_p = per_vertex(lambda i: i.planes[0])
        self.plane_n = per_vertex(lambda i: i.planes[1])
        self.plane_d = per_vertex(lambda i: i.planes[2])
        self.graph = MeshGraph.concat([i.g.graph for i in instances], [int(o) for o in self.offsets])
        solids = [(i, o) for i, o in zip(instances, self.offsets) if i.g.tets is not None]
        if solids:
            self.tets = cat([i.g.tets + int(o) for i, o in solids])
            self.tet_dminv = cat([i.g.tet_dminv for i, _ in solids])
            self.tet_vol = cat([i.g.tet_vol for i, _ in solids])
            lame = []
            for i, _ in solids:
                E, nu = i.mat.youngs, i.mat.poisson
                mu = E / (2 * (1 + nu))
                lam = E * nu / ((1 + nu) * (1 - 2 * nu)) + mu
                lame.append(torch.tensor([[mu, lam]], device=device).expand(len(i.g.tets), 2))
            self.tet_lame = cat(lame)
        else:
            self.tets = None
        self.candidate = per_vertex(lambda i: i.candidate)
        self.last_gradient = per_vertex(lambda i: i.history.last_gradient[0])
        self.last_update = per_vertex(lambda i: i.history.last_update[0])
        self.log_scale = cat([i.history.log_scale.reshape(1, 3) for i in instances])

    def slices(self):
        for i, o, c in zip(self.instances, self.offsets, self.count_list):
            yield i, slice(int(o), int(o) + c)


def energy(x, P):
    """Inertia, membrane, bending, links, body contact with friction and the floor: what autograd differentiates."""
    e = ((0.5 / (H * H)) * P.mass * (x - P.y).square().sum(-1) * P.free).sum()
    t = P.tris
    x0 = x[t[:, 0]]
    e1, e2 = x[t[:, 1]] - x0, x[t[:, 2]] - x0
    b = P.memb
    f0 = e1 * b[:, 0:1] + e2 * b[:, 2:3]
    f1 = e1 * b[:, 1:2] + e2 * b[:, 3:4]
    E00 = 0.5 * ((f0 * f0).sum(-1) - 1)
    E11 = 0.5 * ((f1 * f1).sum(-1) - 1)
    E01 = 0.5 * (f0 * f1).sum(-1)
    e = e + (P.memb_on * b[:, 4] * P.stretch * (0.5 * b[:, 5] * E00 ** 2 + 0.5 * b[:, 6] * E11 ** 2 + 2 * b[:, 7] * E01 ** 2)).sum()
    # Strain-rate Rayleigh damping as Tailor's NeDO path has it: a potential in the change of strain since the step
    # began, with the current deformation held fixed, whose gradient is exactly the solver's damping force.
    s0 = P.x_start[t[:, 0]]
    d1 = e1 - (P.x_start[t[:, 1]] - s0)
    d2 = e2 - (P.x_start[t[:, 2]] - s0)
    df0 = d1 * b[:, 0:1] + d2 * b[:, 2:3]
    df1 = d1 * b[:, 1:2] + d2 * b[:, 3:4]
    g0, g1 = f0.detach(), f1.detach()
    damp = 0.5 * b[:, 5] * (g0 * df0).sum(-1) ** 2 + 0.5 * b[:, 6] * (g1 * df1).sum(-1) ** 2 +         0.5 * b[:, 7] * ((g0 * df1).sum(-1) + (g1 * df0).sum(-1)) ** 2
    e = e + (P.memb_on * b[:, 4] * P.stretch * P.tri_kd * damp).sum()
    if P.tets is not None:
        # Stable Neo-Hookean, as src/nedo's Deformable (shifted Lame).
        t = P.tets
        x0 = x[t[:, 0]]
        Ds = torch.stack([x[t[:, 1]] - x0, x[t[:, 2]] - x0, x[t[:, 3]] - x0], -1)
        F = Ds @ P.tet_dminv
        J = torch.linalg.det(F)
        mu, lam = P.tet_lame[:, 0], P.tet_lame[:, 1]
        I = (F * F).sum((-2, -1))
        e = e + (P.tet_vol * (0.5 * mu * (I - 3) + 0.5 * lam * (J - 1 - mu / lam) ** 2)).sum()
    if len(P.hinges):
        hv = P.hinges
        theta = dihedral(x[hv[:, 0]], x[hv[:, 1]], x[hv[:, 2]], x[hv[:, 3]])
        started = dihedral(P.x_start[hv[:, 0]], P.x_start[hv[:, 1]], P.x_start[hv[:, 2]], P.x_start[hv[:, 3]])
        e = e + (0.5 * P.hinge_k * wrap(theta - P.hinge_rest) ** 2).sum()
        e = e + (0.5 * P.hinge_k * P.hinge_kd * wrap(theta - started) ** 2).sum()
    if len(P.links):
        d = x[P.links[:, 0]] - x[P.links[:, 1]]
        length = d.norm(dim=-1)
        over = torch.where(P.link_closed, length, torch.relu(length - P.link_limit))
        e = e + (0.5 * P.link_k * over ** 2).sum()
    # Body: cubic contact on the tangent planes found at the step's start; friction with the load lagged.
    r = P.radius
    pen = torch.relu(r - ((x - P.plane_p) * P.plane_n).sum(-1))
    load = (BODY_K * pen * pen / r).detach()
    rel = x - P.x_start - P.plane_d
    tangent = rel - (rel * P.plane_n).sum(-1, keepdim=True) * P.plane_n
    dist = tangent.norm(dim=-1)
    eps = FRICTION_VELOCITY * H
    ratio = torch.clamp(dist / eps, max=1.0)
    work = torch.where(dist < eps, dist * ratio * (1 - ratio / 3), dist - eps / 3)
    floor_pen = torch.relu(r - (x[:, 1] - P.floor))
    contact = BODY_K * pen ** 3 / (3 * r) + P.mu * load * work + BODY_K * floor_pen ** 3 / (3 * r)
    return e + (contact * P.free).sum()


def cloth_contact_gradient(x, inst, out):
    """Adds one instance's cloth-cloth cubic contact gradient (reference Warp kernels) into out (its rows)."""
    pairs = inst.pairs
    if pairs is None or (len(pairs.vertex_ids) == 0 and len(pairs.edge_a) == 0):
        return
    from nedo.energy.kernels import build_primitive_spheres, cloth_ee_gradient, cloth_vt_gradient
    from nedo.warp_utils import from_torch
    g = inst.g
    st = g.contact_static
    xw = from_torch(x.detach().contiguous(), dtype=wp.vec3)
    cw = from_torch(inst.x_start.contiguous(), dtype=wp.vec3)
    gw = from_torch(out, dtype=wp.vec3)
    wp.launch(build_primitive_spheres, dim=st["dim"], inputs=[xw, st["faces"], st["edges"], st["fs"], st["es"]])
    eps = FRICTION_VELOCITY * H
    mu = inst.mat.friction
    if len(pairs.vertex_ids):
        n = len(pairs.vertex_ids)
        wp.launch(cloth_vt_gradient, dim=n,
                  inputs=[xw, cw, st["faces"], st["fs"], from_torch(pairs.vertex_ids), from_torch(pairs.face_ids),
                          g.self_radius, CLOTH_K, mu, eps, st["empty"], n, gw])
    if len(pairs.edge_a):
        n = len(pairs.edge_a)
        wp.launch(cloth_ee_gradient, dim=n,
                  inputs=[xw, cw, st["edges"], st["es"], from_torch(pairs.edge_a), from_torch(pairs.edge_b),
                          g.self_radius, CLOTH_K, mu, eps, 1e-5, st["empty"], n, gw])


def contact_static(g, device):
    from nedo.warp_utils import from_torch
    model = g.ref_model
    faces = model.faces.int().contiguous()
    edges = model.edges.int().contiguous()
    fs = torch.empty((len(faces), 4), device=device)
    es = torch.empty((len(edges), 4), device=device)
    empty = torch.empty(0, dtype=torch.int32, device=device)
    return dict(keep=(faces, edges, fs, es, empty), faces=from_torch(faces), edges=from_torch(edges),
                fs=from_torch(fs, dtype=wp.vec4), es=from_torch(es, dtype=wp.vec4), empty=from_torch(empty),
                dim=max(len(faces), len(edges)))


def gradient(x, P):
    x = x.detach().requires_grad_(True)
    with torch.enable_grad():
        (grad,) = torch.autograd.grad(energy(x, P), x)
    grad = grad.contiguous()
    for inst, sl in P.slices():
        cloth_contact_gradient(x[sl], inst, grad[sl])
    return grad.masked_fill(P.held[:, None], 0.0)


def jacobi_diagonal(x, P):
    """A diagonal estimate of the incremental potential's Hessian per vertex: inertia, membrane, bending, links and
    body contact. The teacher's preconditioner (the paper finds NeDO learns about this)."""
    n = len(x)
    d = P.mass / (H * H)
    t = P.tris
    b = P.memb
    c = torch.stack([-(b[:, 0] + b[:, 2]), b[:, 0], b[:, 2]], 1), torch.stack([-(b[:, 1] + b[:, 3]), b[:, 1], b[:, 3]], 1)
    k = (b[:, 5] + b[:, 6] + b[:, 7]) * b[:, 4] * P.stretch
    tri = k[:, None] * (c[0] ** 2 + c[1] ** 2)
    d = d.index_add(0, t.reshape(-1), tri.reshape(-1))
    if len(P.hinges):
        hv = P.hinges
        e = (x[hv[:, 1]] - x[hv[:, 0]]).norm(dim=-1).clamp_min(1e-6)
        a1 = torch.linalg.cross(x[hv[:, 1]] - x[hv[:, 0]], x[hv[:, 2]] - x[hv[:, 0]]).norm(dim=-1).clamp_min(1e-12)
        a2 = torch.linalg.cross(x[hv[:, 3]] - x[hv[:, 0]], x[hv[:, 1]] - x[hv[:, 0]]).norm(dim=-1).clamp_min(1e-12)
        g2 = (e / a1) ** 2 + (e / a2) ** 2
        d = d.index_add(0, hv[:, 2], P.hinge_k * (e / a1) ** 2).index_add(0, hv[:, 3], P.hinge_k * (e / a2) ** 2)
        d = d.index_add(0, hv[:, 0], P.hinge_k * 0.25 * g2).index_add(0, hv[:, 1], P.hinge_k * 0.25 * g2)
    if len(P.links):
        d = d.index_add(0, P.links[:, 0], P.link_k).index_add(0, P.links[:, 1], P.link_k)
    r = P.radius
    pen = torch.relu(r - ((x - P.plane_p) * P.plane_n).sum(-1))
    floor_pen = torch.relu(r - (x[:, 1] - P.floor))
    d = d + 2 * BODY_K * (pen + floor_pen) / r
    return d.clamp_min(1e-12)


def teacher_step(x, g, P, batch):
    """The teacher's update per instance: the Jacobi-preconditioned step scaled to the line-search optimum, the
    curvature along it read from the gradient at its far end."""
    p = -g / jacobi_diagonal(x, P)[:, None]
    p = p.masked_fill(P.held[:, None], 0.0)
    g1 = gradient(x + p, P)
    seg = lambda v: torch.zeros(batch, device=x.device).index_add_(0, P.objects, v)
    d0 = seg((g * p).sum(-1))
    d1 = seg((g1 * p).sum(-1))
    t = torch.where((d0 < 0) & (d1 - d0 > 0), -d0 / (d1 - d0).clamp_min(1e-30), torch.ones_like(d0))
    return p * t.clamp(0.0, 2.0)[P.objects][:, None]


# Bodies -----------------------------------------------------------------------------------------------------------

@wp.kernel
def _closest_on_body(mesh: wp.uint64, points: wp.array(dtype=wp.vec3), max_dist: float,
                     face: wp.array(dtype=wp.int32), bary: wp.array(dtype=wp.vec3), sign: wp.array(dtype=float)):
    i = wp.tid()
    q = wp.mesh_query_point_sign_normal(mesh, points[i], max_dist)
    if q.result:
        face[i] = q.face
        bary[i] = wp.vec3(q.u, q.v, 1.0 - q.u - q.v)
        sign[i] = q.sign
    else:
        face[i] = -1


class BodyTrack:
    """A mannequin skinned to a mocap clip, posed on the GPU each step."""

    def __init__(self, sizes, device):
        m = bodylib.Mannequin.sized(height=sizes["height"] / 100, chest=sizes["chest"] / 100,
                                    waist=sizes["waist"] / 100, hip=sizes["hip"] / 100)
        import trimesh
        v, f = m.mesh(0.015)
        tm = trimesh.Trimesh(v, f, process=False)
        tm.merge_vertices(digits_vertex=3)
        tm.update_faces(tm.nondegenerate_faces())
        tm.remove_unreferenced_vertices()
        self.rest = np.asarray(tm.vertices, np.float32)
        self.faces = np.asarray(tm.faces, np.int32)
        self.joints = m.joints()
        self.weights = torch.as_tensor(bodylib.skin_weights(self.rest, self.joints), device=device)
        self.rest_t = torch.as_tensor(self.rest, device=device)
        self.faces_t = torch.as_tensor(self.faces, device=device)
        self.device = device

    def skin(self, points, motion, frames):
        """Positions of rest points (n x 3, torch) at the given motion frames (list of ints): len x n x 3."""
        w = torch.as_tensor(bodylib.skin_weights(points.cpu().numpy(), self.joints), device=self.device)
        return self.pose(points, w, motion, frames)

    def prepare_motion(self, motion):
        """Bone matrices and posed joints for every frame of a clip, on the GPU, so posing a step is pure tensor work."""
        motion.mats = torch.as_tensor(np.stack([r.as_matrix() for r in motion.rotations]), dtype=torch.float32,
                                      device=self.device)  # bones x frames x 3 x 3
        motion.posed = torch.as_tensor(bodylib.pose(self.joints, motion.rotations, motion.root), dtype=torch.float32,
                                       device=self.device)  # frames x joints x 3
        if not hasattr(self, "joints_t"):
            self.joints_t = torch.as_tensor(self.joints, dtype=torch.float32, device=self.device)
            self.bone_start = torch.as_tensor([bodylib.J[a] for _n, a, _b, _p in bodylib.BONES], device=self.device)

    def pose(self, points, weights, motion, frames):
        if not hasattr(motion, "mats"):
            self.prepare_motion(motion)
        idx = torch.as_tensor(frames, device=self.device)
        mats = motion.mats[:, idx]                       # bones x f x 3 x 3
        starts = self.joints_t[self.bone_start]          # bones x 3
        posed = motion.posed[idx][:, self.bone_start]    # f x bones x 3
        local = points[None, :, :] - starts[:, None, :]  # bones x n x 3
        moved = torch.einsum("bfij,bnj->fbni", mats, local) + posed[:, :, None, :]
        return torch.einsum("nb,fbni->fni", weights, moved)


def body_planes(body_points, body_faces, prev_points, x, max_dist=0.05):
    """Per cloth vertex: closest point on the body (now), outward normal, and how that point moved this step."""
    mesh = wp.Mesh(points=wp.from_torch(body_points.contiguous(), dtype=wp.vec3),
                   indices=wp.from_torch(body_faces.reshape(-1).contiguous().int()))
    n = len(x)
    face = torch.empty(n, dtype=torch.int32, device=x.device)
    bary = torch.empty((n, 3), device=x.device)
    sign = torch.empty(n, device=x.device)
    wp.launch(_closest_on_body, dim=n, inputs=[mesh.id, wp.from_torch(x.contiguous(), dtype=wp.vec3), max_dist,
                                               wp.from_torch(face), wp.from_torch(bary, dtype=wp.vec3), wp.from_torch(sign)])
    hit = face >= 0
    f = body_faces[face.clamp_min(0).long()].long()
    # warp's (u, v) weight the face's first and second vertices; the third takes the rest
    p_now = (body_points[f] * bary[..., None]).sum(1)
    p_prev = (prev_points[f] * bary[..., None]).sum(1)
    tri = body_points[f]
    fn = torch.linalg.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0])
    fn = fn / fn.norm(dim=-1, keepdim=True).clamp_min(1e-12)
    d = x - p_now
    dl = d.norm(dim=-1, keepdim=True)
    normal = torch.where(dl > 1e-6, d / dl.clamp_min(1e-12) * sign[:, None], fn)
    far = ~hit
    p_now = torch.where(far[:, None], x - 1.0 * fn, p_now)  # far away: a plane a metre behind never touches
    normal = torch.where(far[:, None], fn, normal)
    disp = torch.where(far[:, None], torch.zeros_like(p_now), p_now - p_prev)
    return p_now.detach(), normal.detach(), disp.detach()


# Instances --------------------------------------------------------------------------------------------------------

@dataclass
class Instance:
    g: Garment
    mat: Material
    budget: int
    horizon: int
    x: torch.Tensor
    v: torch.Tensor
    v_last: torch.Tensor
    held: torch.Tensor
    history: History
    link_closed: torch.Tensor
    link_limit: torch.Tensor
    body: BodyTrack = None
    motion: object = None
    frame: int = 0
    garment_weights: torch.Tensor = None
    floor: float | None = None
    # per step
    x_start: torch.Tensor = None
    y: torch.Tensor = None
    candidate: torch.Tensor = None
    planes: tuple = None
    pairs: object = None
    body_now: torch.Tensor = None
    steps: int = 0
    iteration: int = 0


class Trainer:
    def __init__(self, args, device):
        self.args = args
        self.device = device
        self.rng = random.Random(args.seed)
        index = json.loads((Path(args.garments) / "index.json").read_text())
        self.garments = []
        for entry in index:
            g = load_garment(Path(args.garments) / entry["file"], entry, device)
            g.ref_model = reference_model(g, args.reference)
            g.contact_static = contact_static(g, device)
            self.garments.append(g)
        print("garments", len(self.garments), flush=True)
        self.bodies = {}
        for g in self.garments:
            key = g.body
            if key not in self.bodies:
                self.bodies[key] = BodyTrack(g.sizes, device)
        points, clips, names = bodylib.load_mocap(args.mocap)
        self.mocap = (points, clips, names)
        # Every 20th clip is held out for evaluation.
        self.train_clips = [i for i in range(len(names)) if i % 20 != 0]
        self.eval_clips = [i for i in range(len(names)) if i % 20 == 0]
        from nedo.collision.hash import Detector
        from nedo.config import SolverConfig
        self.detectors = {id(g): Detector(g.ref_model, SolverConfig()) for g in self.garments}
        self.net = LearnedOptimizer().to(device)
        if args.dir_init > 0:
            # A small random direction head, so updates carry a learning signal from the first step.
            torch.nn.init.normal_(self.net.direction_head[-1].weight, std=args.dir_init)
        if args.resume:
            self.net.load_state_dict(torch.load(args.resume, map_location=device, weights_only=True)["network"])
        mats = [p for p in self.net.parameters() if p.ndim == 2]
        rest = [p for p in self.net.parameters() if p.ndim != 2]
        if args.optimizer == "muon":
            self.opts = [torch.optim.Muon(mats, lr=args.lr, adjust_lr_fn="match_rms_adamw", weight_decay=0.0),
                         torch.optim.AdamW(rest, lr=args.lr, weight_decay=0.0)]
        else:
            # A tiny eps: once the step scale is small, so are the gradients, and the default eps would freeze learning.
            self.opts = [torch.optim.AdamW(self.net.parameters(), lr=args.lr, weight_decay=0.0, eps=args.eps)]
        self.step = 0

    # --- instance lifecycle
    def horizons(self):
        unlocked = min(len(HORIZONS), 1 + self.step // self.args.unlock)
        return HORIZONS[max(0, unlocked - 6):unlocked]

    def new_instance(self):
        if self.args.solids > 0 and self.rng.random() < self.args.solids:
            return self.new_solid()
        g = self.rng.choice(self.garments)
        if self.args.soft:
            # The paper's ranges: membrane stiffness 5 to 25 N/m (Tailor's fabrics are hundreds of times stiffer),
            # bending down to near nothing, density 0.1 to 1 kg/m^2. The trained network still handles stiff fabric.
            fabric_k = float((g.memb[:, 5] + g.memb[:, 6]).mean() * 0.5)
            mat = Material(stretch=self.rng.uniform(5.0, 25.0) / max(fabric_k, 1e-6), bend=10 ** self.rng.uniform(-3, 0),
                           density=self.rng.uniform(0.1, 1.0) / max(float(g.mass.sum() / g.memb[:, 4].sum()), 1e-6),
                           friction=self.rng.uniform(0.1, 1.5))
        else:
            mat = Material(stretch=10 ** self.rng.uniform(-0.7, 0.7), bend=10 ** self.rng.uniform(-1, 1),
                           density=self.rng.uniform(0.5, 2.0), friction=self.rng.uniform(0.1, 1.2))
        n = len(g.mass)
        held = ~g.movable
        roll = self.rng.random()
        sewing = g.start is not None and roll < self.args.sewing
        free = not sewing and roll < self.args.sewing + self.args.free
        inst = Instance(g=g, mat=mat, budget=self.rng.choice(BUDGETS), horizon=self.rng.choice(self.horizons()),
                        x=None, v=torch.zeros(n, 3, device=self.device), v_last=torch.zeros(n, 3, device=self.device),
                        held=held.clone(), history=self.net.initial_history(torch.zeros(1, n, 3, device=self.device)),
                        link_closed=g.link_closed.clone(), link_limit=g.link_limit.clone())
        inst.body = self.bodies[g.body]
        if self.rng.random() < self.args.pins:
            # A few pinned vertices, so the network learns to work around held ones.
            for i in self.rng.sample(range(n), k=min(n, self.rng.randint(1, 6))):
                inst.held[i] = True
        if free:
            # No body: the garment falls freely, or hangs from its top edge.
            inst.free = True
            if self.args.free_horizons:
                # Long rollouts so the network sees cloth come to rest and stay there.
                inst.horizon = self.rng.choice([int(h) for h in self.args.free_horizons.split(",")])
            inst.x = g.drape.clone()
            inst.motion = None
            inst.body_now = inst.body.rest_t
            inst.floor = None
            if self.rng.random() < 0.6:
                top = g.drape[:, 1] > g.drape[:, 1].max() - 0.02
                if self.rng.random() < self.args.hang_points:
                    # Hung by one to three points of its top edge (corners, clips), not the whole edge.
                    ids = torch.nonzero(top).flatten().tolist()
                    top = torch.zeros_like(top)
                    for i in self.rng.sample(ids, k=min(len(ids), self.rng.randint(1, 3))):
                        top[i] = True
                inst.held = inst.held | top
            elif self.rng.random() < self.args.props:
                # Dropped onto a static prop standing on the floor.
                inst.prop = make_prop(self.rng, self.device, g.drape)
                inst.floor = float(inst.prop[0][:, 1].min())
        elif sewing:
            inst.x = g.start.clone()
            inst.link_closed = g.start_links["closed"].clone()
            inst.link_limit = g.start_links["limit"].clone()
            inst.motion = None
            inst.body_now = inst.body.rest_t
            inst.floor = float(inst.body.rest[:, 1].min())
        else:
            span = int(math.ceil(inst.horizon * H * 30)) + 3
            while True:
                clip = self.rng.choice(self.train_clips)
                pts = self.mocap[0][self.mocap[1] == clip]
                if len(pts) >= span + 1:
                    break
            start = self.rng.randrange(0, max(1, len(pts) - span))
            inst.motion = bodylib.motion(pts[start:start + span], inst.body.joints, dt=H, lead_in=0.0)
            if g.skin is None:
                g.skin = torch.as_tensor(bodylib.skin_weights(g.drape.cpu().numpy(), inst.body.joints), device=self.device)
            inst.garment_weights = g.skin
            both = inst.body.pose(g.drape, inst.garment_weights, inst.motion, [0, 1])
            inst.x = both[0].clone()
            inst.v = ((both[1] - both[0]) / H) * g.movable[:, None]
            inst.v_last = inst.v.clone()
            inst.body_now = inst.body.pose(inst.body.rest_t, inst.body.weights, inst.motion, [0])[0]
            inst.floor = None
        inst.x = torch.where(g.movable[:, None], inst.x, g.drape if not sewing else inst.x)
        self.orient(inst)
        self.prepare(inst)
        return inst

    def new_solid(self):
        """A soft solid dropped onto the floor, or hung by its top layer."""
        g = make_solid(self.rng, self.device)
        n = len(g.mass)
        mat = Material(density=10 ** self.rng.uniform(math.log10(50), math.log10(2000)) / 1000.0,
                       friction=self.rng.uniform(0.1, 1.2), youngs=10 ** self.rng.uniform(3, 5),
                       poisson=self.rng.uniform(0.1, 0.45))
        inst = Instance(g=g, mat=mat, budget=self.rng.choice(BUDGETS), horizon=self.rng.choice(self.horizons()),
                        x=g.drape.clone(), v=torch.zeros(n, 3, device=self.device),
                        v_last=torch.zeros(n, 3, device=self.device), held=torch.zeros(n, dtype=torch.bool, device=self.device),
                        history=self.net.initial_history(torch.zeros(1, n, 3, device=self.device)),
                        link_closed=g.link_closed, link_limit=g.link_limit)
        inst.body = next(iter(self.bodies.values()))
        inst.body_now = inst.body.rest_t
        inst.free = True
        inst.motion = None
        inst.floor = 0.0
        if self.rng.random() < self.args.crush:
            # On the floor under a plate that comes down and squashes it to 30-70% of its height, then holds.
            inst.x = inst.x - torch.tensor([0.0, float(inst.x[:, 1].min()), 0.0], device=self.device)
            lo, hi = inst.x.min(0).values, inst.x.max(0).values
            half = 0.75 * float((hi - lo)[[0, 2]].max())
            mid = (0.5 * (lo + hi)).cpu().numpy()
            gap = self.rng.uniform(0.0, 0.03)
            corners = np.array([[mid[0] + sx * half, float(hi[1]) + gap + sy * 0.05, mid[2] + sz * half]
                                for sx in (-1, 1) for sy in (0, 1) for sz in (-1, 1)])
            faces = np.array([[0, 1, 3], [0, 3, 2], [4, 6, 7], [4, 7, 5], [0, 4, 5], [0, 5, 1],
                              [2, 3, 7], [2, 7, 6], [0, 2, 6], [0, 6, 4], [1, 5, 7], [1, 7, 3]])
            inst.prop = (torch.as_tensor(corners, dtype=torch.float32, device=self.device),
                         torch.as_tensor(faces, dtype=torch.int32, device=self.device))
            inst.prop_speed = self.rng.uniform(0.2, 1.0)
            inst.prop_travel = gap + self.rng.uniform(0.3, 0.7) * float(hi[1])
            if self.args.free_horizons:
                inst.horizon = self.rng.choice([int(h) for h in self.args.free_horizons.split(",")])
        elif self.rng.random() < 0.3:
            top = g.drape[:, 1] > g.drape[:, 1].max() - 0.005
            inst.held = top
        self.orient(inst)
        self.prepare(inst)
        return inst

    def orient(self, inst):
        """A random frame for the network to see this instance in (a share of instances, from --rotate)."""
        if self.rng.random() < getattr(self.args, "rotate", 0.0):
            q = [self.rng.gauss(0.0, 1.0) for _ in range(4)]
            w, x, y, z = (v / math.sqrt(sum(c * c for c in q)) for v in q)
            inst.rot = torch.tensor([[1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)],
                                     [2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)],
                                     [2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)]], device=self.device)

    def prepare(self, inst):
        """Start a time step: inertial target, body planes, contact detection, adaptive initial guess."""
        g = inst.g
        inst.x_start = inst.x.clone()
        gvec = GRAVITY.to(self.device)
        inst.y = torch.where(g.movable[:, None], inst.x + H * inst.v + H * H * gvec, inst.x)
        if getattr(inst, "prop", None) is not None:
            pts, faces = inst.prop
            speed = getattr(inst, "prop_speed", 0.0)
            if speed > 0.0:
                down = lambda k: torch.tensor([0.0, -min(speed * H * k, inst.prop_travel), 0.0], device=self.device)
                inst.planes = body_planes(pts + down(inst.steps + 1), faces, pts + down(inst.steps), inst.x)
            else:
                inst.planes = body_planes(pts, faces, pts, inst.x)
            inst.body_next = inst.body_now
        elif getattr(inst, "free", False):
            up = torch.tensor([0.0, 1.0, 0.0], device=self.device).expand_as(inst.x)
            inst.planes = ((inst.x - up).contiguous(), up.contiguous(), torch.zeros_like(inst.x))
            inst.body_next = inst.body_now
        elif inst.motion is not None:
            nxt = min(inst.frame + 1, len(inst.motion.root) - 1)
            body_next = inst.body.pose(inst.body.rest_t, inst.body.weights, inst.motion, [nxt])[0]
            inst.planes = body_planes(body_next, inst.body.faces_t, inst.body_now, inst.x)
            inst.body_next = body_next
        else:
            inst.planes = body_planes(inst.body_now, inst.body.faces_t, inst.body_now, inst.x)
            inst.body_next = inst.body_now
        inst.pairs = self.detectors[id(g)].detect(inst.x, self.args.query_radius, capture=False) if id(g) in self.detectors else None
        fell = torch.clamp(((inst.v - inst.v_last) * gvec / 9.81).sum(-1, keepdim=True) / H, 0.0, 9.81)
        guess = inst.x + H * inst.v + H * H * fell * (gvec / 9.81)
        inst.candidate = torch.where(inst.held[:, None], inst.x, guess)
        inst.iteration = 0

    def commit(self, inst):
        g = inst.g
        inst.v_last = inst.v
        inst.v = torch.where(inst.held[:, None], torch.zeros_like(inst.v), (inst.candidate - inst.x_start) / H)
        inst.x = inst.candidate
        inst.steps += 1
        inst.frame += 1
        inst.body_now = inst.body_next
        if inst.motion is None and inst.steps % SEAM_CLOSE_SUBSTEPS == 0:
            keep = 1.0 - g.seam_close_rate
            open_seam = g.link_seam & ~inst.link_closed
            inst.link_limit = torch.where(open_seam, g.link_rest + (inst.link_limit - g.link_rest) * keep, inst.link_limit)
            closing = open_seam & (g.link_rest <= 1e-6) & (inst.link_limit <= 1e-4)
            inst.link_closed = inst.link_closed | closing
            inst.link_limit = torch.where(closing, torch.zeros_like(inst.link_limit), inst.link_limit)

    def unstable(self, inst):
        x = inst.candidate
        return not bool(torch.isfinite(x).all()) or float((x - inst.x_start).abs().max()) > 0.5

    # --- training
    def train(self):
        args = self.args
        pool = [self.new_instance() for _ in range(args.pool)]
        out = Path(args.out)
        out.mkdir(parents=True, exist_ok=True)
        log = (out / "log.jsonl").open("a")
        t0 = time.time()
        ratios = []
        while self.step < args.steps:
            lr = 1e-7 + 0.5 * (args.lr - 1e-7) * (1 + math.cos(math.pi * self.step / args.steps))
            for opt in self.opts:
                for group in opt.param_groups:
                    group["lr"] = lr
                opt.zero_grad(set_to_none=True)
            batch = self.rng.sample(range(len(pool)), args.batch)
            P = Pack([pool[k] for k in batch], self.device)
            grad_now = gradient(P.candidate, P)
            # The network works in each instance's frame; its history stays in that frame, its update returns to the world.
            update_r, raw, log_scale = self.net.forward_packed(
                gradient=torch.einsum("nij,nj->ni", P.rot, grad_now), last_gradient=P.last_gradient,
                last_update=P.last_update, log_scale=P.log_scale, pinned=P.held, graph=P.graph, objects=P.objects,
                counts=P.counts)
            update = torch.einsum("nji,nj->ni", P.rot, update_r)
            proposal = P.candidate + update.detach()
            grad_next = gradient(proposal, P)
            norm_next = torch.zeros(len(batch), device=self.device).index_add_(0, P.objects, grad_next.square().sum(-1)).sqrt()
            norm_now = torch.zeros(len(batch), device=self.device).index_add_(0, P.objects, grad_now.square().sum(-1)).sqrt()
            ok = torch.isfinite(norm_next) & (norm_next > 0)
            norm = norm_next if args.norm != "now" else norm_now
            if args.norm == "scale":
                # Divide out the step scale too, so each instance's parameter gradient is as large at a tiny scale as at
                # a big one; otherwise scales that shrink also shrink their own learning signal and never recover.
                norm = norm * log_scale.detach().mean(-1).exp()
            weight = torch.where(ok, 1.0 / norm.clamp_min(1e-30), torch.zeros_like(norm))[P.objects]
            safe_next = torch.nan_to_num(grad_next, nan=0.0, posinf=0.0, neginf=0.0)
            if args.norm == "param":
                # The paper's per-instance normalisation: each instance's parameter gradient scaled to unit length,
                # then averaged, so instances far from and near their optimum pull equally.
                params = [p for p in self.net.parameters()]
                total = [torch.zeros_like(p) for p in params]
                for b, (inst, sl) in enumerate(P.slices()):
                    if not bool(ok[b]):
                        continue
                    grads = torch.autograd.grad((update[sl] * safe_next[sl]).sum(), params, retain_graph=True, allow_unused=True)
                    grads = [torch.zeros_like(p) if gr is None else gr for p, gr in zip(params, grads)]
                    norm_b = torch.sqrt(sum(gr.square().sum() for gr in grads)).clamp_min(1e-30)
                    for t, gr in zip(total, grads):
                        t.add_(gr / norm_b / len(batch))
                for p, t in zip(params, total):
                    p.grad = t
            elif args.scale_target > 0:
                # The direction learns from the potential after the step, with the scale held fixed; the scale learns
                # to hit the line-search optimum along that step, read from the gradients at both ends.
                d = update.detach()
                seg = lambda v: torch.zeros(len(batch), device=self.device).index_add_(0, P.objects, v)
                gd0 = seg((grad_now * d).sum(-1))
                gd1 = seg((safe_next * d).sum(-1))
                curv = gd1 - gd0
                t = torch.where((gd0 < 0) & (curv > 0), -gd0 / curv.clamp_min(1e-30), torch.where(gd0 >= 0, 0.1, 3.0))
                target = log_scale.detach().mean(-1) + torch.log(t.clamp(1e-3, 1e3))
                fixed = log_scale.detach().exp()[P.objects] * self.net.last_direction
                energy_loss = (fixed * safe_next * weight[:, None]).sum() / len(batch)
                scale_loss = ((log_scale.mean(-1) - target)[ok] ** 2).mean() if bool(ok.any()) else log_scale.sum() * 0
                (energy_loss + args.scale_target * scale_loss).backward()
            else:
                (update * safe_next * weight[:, None]).sum().div(len(batch)).backward()
            ratios.append((norm_next / norm_now.clamp_min(1e-20)).detach())
            # One read back per step: which instances blew up or moved implausibly far.
            moved = torch.zeros(len(batch), device=self.device).index_reduce_(
                0, P.objects, (proposal - P.x_start).abs().amax(-1), "amax", include_self=False)
            bad = (~torch.isfinite(moved) | (moved > 0.5)).tolist()
            for b, (inst, sl) in enumerate(P.slices()):
                k = batch[b]
                inst.history = History(raw[sl][None].detach(), update_r[sl][None].detach(), log_scale[b].reshape(1, 1, 3).detach())
                inst.candidate = proposal[sl]
                inst.iteration += 1
                if bad[b]:
                    pool[k] = self.new_instance()
                    continue
                if inst.iteration >= inst.budget:
                    self.commit(inst)
                    if inst.steps >= inst.horizon or (inst.motion is not None and inst.frame >= len(inst.motion.root) - 1):
                        pool[k] = self.new_instance()
                    else:
                        self.prepare(inst)
            torch.nn.utils.clip_grad_norm_(self.net.parameters(), 1.0)
            for opt in self.opts:
                opt.step()
            self.step += 1
            if self.step % args.log_every == 0:
                r = torch.cat(ratios).cpu().numpy()
                ratios = []
                row = dict(step=self.step, seconds=round(time.time() - t0, 1), lr=lr, horizons=self.horizons(),
                           ratio_median=float(np.nanmedian(r)), ratio_mean_log10=float(np.nanmean(np.log10(np.maximum(r, 1e-12)))))
                log.write(json.dumps(row) + "\n")
                log.flush()
                print(json.dumps(row), flush=True)
            if self.step % args.save_every == 0 or self.step == args.steps:
                torch.save({"network": self.net.state_dict(), "step": self.step, "config": {"network": dict(
                    width=96, depth=1, initial_scale=1e-4)}}, out / "checkpoint.pt")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--garments", required=True)
    p.add_argument("--reference", required=True, help="checkout of github.com/zhojyu/nedo (code only)")
    p.add_argument("--mocap", default="X:/LilaData/autopose/poses.npz")
    p.add_argument("--out", required=True)
    p.add_argument("--steps", type=int, default=100000)
    p.add_argument("--unlock", type=int, default=0, help="steps per horizon unlock; 0 scales the paper's 5000/500K")
    p.add_argument("--pool", type=int, default=12)
    p.add_argument("--batch", type=int, default=8)
    p.add_argument("--lr", type=float, default=3e-4)
    p.add_argument("--sewing", type=float, default=0.25, help="share of instances sewing panels shut")
    p.add_argument("--solids", type=float, default=0.0, help="share of instances that are soft solids (tets) on a floor")
    p.add_argument("--free-horizons", default="", help="comma-separated horizons for free instances instead of the curriculum's")
    p.add_argument("--rotate", type=float, default=0.0, help="share of instances the network sees in a random frame")
    p.add_argument("--crush", type=float, default=0.0, help="share of soft solids squashed by a descending plate")
    p.add_argument("--props", type=float, default=0.0, help="share of falling (unhung) free instances dropped onto a box or sphere")
    p.add_argument("--hang-points", type=float, default=0.0, help="share of hanging instances held by 1 to 3 points instead of the whole top edge")
    p.add_argument("--free", type=float, default=0.0, help="share of instances with no body: falling or hanging")
    p.add_argument("--pins", type=float, default=0.1, help="share of instances with a few pinned vertices")
    p.add_argument("--query-radius", type=float, default=0.012)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--log-every", type=int, default=100)
    p.add_argument("--save-every", type=int, default=2000)
    p.add_argument("--resume", default="")
    p.add_argument("--dir-init", type=float, default=0.0, help="std of the direction head's last layer at start; 0 is zeros")
    p.add_argument("--scale-target", type=float, default=1.0,
                   help="weight of the line-search target on the step scale; 0 trains the scale from the potential alone")
    p.add_argument("--eps", type=float, default=1e-20, help="AdamW eps")
    p.add_argument("--soft", action="store_true", help="sample materials in the paper's (soft) ranges instead of around each fabric")
    p.add_argument("--optimizer", default="adamw", choices=["adamw", "muon"],
                   help="adamw converges in the step budget a single GPU affords; muon is the paper's")
    p.add_argument("--norm", default="param", choices=["param", "scale", "next", "now"], help="per-instance gradient normalisation")
    args = p.parse_args()
    if args.unlock <= 0:
        args.unlock = max(50, int(5000 * args.steps / 500000))
    sys.path.insert(0, str(Path(args.reference).resolve()))
    wp.init()
    torch.manual_seed(args.seed)
    trainer = Trainer(args, torch.device("cuda"))
    trainer.train()


if __name__ == "__main__":
    main()
