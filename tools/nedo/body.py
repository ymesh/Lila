"""Tailor's mannequin as a skinned body driven by mocap joint positions.

The mannequin is the same signed-distance shape Tailor builds (extensions/Tailor/Mannequin.cpp), meshed here with
marching cubes. Its joints are the cone ends of that shape; each mocap frame (the 19 canonical points written by
tools/autopose/prepare.py) poses the bones by rotation only, so the body keeps the mannequin's own proportions.
"""

from dataclasses import dataclass, field, replace

import numpy as np
from scipy.spatial.transform import Rotation, Slerp

JOINTS = [
    "pelvis", "spine_02", "spine_04", "neck_01", "head",
    "upperarm_l", "lowerarm_l", "hand_l", "thigh_l", "calf_l", "foot_l", "ball_l",
    "upperarm_r", "lowerarm_r", "hand_r", "thigh_r", "calf_r", "foot_r", "ball_r",
]
J = {name: i for i, name in enumerate(JOINTS)}

# (bone name, start joint, end joint, parent bone). Bones carry the mesh; the clavicle bones run from the chest point
# to the shoulder so the shoulders follow the chest.
BONES = [
    ("hips", "pelvis", "spine_02", None),
    ("chest", "spine_02", "spine_04", "hips"),
    ("neck", "spine_04", "neck_01", "chest"),
    ("head", "neck_01", "head", "neck"),
]
for s in "lr":
    BONES += [
        (f"clavicle_{s}", "spine_04", f"upperarm_{s}", "chest"),
        (f"upperarm_{s}", f"upperarm_{s}", f"lowerarm_{s}", f"clavicle_{s}"),
        (f"lowerarm_{s}", f"lowerarm_{s}", f"hand_{s}", f"upperarm_{s}"),
        (f"pelvis_{s}", "pelvis", f"thigh_{s}", "hips"),
        (f"thigh_{s}", f"thigh_{s}", f"calf_{s}", f"pelvis_{s}"),
        (f"calf_{s}", f"calf_{s}", f"foot_{s}", f"thigh_{s}"),
        (f"foot_{s}", f"foot_{s}", f"ball_{s}", f"calf_{s}"),
    ]
B = {b[0]: i for i, b in enumerate(BONES)}
# Offset bones whose rest layout differs between mocap skeletons and the mannequin: they ride their parent rigidly.
RIGID = {"pelvis_l", "pelvis_r", "clavicle_l", "clavicle_r"}


def _smin(a, b, k):
    h = np.clip(0.5 + 0.5 * (b - a) / k, 0.0, 1.0)
    return b * (1 - h) + a * h - k * h * (1.0 - h)


def _cone(p, a, b, ra, rb):
    ab = b - a
    t = np.clip(((p - a) @ ab) / (ab @ ab), 0.0, 1.0)
    return np.linalg.norm(p - (a + t[:, None] * ab), axis=1) - (ra * (1 - t) + rb * t)


def _ellipsoid(p, c, r):
    q = (p - c) / r
    return (np.linalg.norm(q, axis=1) - 1.0) * r.min()


K_DEPTH = 0.72


def _half_width(circumference):
    return circumference / (np.pi * (1.0 + K_DEPTH))


