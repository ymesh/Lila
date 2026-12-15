"""Lila's own training data for the reference NeDO trainer (github.com/zhojyu/nedo, nedo/train).

The reference trainer reads SMPL bodies, VTO-Dataset motions and HOOD/ContourCraft garments. LilaGarmentDataset
stands in for its GarmentDataset with the same sample() contract, built only from data cleared for shipping (see
DATA-PROVENANCE.md): Tailor garments made by make_garments.py, Tailor's mannequin from body.py in three sizes, and
CMU + ACCAD motion from autopose's poses.npz (every twentieth clip held out, as evaluate.py does).
"""

import json
import math
from pathlib import Path

import numpy as np
import torch

import body as bodylib

GARMENTS = Path("X:/LilaData/nedo/garments")
MOCAP = Path("X:/LilaData/autopose/poses.npz")


def weld(garment):
    """One closed garment mesh from Tailor's panels: points sewn together by a zero-length seam become one point."""
    n = len(garment["positions"])
    parent = list(range(n))

    def root(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    links = np.asarray(garment["links"], np.float64).reshape(-1, 7)
    for a, b, kind, _closed, _limit, rest, _k in links:
        if kind == 0 and rest <= 1e-6:
            ra, rb = root(int(a)), root(int(b))
            if ra != rb:
                parent[max(ra, rb)] = min(ra, rb)
    roots = np.array([root(i) for i in range(n)])
    unique, index = np.unique(roots, return_inverse=True)
    positions = np.asarray(garment["positions"], np.float64)
    welded = np.zeros((len(unique), 3))
    np.add.at(welded, index, positions)
    welded /= np.bincount(index)[:, None]
    tris = index[np.asarray(garment["triangles"], np.int64).reshape(-1, 3)]
    keep = (tris[:, 0] != tris[:, 1]) & (tris[:, 1] != tris[:, 2]) & (tris[:, 0] != tris[:, 2])
    movable = np.ones(len(unique), bool)
    np.logical_and.at(movable, index, np.asarray(garment["movable"], bool))
    welded, tris, pinned = manifold(welded, tris[keep], ~movable)
    return welded.astype(np.float32), tris, pinned


def manifold(points, tris, pinned):
    """Where three or more panels met at one seam, the triangles past the first two get their own copy of that edge."""
    points, pinned, tris = list(points), list(pinned), tris.copy()
    while True:
        owners = {}
        for f, t in enumerate(tris):
            for k in range(3):
                a, b = int(t[k]), int(t[(k + 1) % 3])
                owners.setdefault((min(a, b), max(a, b)), []).append(f)
        extra = {f for faces in owners.values() if len(faces) > 2 for f in faces[2:]}
        if not extra:
            break
        for (a, b), faces in owners.items():
            if len(faces) <= 2:
                continue
            for f in faces[2:]:
                for k in range(3):
                    if int(tris[f, k]) in (a, b):
                        points.append(points[int(tris[f, k])])
                        pinned.append(pinned[int(tris[f, k])])
                        tris[f, k] = len(points) - 1
    return np.asarray(points), tris, np.asarray(pinned, bool)


def smooth_weights(weights, faces, rounds=200):
    """Diffuses skinning weights over the cloth mesh, so loose cloth (skirts, ponchos, trouser crotches) doesn't split
    between limbs where neighbouring points were nearest to different bones."""
    edges = torch.cat([faces[:, [0, 1]], faces[:, [1, 2]], faces[:, [2, 0]]])
    edges = torch.cat([edges, edges.flip(1)])
    degree = torch.zeros(len(weights), device=weights.device).index_add_(0, edges[:, 0], torch.ones(len(edges), device=weights.device))
    for _ in range(rounds):
        summed = torch.zeros_like(weights).index_add_(0, edges[:, 0], weights[edges[:, 1]])
        weights = 0.5 * weights + 0.5 * summed / degree.clamp_min(1)[:, None]
    return weights / weights.sum(1, keepdim=True).clamp_min(1e-12)


class Body:
    """A mannequin size, meshed once and posed on the GPU by linear blend skinning to the mocap joints."""

    def __init__(self, sizes, device):
        import trimesh
        m = bodylib.Mannequin.sized(height=sizes["height"] / 100, chest=sizes["chest"] / 100,
                                    waist=sizes["waist"] / 100, hip=sizes["hip"] / 100)
        v, f = m.mesh(0.015)
        tm = trimesh.Trimesh(v, f, process=False)
        tm.merge_vertices(digits_vertex=3)
        tm.update_faces(tm.nondegenerate_faces())
        tm.remove_unreferenced_vertices()
        self.device = device
        self.joints = m.joints()
        self.rest = torch.as_tensor(np.asarray(tm.vertices, np.float32), device=device)
        self.faces = torch.as_tensor(np.asarray(tm.faces, np.int64), device=device)
        self.weights = self.skin_weights(self.rest)
        self.joints_t = torch.as_tensor(self.joints, dtype=torch.float32, device=device)
        self.bone_start = torch.as_tensor([bodylib.J[a] for _n, a, _b, _p in bodylib.BONES], device=device)

    def skin_weights(self, points):
        return torch.as_tensor(bodylib.skin_weights(points.cpu().numpy(), self.joints), dtype=torch.float32,
                               device=self.device)

    def surface_weights(self, points):
        """Skinning weights for cloth: each point takes those of the nearest body point, so it moves with the skin."""
        nearest = torch.cat([torch.cdist(chunk, self.rest).argmin(1) for chunk in points.split(4096)])
        return self.weights[nearest]

    def pose(self, points, weights, motion, frames):
        """Points (n x 3) skinned to the given frames of a motion: frames x n x 3."""
        mats = torch.as_tensor(np.stack([r[frames].as_matrix() for r in motion.rotations]), dtype=torch.float32,
                               device=self.device)                                   # bones x f x 3 x 3
        posed = torch.as_tensor(bodylib.pose(self.joints, [r[frames] for r in motion.rotations], motion.root[frames]),
                                dtype=torch.float32, device=self.device)[:, self.bone_start]  # f x bones x 3
        local = points[None] - self.joints_t[self.bone_start][:, None]              # bones x n x 3
        moved = torch.einsum("bfij,bnj->fbni", mats, local) + posed[:, :, None]
        return torch.einsum("nb,fbni->fni", weights, moved)


class LilaGarmentDataset:
    """Drop-in for nedo.train.dataset.GarmentDataset: same sample() contract, Lila's data."""

    def __init__(self, config, *, device=None):
        from nedo.train.dataset import Sequence
        self.Sequence = Sequence
        self.config = config
        self.device = torch.device(device) if device is not None else torch.device("cpu")
        index = json.loads((GARMENTS / "index.json").read_text())
        self.bodies = {}
        self.garments = {}
        for entry in index:
            raw = json.loads((GARMENTS / entry["file"]).read_text())
            rest, faces, pinned = weld(raw)
            if len(faces) == 0:
                continue
            key = entry["body"]
            if key not in self.bodies:
                self.bodies[key] = Body({k: entry[k] for k in ("height", "chest", "waist", "hip")}, self.device)
            body = self.bodies[key]
            rest_t = torch.as_tensor(rest, device=self.device)
            self.garments[Path(entry["file"]).stem] = dict(
                rest=rest_t, faces=torch.as_tensor(faces, device=self.device),
                pinned=torch.as_tensor(pinned, device=self.device), body=key,
                weights=smooth_weights(body.surface_weights(rest_t), torch.as_tensor(faces, device=self.device)))
        self.names = sorted(self.garments)
        points, clips, names = bodylib.load_mocap(MOCAP)
        self.clips = [points[clips == i] for i in range(len(names)) if i % 20 != 0]
        self.clips = [c for c in self.clips if len(c) >= 8]
        self.queue = []
        print(f"Lila data: {len(self.names)} garments, {len(self.bodies)} bodies, {len(self.clips)} motion clips",
              flush=True)

    def __len__(self):
        return len(self.clips)

    def sample(self, generator, *, steps, factor: int):
        if not self.queue:
            self.queue = torch.randperm(len(self.clips), generator=generator).tolist()
        clip = self.clips[self.queue.pop()]
        name = self.names[int(torch.randint(len(self.names), (), generator=generator))]
        garment = self.garments[name]
        body = self.bodies[garment["body"]]
        intervals = math.ceil(steps / factor)
        steps = min(steps, (len(clip) - 1) * factor)
        intervals = min(intervals, len(clip) - 1)
        maximum = len(clip) - 1 - intervals
        start = 0 if maximum <= 0 else int(torch.randint(maximum + 1, (), generator=generator))
        motion = bodylib.motion(clip[start:start + intervals + 1], body.joints, dt=1.0 / (30 * factor), lead_in=0.0)
        frames = np.arange(steps + 1)
        body_frames = body.pose(body.rest, body.weights, motion, frames)
        initial = body.pose(garment["rest"], garment["weights"], motion, frames[:1])[0]
        pin_frames = None
        if bool(garment["pinned"].any()):
            pin_frames = body.pose(garment["rest"][garment["pinned"]], garment["weights"][garment["pinned"]], motion,
                                   frames)
        return self.Sequence(garment["rest"], garment["faces"], initial, body_frames, body.faces, garment["pinned"],
                             pin_frames, 1.0 / (30 * factor), name)
