# Adapted from nedo/nn/network.py in https://github.com/zhojyu/nedo (Copyright 2026 the NeDO authors, Apache-2.0).
# Changes: graph construction from an edge list, History kept here, no fused inference path.
"""The NeDO network in PyTorch: what tools/nedo trains and src/nedo/Network.cpp mirrors."""

from dataclasses import dataclass
import math

import torch
from torch import nn

MIN_LOG_SCALE = -20.0


@dataclass
class History:
    last_gradient: torch.Tensor
    last_update: torch.Tensor
    log_scale: torch.Tensor

    @classmethod
    def zeros(cls, like, initial_scale=1e-4):
        return cls(torch.zeros_like(like), torch.zeros_like(like),
                   like.new_full((*like.shape[:-2], 1, 3), math.log(initial_scale)))

    def detach(self):
        return History(self.last_gradient.detach(), self.last_update.detach(), self.log_scale.detach())


def soft_clip(value):
    return 10.0 * torch.tanh(value / 10.0)


def free_rms(value, pinned):
    peak = value.abs().amax(dim=(1, 2), keepdim=True)
    scaled = value / torch.where(peak > 0, peak, torch.ones_like(peak))
    count = ((~pinned).sum(-1, keepdim=True)[..., None] * value.shape[-1]).clamp_min(1) if pinned.dim() > 1 else \
        ((~pinned).sum() * value.shape[-1]).clamp_min(1)
    mean_square = scaled.square().sum(dim=(1, 2), keepdim=True) / count
    tiny = torch.finfo(value.dtype).tiny
    return (peak * mean_square.clamp_min(tiny).sqrt()).clamp_min(tiny)


@dataclass(frozen=True)
class MeshGraph:
    neighbors: torch.Tensor
    row_ptr: torch.Tensor
    nnz: int = 0

    @classmethod
    def from_edges(cls, edges, vertices):
        """edges: 2 x E undirected. Each vertex lists itself and its neighbours."""
        edges = edges.long()
        loops = torch.arange(vertices, device=edges.device).expand(2, -1)
        allpairs = torch.cat((edges, edges.flip(0), loops), dim=1)
        allpairs = torch.unique(allpairs, dim=1)
        sources, destinations = allpairs
        order = torch.argsort(destinations * vertices + sources)
        neighbors = sources[order]
        counts = torch.bincount(destinations, minlength=vertices)
        row_ptr = torch.cat((counts.new_zeros(1), counts.cumsum(0)))
        return cls(neighbors, row_ptr, int(neighbors.numel()))

    @classmethod
    def concat(cls, graphs, offsets):
        """One graph of disjoint meshes, vertex ids shifted by offsets."""
        neighbors = torch.cat([g.neighbors + o for g, o in zip(graphs, offsets)])
        rows, base = [graphs[0].row_ptr[:1]], 0
        for g in graphs:
            rows.append(g.row_ptr[1:] + base)
            base += g.nnz
        return cls(neighbors, torch.cat(rows), base)

    def neighbor_mean(self, values):
        mean = torch.nn.functional.embedding_bag(
            self.neighbors, values.flatten(1).float(), self.row_ptr, mode="mean", include_last_offset=True)
        return mean.to(values.dtype).reshape_as(values)


class MeanGraphBlock(nn.Module):
    def __init__(self, width):
        super().__init__()
        self.norm1 = nn.LayerNorm(width)
        self.projection = nn.Linear(width, width)
        self.norm2 = nn.LayerNorm(width)
        self.mlp = nn.Sequential(nn.Linear(width, 4 * width), nn.GELU(), nn.Linear(4 * width, width))

    def forward(self, x, graph):
        mean = graph.neighbor_mean(self.norm1(x))
        x = x + self.projection(mean)
        return x + self.mlp(self.norm2(x))


