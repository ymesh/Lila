"""Drapes Tailor blocks on mannequins of several sizes and writes each with tailorExportSimData, for training.

Run in lilabatch, with a scratch config so a studio's own preferences are untouched:

    set LILA_CONFIG_DIR=<scratch>
    lilabatch -b make_garments.py <out dir> [seed]

Each garment gets a fabric preset and particle distance drawn at random; the trainer samples materials again on
top. The bodies are the ones tools/nedo/body.py rebuilds (same measurements, same shape).
"""

import json
import os
import random
import sys

BODIES = {
    # name: tailorMannequin measurements, cm
    "regular": dict(height=180.0, chest=96.0, waist=82.0, hip=98.0),
    "petite": dict(height=158.0, chest=86.0, waist=70.0, hip=94.0),
    "broad": dict(height=188.0, chest=116.0, waist=104.0, hip=110.0),
}

BLOCKS = [
    "tee", "raglanTee", "shirt", "poetShirt", "tunic", "robe", "dropShoulderTop", "batwingTop", "bellSleeveDress",
    "peasantBlouse", "puffBlouse", "trousers", "skirt", "onesie", "jumpsuit", "coverall", "overalls", "cloak",
    "cape", "poncho", "tabard", "hood", "socks",
]

FABRICS = ["Cotton", "Linen", "Denim", "Canvas", "Wool", "Leather", "Suede", "Silk", "Chiffon", "Rubber", "Burlap",
           "Fleece", "Plush", "Spandex", "Neoprene", "Nylon", "Twill", "Knit", "Felt", "Satin"]


def main(out, seed=1):
    rng = random.Random(seed)
    os.makedirs(out, exist_ok=True)
    index = []
    for body, size in BODIES.items():
        for block in BLOCKS:
            name = f"{block}_{body}"
            path = os.path.join(out, name + ".json")
            if os.path.exists(path):
                index.append(dict(file=name + ".json", block=block, body=body, **size))
                continue
            newScene()
            mannequin = tailorMannequin(name="Body", **size)
            fabric = rng.choice(FABRICS)
            pd = rng.choice([1.5, 2.0, 2.5])
            try:
                mesh, garment = tailorCreateBlock(block=block, collider=mannequin, fabric=fabric, particleDistance=pd,
                                                  simulate=False)
                # The placed panels with their seams still open, for the sewing phase, then the settled drape.
                tailorExportSimData(garment, file=path.replace(".json", "_start.json"), frames=0)
                info = tailorExportSimData(garment, file=path, frames=90)
            except Exception as e:  # a block that fails to build costs one garment, not the run
                print("skip", name, e, flush=True)
                continue
            index.append(dict(file=name + ".json", block=block, body=body, fabric=fabric, particleDistance=pd, **size))
            print(name, fabric, pd, info["vertices"], flush=True)
    with open(os.path.join(out, "index.json"), "w") as f:
        json.dump(index, f, indent=1)


if __name__ == "__main__":
    main(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 1)
