"""Static survey of Maya tools: which commands, flags, modes, node types, attributes and API symbols they use.

maya_survey.py [roots...] [--out survey.json] [--top 60]
Without roots it surveys every tool of the corpus (scripts/maya_corpus.py), ranking by tools using a thing, then by calls.
"""

import argparse
import ast
import collections
import json
import os
import re
import sys
import warnings

warnings.simplefilter("ignore", SyntaxWarning)

PACKAGES = ("maya", "pymel", "PySide2", "PySide6", "Qt", "shiboken2", "shiboken6")
MAYA_MODULES = {"maya.cmds", "maya.mel", "maya.utils", "pymel.core", "pymel.core.general", "maya.OpenMaya", "maya.api.OpenMaya",
                "maya.OpenMayaUI", "maya.api.OpenMayaUI", "maya.OpenMayaAnim", "maya.api.OpenMayaAnim"}
MEL_KEYWORDS = set("if else for while do switch case default break continue return global proc int float string vector matrix "
                   "in true false yes no on off catch catchQuiet".split())
SKIP_DIRS = {".git", "__pycache__", "node_modules", "docs"}


class Survey:
    def __init__(self):
        self.counts = collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
        self.unreadable = []

    def add(self, tool, kind, key):
        self.counts[kind][key][tool] += 1

    def ranked(self, kind):
        rows = [(len(tools), sum(tools.values()), key) for key, tools in self.counts[kind].items()]
        return sorted(rows, key=lambda r: (-r[0], -r[1], r[2]))

    def as_json(self):
        out = {kind: [{"key": k, "tools": t, "calls": c} for t, c, k in self.ranked(kind)] for kind in sorted(self.counts)}
        out["unreadable"] = self.unreadable
        return out


class PythonPass(ast.NodeVisitor):
    def __init__(self, survey, tool):
        self.survey, self.tool = survey, tool
        self.modules = {}
        self.names = {}

    def visit_Import(self, node):
        for a in node.names:
            if a.name.split(".")[0] in PACKAGES:
                self.survey.add(self.tool, "import", a.name)
            if a.name in MAYA_MODULES:
                self.modules[a.asname or a.name] = a.name

    def visit_ImportFrom(self, node):
        base = node.module or ""
        if node.level:
            return
        for a in node.names:
            full = f"{base}.{a.name}"
            if base.split(".")[0] in PACKAGES:
                self.survey.add(self.tool, "import", full)
            if full in MAYA_MODULES:
                self.modules[a.asname or a.name] = full
            elif base in MAYA_MODULES:
                self.names[a.asname or a.name] = (base, a.name)

    def resolve(self, node):
        """(module, member path) of a dotted expression rooted at an imported Maya module, or None."""
        parts = []
        while isinstance(node, ast.Attribute):
            parts.append(node.attr)
            node = node.value
        if not isinstance(node, ast.Name):
            return None
        parts = [node.id, *reversed(parts)]
        for n in range(len(parts) - 1, 0, -1):
            module = self.modules.get(".".join(parts[:n]))
            if module:
                return module, parts[n:]
        if parts[0] in self.names:
            module, name = self.names[parts[0]]
            return module, [name, *parts[1:]]
        return None

    def visit_Attribute(self, node):
        hit = self.resolve(node)
        if hit and "OpenMaya" in hit[0]:
            self.survey.add(self.tool, "api", f"{hit[0]}.{'.'.join(hit[1][:2])}")
            return
        self.generic_visit(node)

    def visit_Call(self, node):
        hit = self.resolve(node.func)
        if hit:
            module, path = hit
            if len(path) == 1 and (module == "maya.cmds" or module.startswith("pymel")):
                self.command("cmds" if module == "maya.cmds" else "pymel", path[0], node)
            elif module == "maya.mel" and path == ["eval"]:
                text = literal_text(node.args[0]) if node.args else None
                if text is None:
                    self.survey.add(self.tool, "dynamic", "mel.eval")
                else:
                    mel_pass(self.survey, self.tool, text)
        elif isinstance(node.func, ast.Call) and getattr(node.func.func, "id", "") == "getattr" and node.func.args:
            base = node.func.args[0]
            if isinstance(base, ast.Name) and self.modules.get(base.id) == "maya.cmds":
                self.survey.add(self.tool, "dynamic", "getattr(cmds)")
        self.generic_visit(node)

    def command(self, api, name, node):
        self.survey.add(self.tool, api, name)
        mode = "create"
        for k in node.keywords:
            if k.arg in ("q", "query"):
                mode = "query"
            elif k.arg in ("e", "edit"):
                mode = "edit"
            elif k.arg is None:
                self.survey.add(self.tool, "dynamic", f"{name}(**)")
        for k in node.keywords:
            if k.arg and k.arg not in ("q", "query", "e", "edit"):
                self.survey.add(self.tool, f"{api}.flags", f"{name}.{k.arg} [{mode}]")
        if name in ("createNode", "shadingNode") and node.args:
            self.node_type(literal_text(node.args[0]))
        if name in ("ls", "listRelatives", "listConnections", "nodeType", "objectType"):
            for k in node.keywords:
                if k.arg in ("type", "typ", "exactType"):
                    self.node_type(literal_text(k.value))
        if name in ("getAttr", "setAttr") and node.args:
            m = re.search(r"\.([A-Za-z_]\w*)", literal_text(node.args[0], partial=True) or "")
            if m:
                self.survey.add(self.tool, "attr", m.group(1))

    def node_type(self, text):
        if text:
            self.survey.add(self.tool, "nodeType", text)


