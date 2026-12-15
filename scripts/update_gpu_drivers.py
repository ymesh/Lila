"""Adds new GPU driver releases to Lila's list (gpu-drivers.json, read by src/ui/GpuDriverCheck.cpp) from the vendors.

python scripts\\update_gpu_drivers.py OUT [BASE...]

Starts from the newest of the BASE lists (resources/gpu-drivers.json by default) and writes OUT. Sources: NVIDIA's driver
lookup, Intel's Driver & Support Assistant feed and AMD's release notes. It only adds releases, so a source that fails
leaves its releases as they were, and the exit code is 1. release.ps1 runs it, so every release ships a current list.
"""

import datetime
import html
import io
import json
import os
import re
import sys
import time
import urllib.parse
import urllib.request
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUNDLED = os.path.join(REPO, "resources", "gpu-drivers.json")
HEADERS = {"User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64)", "Accept-Language": "en-US"}

NVIDIA_LOOKUP = ("https://gfwsl.geforce.com/services_toolkit/services/com/nvidia/services/AjaxDriverService.php"
                 "?func=DriverManualLookup&psfid={psfid}&pfid={pfid}&osID=135&languageCode=1033&beta=0&isWHQL=1&dltype=-1"
                 "&dch=1&upCRD=0&qnf=0&sort1=0&numberOfResults=10")
INTEL_FEED = "https://dsadata.intel.com/data/en"
AMD_LIST = ("https://www.amd.com/en/support/downloads/previous-drivers.html/graphics/radeon-rx/radeon-rx-7000-series/"
            "amd-radeon-rx-7900-xtx.html")
AMD_NOTES = "https://www.amd.com/en/resources/support-articles/release-notes/{}.html"

# Line names, with the GPUs each serves. A GPU no line matches is never reported as out of date.
GEFORCE = "NVIDIA GeForce Game Ready"
GEFORCE_LEGACY = "NVIDIA GeForce GTX 700, 900 and 10 Series"
ARC = "Intel Arc Graphics"
INTEL_11 = "Intel 11th-14th Gen Processor Graphics"
INTEL_7 = "Intel 7th-10th Gen Processor Graphics"
RADEON = "AMD Radeon RX 7000 and newer"
RADEON_LEGACY = "AMD Radeon RX 5000 and 6000"
MATCH = {
    GEFORCE: r"GeForce (RTX|GTX 16)",
    GEFORCE_LEGACY: r"GeForce GTX (7[45]\d|9\d\d|10\d\d)|GeForce GT 10[13]0|GeForce MX[123]\d\d|TITAN X",
    RADEON: r"Radeon(\(TM\)|™)? RX [79]\d{3}",
    RADEON_LEGACY: r"Radeon(\(TM\)|™)? RX [56]\d{3}",
}


def fetch(url, tries=3):
    for attempt in range(tries):
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=HEADERS), timeout=60) as reply:
                return reply.read()
        except OSError:
            if attempt + 1 == tries:
                raise
            time.sleep(5 * (attempt + 1))


def key(version):
    return tuple(int(x) for x in version.split("."))


def nvidia_windows(name):
    """621.40 is 32.0.16.2140: the five digits end the Windows version. Drivers before 555 have 31 in front."""
    digits = name.replace(".", "")
    if not re.fullmatch(r"\d{5}", digits):
        raise ValueError(f"unexpected NVIDIA version {name}")
    return f"{32 if int(digits[:3]) >= 555 else 31}.0.1{digits[0]}.{int(digits[1:])}"


def nvidia(known):
    out = {}
    for line, psfid, pfid in ((GEFORCE, 131, 1065), (GEFORCE_LEGACY, 101, 815)):
        data = json.loads(fetch(NVIDIA_LOOKUP.format(psfid=psfid, pfid=pfid)), strict=False)
        out[line] = []
        for item in data.get("IDS", []):
            info = item["downloadInfo"]
            name = urllib.parse.unquote(info["Version"])
            date = datetime.datetime.strptime(urllib.parse.unquote(info["ReleaseDateTime"]), "%a %b %d, %Y").date()
            out[line].append({"windows": nvidia_windows(name), "name": name, "date": date.isoformat()})
        if not out[line]:
            raise ValueError(f"no releases for {line}")
    return out


