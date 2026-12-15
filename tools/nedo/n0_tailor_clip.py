"""N0: runs a Tailor garment on the mannequin through a CMU clip in the reference NeDO implementation (private, stock
checkpoint), to compare its look and speed with Tailor's own solvers.

    python -I n0_tailor_clip.py <garment.json from tailorExportSimData> <reference repo> <checkpoint> <out dir> [clip]

Writes garment.npz, body.npz and a scene config in the reference repo's example format, then runs its infer.py.
"""

import json
import subprocess
import sys
from pathlib import Path

import numpy as np
import trimesh
import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))  # siblings, also under python -I
import body as bodylib  # noqa: E402


def pattern_rest(d):
    """The flat pattern as rest shape (uv in metres, z = 0); the reference aligns each panel to the drape itself."""
    uv = np.asarray(d.get("uv") or [], np.float32)
    if len(uv) != len(d["positions"]):
        return np.asarray(d["rest"], np.float32)
    return np.concatenate([uv, np.zeros((len(uv), 1), np.float32)], 1)


def main(garment_path, repo, checkpoint, out, clip="cmu/02_01.amc"):
    out = Path(out)
    scene = out / "scene"
    scene.mkdir(parents=True, exist_ok=True)
    d = json.loads(Path(garment_path).read_text())
    drape = np.asarray(d["positions"], np.float32)
    tris = np.asarray(d["triangles"], np.int64)
    links = np.asarray(d["links"], np.float64).reshape(-1, 7)
    seams = links[(links[:, 2] == 0) & (links[:, 3] > 0)][:, :2].astype(np.int64)  # closed seams only
    np.savez(scene / "garment.npz",
             cloth_positions=drape, cloth_velocities=np.zeros_like(drape), rest=pattern_rest(d),
             triangles=tris, component_id=np.asarray(d["panel"], np.int64),
             stitch_indices=np.stack([seams[:, 0], seams[:, 1], seams[:, 1]], 1) if len(seams) else np.zeros((0, 3), np.int64),
             stitch_ratio=np.zeros(len(seams), np.float32))

    m = bodylib.Mannequin()
    v, f = m.mesh(0.015)
    tm = trimesh.Trimesh(v, f, process=False)
    tm.merge_vertices(digits_vertex=3)
    tm.update_faces(tm.nondegenerate_faces())
    tm.remove_unreferenced_vertices()
    rest = np.asarray(tm.vertices, np.float32)
    joints = m.joints()
    weights = bodylib.skin_weights(rest, joints)
    points, clips, names = bodylib.load_mocap()
    pts = bodylib.clip_points(points, clips, names, clip)
    motion = bodylib.motion(pts, joints, dt=1.0 / 30.0, fps=30.0, lead_in=0.5)
    posed = bodylib.pose(joints, motion.rotations, motion.root)
    bodies = bodylib.deform(rest, weights, joints, motion.rotations, posed)
    np.savez(scene / "body.npz", vertices=bodies, timestamps=motion.times, body_triangles=np.asarray(tm.faces, np.int64))

    plan = {
        "base_config": str((Path(repo) / "config.yaml").resolve()),
        "sequence": str(scene.resolve()),
        "material": {"density": 0.15, "tri_ke": 20.0, "tri_ka": 30.0, "edge_ke": 0.0005, "friction": 0.5},
        "physics": {"body_contact_radius": 0.004, "body_contact_stiffness": 2000.0},
        "solver": {"iterations": 5, "query_radius": 0.01},
        "stitch_stiffness": 1000.0,
        "save_stride": 10,
        "check_stride": 60,
    }
    cfg = out / "tailor-clip.yaml"
    cfg.write_text(yaml.safe_dump(plan))
    result = out / "rollout"
    subprocess.run([sys.executable, "infer.py", "--config", str(cfg.resolve()), "--weights", str(Path(checkpoint).resolve()),
                    "--output", str(result.resolve())], cwd=repo, check=True)
    rows = [json.loads(line) for line in (result / "metrics.jsonl").open()]
    a = next((r for r in rows if r["step"] >= 600), rows[0])
    b = rows[-1]
    ms = (b["seconds"] - a["seconds"]) / max(1, b["step"] - a["step"]) * 1000
    print(json.dumps({"garment": Path(garment_path).stem, "clip": clip, "vertices": len(drape), "steps": b["step"],
                      "ms_per_step": round(ms, 3), "max_body_depth_mm": max(r.get("body_max_depth_mm", 0) for r in rows),
                      "edge_max": max(r["edge_max"] for r in rows)}))


if __name__ == "__main__":
    main(*sys.argv[1:])
