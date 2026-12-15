"""The Maya Compatibility corpus: open-source Maya tools at pinned commits, kept outside the repo.

maya_corpus.py fetch [--root X:/maya-corpus]   clones each entry of tests/mayacompat/corpus.json at its commit
maya_corpus.py pin                             fills in the commit of entries without one from their default branch
"""

import argparse
import json
import os
import subprocess

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = os.path.join(REPO, "tests", "mayacompat", "corpus.json")
DEFAULT_ROOT = os.environ.get("LILA_MAYA_CORPUS", "X:/maya-corpus")


def load():
    with open(MANIFEST, encoding="utf-8") as f:
        return json.load(f)


def git(*args, cwd=None):
    return subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True).stdout.strip()


def pin(manifest):
    for tool in manifest["tools"]:
        if not tool.get("commit"):
            tool["commit"] = git("ls-remote", tool["url"], "HEAD").split()[0]
    with open(MANIFEST, "w", encoding="utf-8", newline="\n") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")


def fetch(manifest, root):
    for tool in manifest["tools"]:
        path = os.path.join(root, tool["name"])
        if os.path.isdir(os.path.join(path, ".git")) and git("rev-parse", "HEAD", cwd=path) == tool["commit"]:
            continue
        os.makedirs(path, exist_ok=True)
        try:
            git("-c", "core.longpaths=true", "init", "-q", path)
            git("-c", "core.longpaths=true", "fetch", "-q", "--depth", "1", tool["url"], tool["commit"], cwd=path)
            git("-c", "core.longpaths=true", "-c", "core.symlinks=false", "checkout", "-q", "FETCH_HEAD", cwd=path)
            print(f"{tool['name']}: fetched")
        except subprocess.CalledProcessError as error:
            print(f"{tool['name']}: FAILED {error.stderr.strip()[-200:]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["fetch", "pin"])
    parser.add_argument("--root", default=DEFAULT_ROOT)
    args = parser.parse_args()
    manifest = load()
    pin(manifest) if args.action == "pin" else fetch(manifest, args.root)


if __name__ == "__main__":
    main()