@dataclass
class Mannequin:
    """Tailor's Body, metres. Defaults match Body in extensions/Tailor/Blocks.h."""

    height: float = 1.8
    chest: float = 0.96
    waist: float = 0.82
    hip: float = 0.98
    shoulder_width: float = 0.46
    arm_length: float = 0.62
    inseam: float = 0.82
    neck: float = 0.38
    head: float = 0.57
    arm_angle: float = 0.785
    neck_height: float = 0.0

    @classmethod
    def sized(cls, height=1.8, chest=0.96, waist=0.82, hip=0.98, **extra):
        """As tailorMannequin builds it: lengths scale with height, girths as given."""
        base = cls()
        s = height / base.height
        return replace(base, height=height, shoulder_width=base.shoulder_width * s, arm_length=base.arm_length * s,
                       inseam=base.inseam * s, neck=base.neck * s, head=base.head * s, chest=chest, waist=waist,
                       hip=hip, **extra)

    def torso(self):
        return self.neck_height / 0.84 if self.neck_height > 0 else self.height

    def landmarks(self):
        t = self.torso()
        return dict(neck=t * 0.84, shoulder=t * 0.815, chest=t * 0.72, waist=t * 0.6, hip=t * 0.52, crotch=self.inseam)

    def _parts(self):
        y = self.landmarks()
        hipA, waistA, chestA = _half_width(self.hip), _half_width(self.waist), _half_width(self.chest)
        shoulderA = max(chestA * 0.85, self.shoulder_width * 0.5 - 0.05)
        sx = max(self.shoulder_width * 0.5, chestA + 0.06)
        arms = {}
        for s, side in ((1.0, "l"), (-1.0, "r")):
            joint = np.array([s * (sx - 0.045), y["shoulder"] - 0.065, 0.0])
            d = np.array([s * np.cos(self.arm_angle), -np.sin(self.arm_angle), 0.0])
            hipJ = np.array([s * hipA * 0.5, y["crotch"] + 0.06, 0.0])
            knee = np.array([s * hipA * 0.5, y["crotch"] * 0.55, 0.01])
            ankle = np.array([s * hipA * 0.52, 0.08, -0.01])
            arms[side] = dict(joint=joint, dir=d, elbow=joint + d * (self.arm_length * 0.48),
                              wrist=joint + d * self.arm_length, hipJ=hipJ, knee=knee, ankle=ankle)
        return y, hipA, waistA, chestA, shoulderA, arms

    def sdf(self, p):
        y, hipA, waistA, chestA, shoulderA, arms = self._parts()
        y0, y1 = y["crotch"] + 0.03, y["shoulder"] - 0.04
        py = p[:, 1]
        a = np.where(py < y["waist"], hipA + (waistA - hipA) * np.clip((py - y["hip"]) / (y["waist"] - y["hip"]), 0, 1),
                     np.where(py < y["chest"], waistA + (chestA - waistA) * (py - y["waist"]) / (y["chest"] - y["waist"]),
                              chestA + (shoulderA - chestA) * np.clip((py - y["chest"]) / (y1 - y["chest"]), 0, 1)))
        flat = np.clip((py - y["chest"]) / (y1 - y["chest"]), 0, 1)
        bz = a * (K_DEPTH * (1 - flat) + 0.6 * flat)
        section = (np.sqrt((p[:, 0] / a) ** 2 + (p[:, 2] / bz) ** 2) - 1.0) * bz
        d = np.maximum(section, np.maximum(y0 - py, py - y1))
        k = 0.035
        for side, s in (("l", 1.0), ("r", -1.0)):
            m = arms[side]
            d = _smin(d, _cone(p, np.array([s * 0.04, y["shoulder"] - 0.08, -0.01]), m["joint"], 0.048, 0.046), k)
            d = _smin(d, _cone(p, m["joint"], m["elbow"], 0.046, 0.038), 0.02)
            d = _smin(d, _cone(p, m["elbow"], m["wrist"], 0.04, 0.034), 0.015)
            d = _smin(d, _cone(p, m["wrist"] + m["dir"] * 0.03, m["wrist"] + m["dir"] * 0.1, 0.036, 0.03), 0.02)
            d = _smin(d, _cone(p, m["hipJ"], m["knee"], hipA * 0.52, 0.055), k)
            d = _smin(d, _cone(p, m["knee"], m["ankle"], 0.052, 0.035), 0.02)
            ax = m["ankle"][0]
            d = _smin(d, _cone(p, np.array([ax, 0.04, -0.04]), np.array([ax, 0.035, 0.15]), 0.04, 0.035), 0.03)
        neckR = self.neck / (2 * np.pi)
        d = _smin(d, _cone(p, np.array([0, y["shoulder"] - 0.06, -0.01]), np.array([0, y["neck"] + 0.07, 0.0]),
                           neckR * 1.05, neckR * 0.92), k)
        headH = self.height - y["neck"]
        headR = self.head / (2 * np.pi)
        d = _smin(d, _ellipsoid(p, np.array([0, self.height - headH * 0.42, 0.01]),
                                np.array([headR * 0.85, headH * 0.44, headR * 1.05])), 0.03)
        return d

    def mesh(self, cell=0.012):
        from skimage.measure import marching_cubes
        reach = self.shoulder_width * 0.5 + self.arm_length + 0.15
        lo = np.array([-reach, -0.02, -0.3])
        hi = np.array([reach, self.height + 0.05, 0.35])
        n = ((hi - lo) / cell).astype(int) + 2
        axes = [lo[i] + np.arange(n[i]) * cell for i in range(3)]
        grid = np.stack(np.meshgrid(*axes, indexing="ij"), -1).reshape(-1, 3)
        phi = self.sdf(grid).reshape(n)
        verts, faces, _, _ = marching_cubes(phi, 0.0, spacing=(cell, cell, cell))
        verts = verts + lo
        # marching_cubes winds faces with normals toward increasing phi (outward); keep that.
        return verts.astype(np.float32), faces[:, ::-1].astype(np.int32).copy() if _inward(verts, faces) else faces.astype(np.int32)

    def joints(self):
        """Rest positions of the 19 canonical points on this mannequin (A-pose)."""
        y, hipA, _, _, _, arms = self._parts()
        headH = self.height - y["neck"]
        out = np.zeros((len(JOINTS), 3))
        out[J["pelvis"]] = [0, y["crotch"] + 0.08, 0]
        out[J["spine_02"]] = [0, y["waist"], 0]
        out[J["spine_04"]] = [0, y["chest"], 0]
        out[J["neck_01"]] = [0, y["neck"], 0]
        out[J["head"]] = [0, self.height - headH * 0.42, 0.01]
        for side in "lr":
            m = arms[side]
            out[J[f"upperarm_{side}"]] = m["joint"]
            out[J[f"lowerarm_{side}"]] = m["elbow"]
            out[J[f"hand_{side}"]] = m["wrist"]
            out[J[f"thigh_{side}"]] = m["hipJ"]
            out[J[f"calf_{side}"]] = m["knee"]
            out[J[f"foot_{side}"]] = m["ankle"]
            out[J[f"ball_{side}"]] = [m["ankle"][0], 0.035, 0.12]
        return out


