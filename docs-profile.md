---
# Read by the doc skill. Paths are relative to this file.
prose:
  - README.md
prose_code:
  - src/*
  - extensions/*
  - python/*
  - ue/*
---

# Lila docs profile

The user docs, their voice and their checks are in the Lila-3D repo (`../Lila-3D/docs-profile.md`). It applies to this README too, and to the text in the source: command and flag help, node descriptions, tooltips and messages.

Option boxes read their choices and per-choice tooltips out of flag and attribute help (`choicesFromDoc`, `choiceDocs` in `src/ops/CommandOptions.cpp`). Describe choices as `name: what it does. other: what it does.` or `With name, ...`, so the tooltips still appear. Tests look some strings up, so search `tests` before rewording a message.
