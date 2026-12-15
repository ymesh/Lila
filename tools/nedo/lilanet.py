"""Writes NeDO weights in Lila's .lilanet format (read by src/nedo/Network.cpp) and checks the C++ forward against
PyTorch.

    python -I lilanet.py export <checkpoint.pt> <out.lilanet>
    python -I lilanet.py fixture <out_dir>        random network + inputs + expected outputs for the C++ parity test
"""

import math
import struct
import sys
from pathlib import Path

import numpy as np
import torch

sys.path.insert(0, str(Path(__file__).resolve().parent))  # siblings, also under python -I
from network import History, LearnedOptimizer, MeshGraph

MAGIC = b"LNDO"
VERSION = 1


def _linear(out, layer):
    out.append(layer.weight.detach().float().cpu().numpy().ravel())
    out.append(layer.bias.detach().float().cpu().numpy().ravel())


def _norm(out, layer):
    out.append(layer.weight.detach().float().cpu().numpy().ravel())
    out.append(layer.bias.detach().float().cpu().numpy().ravel())


def export(net: LearnedOptimizer, path):
    parts = []
    _linear(parts, net.input_encoder[0])
    _linear(parts, net.input_encoder[2])
    for block in net.blocks:
        _norm(parts, block.norm1)
        _linear(parts, block.projection)
        _norm(parts, block.norm2)
        _linear(parts, block.mlp[0])
        _linear(parts, block.mlp[2])
    _norm(parts, net.output_norm)
    _linear(parts, net.direction_head[0])
    _linear(parts, net.direction_head[2])
    _linear(parts, net.scale_head[0])
    _linear(parts, net.scale_head[2])
    flat = np.concatenate(parts).astype("<f4")
    with open(path, "wb") as f:
        f.write(MAGIC)
        f.write(struct.pack("<IIIIf", VERSION, net.width, net.depth, 9, net.initial_scale))
        f.write(flat.tobytes())
    return flat.size


def load_checkpoint(path):
    data = torch.load(path, map_location="cpu", weights_only=True)
    cfg = data["config"]["network"]
    net = LearnedOptimizer(**cfg)
    net.load_state_dict(data["network"])
    return net.eval()


def grid_mesh(nx, ny):
    """A regular triangulated sheet, for fixtures."""
    idx = np.arange(nx * ny).reshape(ny, nx)
    a, b, c, d = idx[:-1, :-1].ravel(), idx[:-1, 1:].ravel(), idx[1:, :-1].ravel(), idx[1:, 1:].ravel()
    faces = np.concatenate([np.stack([a, b, d], 1), np.stack([a, d, c], 1)])
    return faces


def edges_of(faces):
    e = np.concatenate([faces[:, [0, 1]], faces[:, [1, 2]], faces[:, [2, 0]]])
    e = np.unique(np.sort(e, 1), axis=0)
    return e


def fixture(out_dir, seed=7):
    """A random network, three iterations on a 23 x 17 sheet with two pinned corners: inputs and outputs per step."""
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    torch.manual_seed(seed)
    net = LearnedOptimizer()
    with torch.no_grad():  # zero-initialised heads would make the fixture trivial
        for p in net.parameters():
            p.add_(0.05 * torch.randn_like(p))
    net.eval()
    nx, ny = 23, 17
    n = nx * ny
    faces = grid_mesh(nx, ny)
    edges = edges_of(faces)
    pinned = np.zeros(n, bool)
    pinned[[0, nx - 1]] = True
    graph = MeshGraph.from_edges(torch.as_tensor(edges.T), n)
    history = net.initial_history(torch.zeros(1, n, 3))
    rng = np.random.default_rng(seed)
    grads, updates, scales = [], [], []
    for it in range(3):
        g = torch.as_tensor(rng.normal(size=(1, n, 3)) * (10.0 ** rng.uniform(-3, 3)), dtype=torch.float32)
        with torch.no_grad():
            update, history = net(gradient=g, history=history, pinned=torch.as_tensor(pinned), graph=graph)
        applied = update.clone()
        applied[:, :5] *= 0.5  # pretend truncation shortened a few steps
        history = History(history.last_gradient, applied, history.log_scale)
        grads.append(g[0].numpy())
        updates.append(update[0].numpy())
        scales.append(history.log_scale.reshape(3).numpy())
    export(net, out / "random.lilanet")
    np.savetxt(out / "edges.txt", edges, fmt="%d")
    np.savetxt(out / "pinned.txt", np.flatnonzero(pinned), fmt="%d")
    for it in range(3):
        np.savetxt(out / f"gradient{it}.txt", grads[it], fmt="%.9g")
        np.savetxt(out / f"update{it}.txt", updates[it], fmt="%.9g")
        np.savetxt(out / f"logscale{it}.txt", scales[it], fmt="%.9g")


if __name__ == "__main__":
    if sys.argv[1] == "export":
        net = load_checkpoint(sys.argv[2])
        print("parameters", export(net, sys.argv[3]))
    elif sys.argv[1] == "fixture":
        fixture(sys.argv[2])
