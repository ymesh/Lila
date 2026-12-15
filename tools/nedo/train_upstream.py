"""Trains NeDO weights with the reference trainer (github.com/zhojyu/nedo, nedo/train) on Lila's own data only.

    python -I train_upstream.py --reference <nedo checkout> --config <checkout>/train.yaml --output <run dir> [--resume ...]

The reference GarmentDataset (SMPL, VTO-Dataset, HOOD, ContourCraft) is replaced by upstream_data.LilaGarmentDataset
before training starts, so none of that data is read.
"""

import argparse
import os
import sys
from pathlib import Path

os.environ.setdefault("OMP_NUM_THREADS", "4")
os.environ.setdefault("PYTORCH_ALLOC_CONF", "expandable_segments:True")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--reference", required=True, type=Path)
    p.add_argument("--config", required=True, type=Path)
    p.add_argument("--output", required=True, type=Path)
    p.add_argument("--resume", type=Path)
    p.add_argument("--steps", type=int)
    args = p.parse_args()
    sys.path.insert(0, str(args.reference.resolve()))
    sys.path.insert(0, str(Path(__file__).resolve().parent))

    import nedo.train.pool as pool
    from nedo.train import load_train_config, train
    import upstream_data

    pool.GarmentDataset = upstream_data.LilaGarmentDataset
    train(load_train_config(args.config), args.output, resume=args.resume, steps=args.steps)


if __name__ == "__main__":
    main()