class LearnedOptimizer(nn.Module):
    """Graph network predicting per-vertex update directions and a carried per-axis log step scale."""

    def __init__(self, width=96, depth=1, initial_scale=1e-4):
        super().__init__()
        self.width = width
        self.depth = depth
        self.initial_scale = initial_scale
        self.input_encoder = nn.Sequential(nn.Linear(9, width), nn.SiLU(), nn.Linear(width, width))
        self.blocks = nn.ModuleList(MeanGraphBlock(width) for _ in range(depth))
        self.output_norm = nn.LayerNorm(width)
        self.direction_head = nn.Sequential(nn.Linear(width, width), nn.SiLU(), nn.Linear(width, 3))
        self.scale_head = nn.Sequential(nn.Linear(width, width), nn.SiLU(), nn.Linear(width, 3))
        nn.init.zeros_(self.direction_head[-1].weight)
        nn.init.zeros_(self.direction_head[-1].bias)
        nn.init.zeros_(self.scale_head[-1].weight)
        nn.init.constant_(self.scale_head[-1].bias, math.log(3.0))

    def forward(self, *, gradient, history, pinned, graph):
        """gradient: 1 x V x 3 (one object). pinned: V bool."""
        batch, vertices, _ = gradient.shape
        mask = pinned[None, :, None]
        raw = gradient.detach().masked_fill(mask, 0)
        rms = free_rms(raw, pinned)
        tiny = torch.finfo(history.last_update.dtype).tiny
        update_scale = history.log_scale.exp().clamp_min(tiny)
        features = torch.cat((
            soft_clip(raw / rms),
            soft_clip(history.last_gradient.masked_fill(mask, 0) / rms),
            soft_clip(history.last_update.masked_fill(mask, 0) / update_scale),
        ), dim=-1)
        hidden = self.input_encoder(features.flatten(0, 1))
        for block in self.blocks:
            hidden = block(hidden, graph)
        normalized = self.output_norm(hidden)
        direction = torch.tanh(self.direction_head(normalized)).reshape(batch, vertices, 3)
        pooled = normalized.reshape(batch, vertices, -1).mean(dim=1, keepdim=True)
        controller = 2.0 * torch.tanh(self.scale_head(pooled) / 2.0) - 1.0
        log_scale = (history.log_scale + controller).clamp_min(MIN_LOG_SCALE)
        update = log_scale.exp() * direction
        update = update.masked_fill(mask, 0)
        return update, History(raw, update, log_scale)

    def forward_packed(self, *, gradient, last_gradient, last_update, log_scale, pinned, graph, objects, counts):
        """Several objects at once: gradient N x 3 with objects[i] the object of vertex i (0..B-1), counts B vertex
        counts, log_scale B x 3. Each object keeps its own gradient RMS, pooled features and scale, exactly as if
        run alone. Returns the update N x 3, the masked gradient and the new B x 3 log scale."""
        B = len(counts)
        mask = pinned[:, None]
        raw = gradient.detach().masked_fill(mask, 0)
        peak = torch.zeros(B, device=raw.device).scatter_reduce(0, objects, raw.abs().amax(-1), "amax", include_self=True)
        safe_peak = torch.where(peak > 0, peak, torch.ones_like(peak))
        scaled = raw / safe_peak[objects][:, None]
        free = torch.zeros(B, device=raw.device).index_add_(0, objects, (~pinned).float()).clamp_min(1) * 3
        ms = torch.zeros(B, device=raw.device).index_add_(0, objects, scaled.square().sum(-1)) / free
        tiny = torch.finfo(raw.dtype).tiny
        rms = (peak * ms.clamp_min(tiny).sqrt()).clamp_min(tiny)
        update_scale = log_scale.exp().clamp_min(tiny)
        features = torch.cat((
            soft_clip(raw / rms[objects][:, None]),
            soft_clip(last_gradient.masked_fill(mask, 0) / rms[objects][:, None]),
            soft_clip(last_update.masked_fill(mask, 0) / update_scale[objects]),
        ), dim=-1)
        hidden = self.input_encoder(features)
        for block in self.blocks:
            hidden = block(hidden, graph)
        normalized = self.output_norm(hidden)
        direction = torch.tanh(self.direction_head(normalized))
        pooled = torch.zeros(B, normalized.shape[-1], device=raw.device).index_add_(0, objects, normalized)
        pooled = pooled / counts[:, None].float()
        controller = 2.0 * torch.tanh(self.scale_head(pooled) / 2.0) - 1.0
        new_log_scale = (log_scale + controller).clamp_min(MIN_LOG_SCALE)
        update = (new_log_scale.exp()[objects] * direction).masked_fill(mask, 0)
        self.last_direction = direction.masked_fill(mask, 0)
        return update, raw, new_log_scale

    def initial_history(self, positions):
        return History.zeros(positions, self.initial_scale)