def _inward(verts, faces):
    tri = verts[faces]
    n = np.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0])
    c = tri.mean(1) - verts.mean(0)
    return float((n * c).sum()) < 0.0


def _segment_distance(p, a, b):
    ab = b - a
    t = np.clip(((p - a) @ ab) / max(ab @ ab, 1e-12), 0.0, 1.0)
    return np.linalg.norm(p - (a + t[:, None] * ab), axis=1)


def skin_weights(points, rest_joints, falloff=0.03):
    """Per-point bone weights from distance to the rest bones, falling off smoothly so neighbouring points never jump.
    A limb fades out across the mid-plane, so the left foot never pulls the right one."""
    d = np.stack([_segment_distance(points, rest_joints[J[a]], rest_joints[J[b]]) for _, a, b, _ in BONES], 1)
    w = np.exp(-(d - d.min(1, keepdims=True)) / falloff)
    u = np.clip((points[:, 0] + 0.04) / 0.08, 0.0, 1.0)
    left = u * u * (3 - 2 * u)
    for i, (name, *_rest) in enumerate(BONES):
        if name.endswith("_l"):
            w[:, i] *= left
        elif name.endswith("_r"):
            w[:, i] *= 1.0 - left
    w[w < 1e-4] = 0.0
    return (w / w.sum(1, keepdims=True)).astype(np.float32)


def _align(u, v):
    """Smallest rotation taking unit vectors u to v (batched), as Rotation."""
    axis = np.cross(u, v)
    s = np.linalg.norm(axis, axis=-1)
    c = (u * v).sum(-1)
    angle = np.arctan2(s, c)
    fallback = np.cross(u, np.array([1.0, 0.0, 0.0]))
    fallback = np.where(np.linalg.norm(fallback, axis=-1, keepdims=True) < 1e-6, np.cross(u, [0.0, 0.0, 1.0]), fallback)
    axis = np.where(s[..., None] > 1e-9, axis / np.maximum(s, 1e-12)[..., None],
                    fallback / np.linalg.norm(fallback, axis=-1, keepdims=True))
    return Rotation.from_rotvec(axis * angle[..., None])


def _unit(v):
    return v / np.maximum(np.linalg.norm(v, axis=-1, keepdims=True), 1e-9)


def _frame(points):
    """Hips frame: X toward the left hip, Y up the spine, Z forward."""
    x = _unit(points[..., J["thigh_l"], :] - points[..., J["thigh_r"], :])
    up = _unit(points[..., J["spine_04"], :] - points[..., J["pelvis"], :])
    z = _unit(np.cross(x, up))
    y = np.cross(z, x)
    return Rotation.from_matrix(np.stack([x, y, z], -1))


def bone_rotations(mocap, rest_joints):
    """World rotation of every bone per frame (frames x bones), each bone turned from its rest direction onto the
    mocap's, starting from its parent's rotation so twist follows the parent."""
    frames = len(mocap)
    rot = [None] * len(BONES)
    root = _frame(mocap) * _frame(rest_joints[None]).inv()
    for i, (name, a, b, parent) in enumerate(BONES):
        base = root if parent is None else rot[B[parent]]
        if name in RIGID:
            rot[i] = base
            continue
        rest_dir = _unit(rest_joints[J[b]] - rest_joints[J[a]])
        carried = base.apply(np.broadcast_to(rest_dir, (frames, 3)))
        target = _unit(mocap[:, J[b]] - mocap[:, J[a]])
        rot[i] = _align(carried, target) * base
    return rot


