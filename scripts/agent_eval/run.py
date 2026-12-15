"""Runs agent tasks against a fresh, offscreen Lila each and records pass rate, turns, tokens and time.

    python scripts/agent_eval/run.py --lila build-a1/bin/RelWithDebInfo/lila.exe [--runs 3] [--model sonnet] [--only crate,hole]

Each run starts Lila with its own config dir and MCP port, runs any setup, hands the prompt to `claude -p` with only
Lila's MCP tools, then runs the task's check in that Lila and kills it. Rows go to eval/agent/<date>.jsonl; a summary
prints at the end. Compare summaries before and after a change to the MCP tools or the agent guides.
"""

import argparse
import datetime
import json
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from tasks import HARD_TASKS, TASKS  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parents[2]


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Lila:
    def __init__(self, exe):
        self.config = pathlib.Path(tempfile.mkdtemp(prefix="lila-agent-eval-"))
        prefs = self.config / "prefs"
        prefs.mkdir()
        # A clean config: no recent workspace to reopen, and no autosave into anyone's project.
        (prefs / "general.json").write_text(json.dumps({"mcp": {"enabled": True}, "autosave": {"intervalSeconds": 86400}}))
        self.port = free_port()
        self.log = self.config / "mcp-calls.jsonl"
        env = dict(os.environ, LILA_CONFIG_DIR=str(self.config), LILA_MCP_PORT=str(self.port), QT_QPA_PLATFORM="offscreen",
                   LILA_CRASH_NO_UI="1", LILA_MCP_LOG=str(self.log))
        self.proc = subprocess.Popen([str(exe)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        info = self.config / "mcp.json"
        deadline = time.time() + 180
        while time.time() < deadline:
            if info.exists():
                try:
                    data = json.loads(info.read_text())
                    self.url, self.token = data["url"], data["token"]
                    if self.call("execute_python", {"code": "1"}) is not None:
                        return
                except (OSError, ValueError, KeyError):
                    pass
            if self.proc.poll() is not None:
                raise RuntimeError(f"lila exited with {self.proc.returncode} before MCP came up")
            time.sleep(1)
        self.close()
        raise RuntimeError("lila's MCP did not come up in 180 s")

    def call(self, tool, args):
        body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": tool, "arguments": args}}).encode()
        req = urllib.request.Request(self.url, body, {"Content-Type": "application/json", "Authorization": f"Bearer {self.token}"})
        with urllib.request.urlopen(req, timeout=600) as r:
            result = json.loads(r.read())["result"]
        text = "".join(c.get("text", "") for c in result.get("content", []))
        if result.get("isError"):
            raise RuntimeError(text)
        return text

    def python(self, code):
        return self.call("execute_python", {"code": code, "rollback": False})

    def close(self):
        # Only this instance's own process.
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(30)
        shutil.rmtree(self.config, ignore_errors=True)


def run_task(exe, task, model, timeout):
    lila = Lila(exe)
    try:
        if task.get("setup"):
            lila.python(task["setup"])
        mcp = {"mcpServers": {"lila": {"type": "http", "url": lila.url, "headers": {"Authorization": f"Bearer {lila.token}"}}}}
        cfg = lila.config / "agent-mcp.json"
        cfg.write_text(json.dumps(mcp))
        # Nobody answers in an eval, so the prompt says so and lets the agent look things up itself.
        prompt = task["prompt"] + ("\n\nThis run is unattended: nobody can answer questions. If you need reference for something "
                                   "real, look it up yourself and say what you used.")
        cmd = ["claude", "-p", prompt, "--mcp-config", str(cfg), "--strict-mcp-config", "--output-format", "json",
               "--allowedTools", "mcp__lila__*", "WebSearch", "WebFetch", "--model", model]
        start = time.time()
        try:
            out = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", timeout=timeout, cwd=lila.config)
            agent = json.loads(out.stdout) if out.stdout.strip() else {"error": out.stderr[-2000:]}
        except subprocess.TimeoutExpired:
            agent = {"error": f"timed out after {timeout} s"}
        seconds = time.time() - start
        # Lila's own record of the agent's calls; the setup and check calls before and after are left out.
        calls = []
        if lila.log.exists():
            calls = [json.loads(line) for line in lila.log.read_text().splitlines() if line.strip()]
        calls = [c for c in calls if c["time"] >= start * 1000]
        try:
            # The reply goes on after the check's line (scene changes, targets the agent set), so take the JSON line.
            verdict = json.loads(next(line for line in reversed(lila.python(task["check"]).splitlines()) if line.startswith("{")))
        except (RuntimeError, ValueError, StopIteration) as e:
            verdict = {"pass": False, "why": f"check failed: {e}"}
        # Every result is kept, to look at: the scene to open in Lila and a four-view picture of it.
        stem = ROOT / "eval" / "agent" / "scenes" / f"{task['id']}-{model}-{int(time.time())}-{'pass' if verdict.get('pass') else 'fail'}"
        stem.parent.mkdir(parents=True, exist_ok=True)
        saved = None
        try:
            lila.python(f"ops.saveScene({str(stem.with_suffix('.lila').as_posix())!r})\n"
                        f"ops.captureTurntable(path={str(stem.with_suffix('.png').as_posix())!r}, "
                        f"views=['persp', 'front', 'right', 'top'], display='shaded', width=480, height=480)")
            saved = stem.with_suffix(".lila")
        except RuntimeError as e:
            print(f"could not keep the scene: {e}", flush=True)
        usage = agent.get("usage", {})
        return {
            "task": task["id"],
            "model": model,
            "pass": bool(verdict.get("pass")),
            "why": verdict.get("why", ""),
            "turns": agent.get("num_turns"),
            "inputTokens": usage.get("input_tokens", 0) + usage.get("cache_read_input_tokens", 0) + usage.get("cache_creation_input_tokens", 0),
            "outputTokens": usage.get("output_tokens"),
            "cost": agent.get("total_cost_usd"),
            "seconds": round(seconds, 1),
            "toolCalls": len(calls),
            "toolErrors": sum(c["isError"] for c in calls),
            "replyChars": sum(c["replyChars"] for c in calls),
            "images": sum(c["images"] for c in calls),
            "toolMs": round(sum(c["ms"] for c in calls)),
            "byTool": {t: sum(1 for c in calls if c["tool"] == t) for t in sorted({c["tool"] for c in calls})},
            # The agent tools that run as commands inside execute_python.
            "agentCommands": {k: sum(c.get("commands", {}).get(k, 0) for c in calls)
                              for k in ("expect", "checkTargets", "moveToContact", "contactCheck", "findComponents", "imagePlane")
                              if any(k in c.get("commands", {}) for c in calls)},
            "savedScene": str(saved) if saved else None,
            "error": agent.get("error") or (agent.get("result") if agent.get("is_error") else None),
        }
    finally:
        lila.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lila", required=True, help="lila.exe from a pool dir's bin/RelWithDebInfo")
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--model", default="sonnet")
    ap.add_argument("--only", default="", help="comma-separated task ids")
    ap.add_argument("--set", default="all", choices=["easy", "hard", "all"], help="which task list")
    ap.add_argument("--timeout", type=int, default=1200, help="seconds per agent run")
    ap.add_argument("--out", default="")
    a = ap.parse_args()

    exe = pathlib.Path(a.lila).resolve()
    if exe.parents[2].name == "build":
        sys.exit("build/ is Jared's: use a pool dir's lila.exe")
    pool = {"easy": TASKS, "hard": HARD_TASKS, "all": TASKS + HARD_TASKS}[a.set]
    tasks = [t for t in pool if not a.only or t["id"] in a.only.split(",")]
    out = pathlib.Path(a.out or ROOT / "eval" / "agent" / f"{datetime.date.today()}.jsonl")
    out.parent.mkdir(parents=True, exist_ok=True)
    rows = []
    for _ in range(a.runs):
        for t in tasks:
            row = run_task(exe, t, a.model, a.timeout)
            rows.append(row)
            with out.open("a", encoding="utf-8") as f:
                f.write(json.dumps(row) + "\n")
            print(f"{row['task']:8} {'PASS' if row['pass'] else 'FAIL'}  {row['turns']} turns  {row['outputTokens']} out  "
                  f"{row['toolCalls']} calls ({row['toolErrors']} failed, {row['images']} images, {row['replyChars']} reply chars)  "
                  f"{row['seconds']} s  {row['why'][:100]}", flush=True)

    print("\ntask      pass   turns  out tokens  calls  reply chars  seconds")
    for t in tasks:
        r = [x for x in rows if x["task"] == t["id"]]
        mean = lambda k: sum(x[k] or 0 for x in r) / len(r)  # noqa: E731
        print(f"{t['id']:8} {sum(x['pass'] for x in r)}/{len(r)}  {mean('turns'):6.1f}  {mean('outputTokens'):10.0f}  "
              f"{mean('toolCalls'):5.1f}  {mean('replyChars'):11.0f}  {mean('seconds'):7.1f}")
    print(f"rows in {out}")


if __name__ == "__main__":
    main()
