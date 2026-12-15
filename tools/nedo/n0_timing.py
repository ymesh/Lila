"""N0: times the reference NeDO (private, stock checkpoint) on its example scenes and prints steady-state ms/step.

    python -I n0_timing.py <reference repo> <checkpoint> <out dir> <config name> [iterations ...]

Steady state skips the first 600 steps (compilation, CUDA graph capture). Effective FPS is 60 Hz frames per second
of wall clock, as the paper reports it.
"""

import json
import subprocess
import sys
from pathlib import Path

import yaml


def run(repo, checkpoint, out, name, iterations=None):
    repo = Path(repo)
    config = repo / "examples" / "configs" / f"{name}.yaml"
    if iterations:
        plan = yaml.safe_load(config.read_text())
        plan.setdefault("solver", {})["iterations"] = iterations
        plan["base_config"] = str((config.parent / plan["base_config"]).resolve())
        if "sequence" in plan:
            plan["sequence"] = str((config.parent / plan["sequence"]).resolve())
        config = Path(out) / f"{name}-{iterations}.yaml"
        config.parent.mkdir(parents=True, exist_ok=True)
        config.write_text(yaml.safe_dump(plan))
    target = Path(out) / f"{name}-{iterations or 'default'}"
    subprocess.run([sys.executable, "infer.py", "--config", str(config), "--weights", str(checkpoint),
                    "--output", str(target)], cwd=repo, check=True, stdout=subprocess.DEVNULL)
    rows = [json.loads(line) for line in (target / "metrics.jsonl").open()]
    a = next(r for r in rows if r["step"] >= 600)
    b = rows[-1]
    dt = yaml.safe_load((target / "plan.yaml").read_text()).get("physics", {}).get("dt", 1 / 300)
    ms = (b["seconds"] - a["seconds"]) / (b["step"] - a["step"]) * 1000
    steps_per_frame = round((1 / 60) / dt)
    return dict(scene=name, iterations=iterations, ms_per_step=round(ms, 3),
                effective_fps=round(1000 / (steps_per_frame * ms), 1),
                max_body_depth_mm=round(max(r.get("body_max_depth_mm", 0) for r in rows), 2))


if __name__ == "__main__":
    repo, checkpoint, out, name, *its = sys.argv[1:]
    for it in its or [None]:
        print(json.dumps(run(repo, checkpoint, out, name, int(it) if it else None)), flush=True)