def pose(rest_joints, rotations, root_position):
    """Joint positions per frame with the mannequin's bone lengths: forward kinematics from the pelvis."""
    frames = len(root_position)
    out = np.zeros((frames, len(JOINTS), 3))
    out[:, J["pelvis"]] = root_position
    for i, (name, a, b, parent) in enumerate(BONES):
        out[:, J[b]] = out[:, J[a]] + rotations[i].apply(np.broadcast_to(rest_joints[J[b]] - rest_joints[J[a]], (frames, 3)))
    return out


def deform(points, weights, rest_joints, rotations, posed_joints):
    """Linear blend skinning of rest points (n x 3) to every frame: frames x n x 3."""
    frames = len(posed_joints)
    out = np.zeros((frames, len(points), 3), np.float32)
    for i, (name, a, b, parent) in enumerate(BONES):
        w = weights[:, i]
        idx = np.flatnonzero(w > 0)
        if not len(idx):
            continue
        mats = rotations[i].as_matrix().astype(np.float32)  # frames x 3 x 3
        local = (points[idx] - rest_joints[J[a]]).astype(np.float32)
        moved = np.einsum("fij,nj->fni", mats, local) + posed_joints[:, J[a]][:, None].astype(np.float32)
        out[:, idx] += w[idx][None, :, None] * moved
    return out


@dataclass
class Motion:
    """A mocap clip resampled to the sim rate, with a lead-in from the mannequin's rest pose."""

    rotations: list = field(default_factory=list)
    root: np.ndarray = None
    times: np.ndarray = None


def motion(mocap_cm, rest_joints, dt=1.0 / 300.0, fps=30.0, lead_in=0.5, floor=True):
    """Bone rotations and root path for a clip of canonical points (frames x 19 x 3, cm, Y up), at time step dt."""
    pts = np.asarray(mocap_cm, np.float64) / 100.0
    leg_rest = np.linalg.norm(rest_joints[J["thigh_l"]] - rest_joints[J["calf_l"]]) + \
        np.linalg.norm(rest_joints[J["calf_l"]] - rest_joints[J["foot_l"]])
    leg = (np.linalg.norm(pts[:, J["thigh_l"]] - pts[:, J["calf_l"]], axis=1) +
           np.linalg.norm(pts[:, J["calf_l"]] - pts[:, J["foot_l"]], axis=1)).mean()
    scale = leg_rest / max(leg, 1e-6)
    src_t = np.arange(len(pts)) / fps
    t = np.minimum(np.arange(0.0, src_t[-1] + 1e-9, dt), src_t[-1])
    rots = bone_rotations(pts, rest_joints)
    root = pts[:, J["pelvis"]] * scale
    root[:, [0, 2]] -= root[0, [0, 2]]
    out_rot = [Slerp(src_t, r)(t) for r in rots]
    out_root = np.stack([np.interp(t, src_t, root[:, k]) for k in range(3)], 1)
    if lead_in > 0:
        lead = np.arange(0.0, lead_in, dt)
        u = (lead / lead_in)[:, None]
        u = u * u * (3 - 2 * u)
        start = rest_joints[J["pelvis"]]
        lead_root = start * (1 - u) + out_root[0] * u
        lead_rot = []
        for r in out_rot:
            pair = Rotation.concatenate([Rotation.identity(), r[0]])
            lead_rot.append(Slerp([0.0, 1.0], pair)(u[:, 0]))
        out_rot = [Rotation.concatenate([a, b]) for a, b in zip(lead_rot, out_rot)]
        out_root = np.concatenate([lead_root, out_root])
        t = np.arange(len(out_root)) * dt
    m = Motion(out_rot, out_root, t)
    if floor:
        posed = pose(rest_joints, m.rotations, m.root)
        lowest = np.minimum(posed[:, J["ball_l"], 1], posed[:, J["ball_r"], 1]).min()
        m.root[:, 1] += rest_joints[J["ball_l"], 1] - lowest
    return m


def load_mocap(path="X:/LilaData/autopose/poses.npz"):
    d = np.load(path, allow_pickle=True)
    return d["points"], d["clip"], d["names"]


def clip_points(points, clips, names, name):
    idx = int(np.flatnonzero(names == name)[0])
    return points[clips == idx]
