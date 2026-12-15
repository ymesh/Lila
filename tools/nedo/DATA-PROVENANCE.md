# NeDO training data provenance

Everything the NeDO solver weights (`resources/models/nedo.lilanet`) are trained on, and what they are not trained on. Only the weights ship. Raw or converted data never goes into this repository or a Lila distribution.

## Body motion

- CMU Graphics Lab Motion Capture Database and the ACCAD Open Motion Project, as already cleared for the auto-poser: terms, local copies and the conversion to 19 canonical joint positions are recorded in `tools/autopose/DATA-PROVENANCE.md` (`X:\LilaData\mocap`, converted by `tools/autopose/prepare.py` to `X:\LilaData\autopose\poses.npz`).
- Every twentieth clip is held out for evaluation (`tools/nedo/evaluate.py`).
- AMASS and its SMPL bodies are not used.

## Bodies

- Tailor's own mannequin (`extensions/Tailor/Mannequin.cpp`), rebuilt in `tools/nedo/body.py` in three sizes (regular 180 cm, petite 158 cm, broad 188 cm) and skinned to the mocap joints. No scanned or third-party body model.

## Garments

- Tailor blocks draped on those mannequins by Lila itself (`tools/nedo/make_garments.py` with `tailorExportSimData`): tops, dresses, trousers, skirts, onesies, jumpsuits, overalls, cloaks, capes, ponchos, tabards, hoods and socks, each with a random Tailor fabric preset and particle distance, in placed and draped states.
- No HOOD, ContourCraft or VTO-Dataset garment is used.

## Code

- The trainer is the reference implementation's own (https://github.com/zhojyu/nedo, Apache-2.0, `nedo/train`, released 2026-12-08), run unchanged by `tools/nedo/train_upstream.py`. Before training starts, that script swaps the reference `GarmentDataset` for `tools/nedo/upstream_data.py`, so the reference training data is never read.
- The network architecture is ported in `tools/nedo/network.py` and `src/nedo/Network.cpp`.
- The authors' checkpoints (`2026-12-05.pt`, `2026-12-08.pt`, trained on SMPL bodies, VTO-Dataset motion and HOOD and ContourCraft garments) are not committed, and Lila's weights never started from them or learned from them. They were loaded only for private comparison runs, such as the GPU drape gate.

## Shipped weights

`resources/models/nedo.lilanet` is the reference trainer's 500,000-step checkpoint from `train.yaml` as released (seed 317), trained on the data above only. Run: `X:\LilaData\nedo\runs\up2`, 92 minutes on an RTX 5080. The garments are the Tailor blocks, welded at their zero-length seams into closed meshes, with skinning weights taken from the nearest mannequin point and smoothed over the cloth. The bodies are the mannequin in three sizes, and the motion is CMU and ACCAD clips at 30 Hz with every twentieth clip held out.

The test results and the comparison with the authors' checkpoints are recorded in the stage plan.
