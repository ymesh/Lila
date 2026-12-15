# NeDO trainer

Trains the weights Lila's NeDO solver ships with (`resources/models/nedo.lilanet`), studio-side. You end up with a `.lilanet` file Lila reads in place of the shipped one.

## Get it working

1. Make a venv outside the repository and install the packages: `torch` (CUDA build), `warp-lang`, `numpy`, `scipy`, `pyyaml`, `trimesh`, `scikit-image`, and on Windows `triton-windows`.
2. Clone https://github.com/zhojyu/nedo (Apache-2.0). The trainer uses its collision detection and contact kernels. Never load its checkpoint.
3. Convert the mocap with `tools/autopose/prepare.py` (see `tools/autopose/DATA-PROVENANCE.md`).
4. Make garments with a Lila batch run: `lilabatch -b tools/nedo/make_garments.py <garments dir>`.
5. Train, then export:

```
python -I train.py --garments <garments dir> --reference <nedo checkout> --mocap <poses.npz> --out runs/main --optimizer muon --lr 1e-4 --norm next --scale-target 0 --free 0.15
python -I evaluate.py --garments <garments dir> --reference <nedo checkout> --weights runs/main/checkpoint.pt
python -I lilanet.py export runs/main/checkpoint.pt nedo.lilanet
```

Point Lila at other weights by replacing `resources/models/nedo.lilanet`. Tests read `LILA_NEDO_WEIGHTS` instead.

## Troubleshooting

**The residual ratio stays at 1.0.** The step scale collapsed. Use `--optimizer muon --lr 1e-4 --norm next`. AdamW with these losses collapses.

**"rest triangles must have positive area".** A garment has degenerate rest triangles; the trainer falls back on the drape for contact filtering, so this only appears from an old copy.

## Options

`train.py --help` lists them. The ones that matter: `--steps` (300K takes about five hours on an RTX 5080), `--free` and `--sewing` (shares of falling or hanging garments and garments sewing shut), `--pins`, `--soft` (the paper's soft material ranges instead of Tailor's fabrics).