def intel(known):
    with zipfile.ZipFile(io.BytesIO(fetch(INTEL_FEED))) as feed:
        entries = json.loads(feed.read("software-configurations.json").decode("utf-8-sig"))
    out = {}
    for entry in entries:
        name = re.sub(r"[^\x20-\x7e]+", " ", entry.get("Name", ""))
        version = re.match(r"\d+\.\d+\.\d+\.\d+", entry.get("Version", ""))
        if "Windows" not in name or "Historical" in name or not version:
            continue
        line = (ARC if re.match(r"Intel\s+Arc\s+Graphics", name) else
                INTEL_11 if re.match(r"Intel\s+11th\s+14th Gen Processor Graphics", name) else
                INTEL_7 if re.match(r"Intel\s+7th-10th Gen Processor Graphics", name) else None)
        if line:
            windows = version.group(0)
            out.setdefault(line, []).append({"windows": windows, "name": windows.split(".", 2)[2], "date": entry["DisplayReleaseDate"][:10]})
    missing = {ARC, INTEL_11, INTEL_7} - out.keys()
    if missing:
        raise ValueError("not in Intel's feed: " + ", ".join(sorted(missing)))
    return out


def page_text(page):
    page = re.sub(r"(?s)<(script|style).*?</\1>", " ", page.decode("utf-8", "replace"))
    page = html.unescape(re.sub(r"<[^>]+>", " ", page))
    return re.sub(r"\s+", " ", page.replace("​", ""))


def amd(known):
    page = fetch(AMD_LIST)
    dates = dict(re.findall(r"Adrenalin (\d+\.\d+\.\d+)(?:(?!Adrenalin \d).)*?Release Date (\d{4}-\d\d-\d\d)", page_text(page)))
    notes = {n.upper() for n in re.findall(rb"(?i)rn-rad-win-\d\d-\d+-\d+(?![\w-])", page)}
    if not notes:
        raise ValueError("no release notes on AMD's driver page")
    out = {RADEON: [], RADEON_LEGACY: []}
    for note in sorted(n.decode() for n in notes):
        name = ".".join(note.split("-")[3:6])
        # 23.1 and older came from a page of its own per GPU family.
        if name in known.get(RADEON, set()):
            continue
        text = page_text(fetch(AMD_NOTES.format(note)))
        found = re.findall(r"Edition [\d.]+ Driver Version [\d.]+ for.{0,60}?Store Version (\d+\.\d+\.\d+\.\d+)", text)
        # Releases from 26.5.1 list two drivers: the current cards' and RX 5000/6000's. Earlier ones are one for both.
        for line, windows in ((RADEON, found[:1]), (RADEON_LEGACY, found[-1:])):
            for version in windows:
                release = {"windows": version, "name": name}
                if name in dates:
                    release["date"] = dates[name]
                out[line].append(release)
        time.sleep(1.5)
    return out


def read_json(text):
    try:
        data = json.loads(text)
        return data if isinstance(data.get("vendors"), dict) else None
    except (ValueError, AttributeError):
        return None


def base_list(paths):
    lists = []
    for path in paths:
        if os.path.exists(path):
            with open(path, encoding="utf-8") as f:
                lists.append(read_json(f.read()))
    lists = [data for data in lists if data]
    if not lists:
        sys.exit("no driver list to start from")
    return max(lists, key=lambda data: data.get("updated", ""))


def lines_of(data):
    return {line["name"]: line for vendor in data["vendors"].values() for line in vendor["lines"]}


def merge(line, releases):
    """Adds the releases the line lacks, newest first. Returns the names added."""
    have = {r["windows"] for r in line["releases"]}
    added = []
    for release in releases:
        if release["windows"] not in have:
            have.add(release["windows"])
            line["releases"].append(release)
            added.append(release["name"])
    if added:
        # A release's name orders it: AMD's Windows versions do not rise with each release across its branches.
        line["releases"].sort(key=lambda r: key(r["name"]), reverse=True)
    return added


def update(data):
    """Merges every source into data. Returns (changed, report lines, whether all sources worked)."""
    lines = lines_of(data)
    known = {name: {r["name"] for r in line["releases"]} for name, line in lines.items()}
    report, changed, ok = [], False, True
    for source in (nvidia, intel, amd):
        try:
            for name, releases in source(known).items():
                added = merge(lines[name], releases)
                changed = changed or bool(added)
                if added:
                    report.append(f"{name}: added {', '.join(added)}")
        except Exception as e:  # one vendor's page changing must not stop the others
            ok = False
            report.append(f"{source.__name__} FAILED: {type(e).__name__}: {e}")
    return changed, report, ok


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    data = base_list(sys.argv[2:] or [BUNDLED])
    changed, report, ok = update(data)
    if changed:
        data["updated"] = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    with open(sys.argv[1], "w", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps(data, indent=1) + "\n")
    print("GPU drivers: " + ("; ".join(report) if report else "no new releases"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
