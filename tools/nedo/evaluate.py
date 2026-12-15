"""Scores NeDO weights on fixed held-out instances: how much of the incremental potential 10 iterations remove, and
how far the gradient norm falls. Same energies and instances as train.py, clips from the held-out set.

    python -I evaluate.py --garments <dir> --reference <checkout> --weights <checkpoint.pt> [--instances 24]
"""

import argparse
import json
import sys
from pathlib import Path

import torch
import warp as wp

sys.path.insert(0, str(Path(__file__).resolve().parent))  # siblings, also under python -I
import train as T  # noqa: E402


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--garments", required=True)
    p.add_argument("--reference", required=True)
    p.add_argument("--weights", required=True)
    p.add_argument("--mocap", default="X:/LilaData/autopose/poses.npz")
    p.add_argument("--instances", type=int, default=24)
    p.add_argument("--iterations", type=int, default=10)
    p.add_argument("--seed", type=int, default=12345)
    args = p.parse_args()
    sys.path.insert(0, str(Path(args.reference).resolve()))
    wp.init()
    a = argparse.Namespace(garments=args.garments, reference=args.reference, mocap=args.mocap, resume=args.weights,
                           lr=0.0, seed=args.seed, sewing=0.25, pins=0.0, query_radius=0.012, unlock=1, steps=1,
                           dir_init=0.0, norm="now", optimizer="adamw", eps=1e-20, soft=False, scale_target=0.0, free=0.0, solids=0.0)
    tr = T.Trainer(a, torch.device("cuda"))
    tr.train_clips = tr.eval_clips  # held-out motion only
    tr.step = 10**9  # every horizon unlocked
    torch.manual_seed(args.seed)
    drops, ratios = [], []
    with torch.no_grad():
        for _ in range(args.instances):
            inst = tr.new_instance()
            P = T.Pack([inst], tr.device)
            e0 = float(T.energy(P.candidate, P))
            g0 = float(T.gradient(P.candidate, P).norm())
            for _it in range(args.iterations):
                P = T.Pack([inst], tr.device)
                g = T.gradient(P.candidate, P)
                u, raw, ls = tr.net.forward_packed(gradient=g, last_gradient=P.last_gradient, last_update=P.last_update,
                                                   log_scale=P.log_scale, pinned=P.held, graph=P.graph,
                                                   objects=P.objects, counts=P.counts)
                inst.history = T.History(raw[None], u[None], ls[0].reshape(1, 1, 3))
                inst.candidate = P.candidate + u
            P = T.Pack([inst], tr.device)
            e1 = float(T.energy(P.candidate, P))
            g1 = float(T.gradient(P.candidate, P).norm())
            drops.append((e0 - e1) / max(abs(e0), 1e-12))
            ratios.append(g1 / max(g0, 1e-30))
    drops_t, ratios_t = torch.tensor(drops), torch.tensor(ratios)
    print(json.dumps({"weights": args.weights, "instances": args.instances, "iterations": args.iterations,
                      "energy_drop_mean": float(drops_t.mean()), "energy_drop_median": float(drops_t.median()),
                      "residual_ratio_median": float(ratios_t.median()), "diverged": int((ratios_t > 10).sum())}))


if __name__ == "__main__":
    main()