def literal_text(node, partial=False):
    """The string a node spells; with partial, X stands for the parts only known at runtime."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    if not partial:
        return None
    if isinstance(node, ast.BinOp):
        return (literal_text(node.left, True) or "X") + (literal_text(node.right, True) or "")
    if isinstance(node, ast.JoinedStr):
        return "".join(v.value if isinstance(v, ast.Constant) else "X" for v in node.values)
    if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute):
        return literal_text(node.func.value, True)
    return None


MEL_TOKEN = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\$\w+|-?[A-Za-z_]\w*|\d[\w.]*|[^\sA-Za-z_]', re.S)


def mel_pass(survey, tool, text):
    """Commands at statement or expression start, with the flags that follow them up to the statement's end."""
    tokens = [t for t in MEL_TOKEN.findall(text) if not t.startswith(("//", "/*"))]
    procs = set()
    for i, t in enumerate(tokens):
        if t == "proc":
            for j in range(i + 1, min(i + 5, len(tokens) - 1)):
                if tokens[j + 1] == "(":
                    procs.add(tokens[j])
                    break
    start, stack, current = True, [], None
    for i, t in enumerate(tokens):
        if t in (";", "{", "}", "`", "="):
            start, current = True, None
        elif t == "(":
            stack.append(current)
            start = True
        elif t == ")":
            current = stack.pop() if stack else None
            start = False
        elif re.fullmatch(r"[A-Za-z_]\w*", t):
            if t in MEL_KEYWORDS:
                start = t in ("else", "do", "return", "in", "case")
                continue
            called = i + 1 < len(tokens) and tokens[i + 1] == "("
            if (start or called) and t not in procs:
                survey.add(tool, "mel", t)
                current = t
            start = False
        else:
            if current and re.fullmatch(r"-[A-Za-z_]\w*", t):
                survey.add(tool, "mel.flags", f"{current}.{t[1:]}")
            start = False


def survey_tool(survey, tool, root):
    for folder, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        for name in files:
            if not name.endswith((".py", ".mel")):
                continue
            path = os.path.join(folder, name)
            with open(path, encoding="utf-8", errors="replace") as f:
                text = f.read().lstrip("\ufeff")
            if name.endswith(".mel"):
                mel_pass(survey, tool, text)
                continue
            try:
                PythonPass(survey, tool).visit(ast.parse(text))
            except (SyntaxError, ValueError, RecursionError):
                survey.unreadable.append(os.path.relpath(path, os.path.dirname(root)).replace("\\", "/"))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("roots", nargs="*")
    parser.add_argument("--out")
    parser.add_argument("--top", type=int, default=60)
    args = parser.parse_args(argv)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import maya_corpus

    tools = [(os.path.basename(r.rstrip("/\\")), r) for r in args.roots]
    if not tools:
        tools = [(t["name"], os.path.join(maya_corpus.DEFAULT_ROOT, t["name"])) for t in maya_corpus.load()["tools"]]
    survey = Survey()
    for name, root in tools:
        survey_tool(survey, name, root)
    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8") as f:
            json.dump(survey.as_json(), f, indent=1)
    for kind in sorted(survey.counts):
        print(f"\n== {kind} ({len(survey.counts[kind])})")
        print("  ".join(f"{k}:{t}/{c}" for t, c, k in survey.ranked(kind)[: args.top]))
    print(f"\n{len(survey.unreadable)} files not parseable as Python 3")


if __name__ == "__main__":
    main()
