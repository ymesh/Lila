# Lila

Maya-workflow 3D app for game work with a first-class Unreal pipeline. C++20, Qt 6 UI shell, Vulkan, TBB, embedded Python, built-in MCP.

Plan: `C:\Users\Jared\.claude\plans\enumerated-watching-quilt.md` is an index; each stage is its own file in `plans\lila\`. Read only the stage for the work at hand.

## Where things live

- `src/core` platform, prefs, logging. `src/ops` command registry, undo, option boxes (`CommandOptions`). `src/scene` DG: nodes, plugs (`Plug.h`: `AttrDef`, `AttrFlags`), graph, transforms, rig, anim. `src/geo` half-edge mesh and mesh ops. `src/curve` curves and planar/text nodes. `src/gn` geometry nodes. `src/uv`, `src/bake`, `src/tex`, `src/retopo`, `src/sculpt`, `src/deform`, `src/vcolor`, `src/seq`, `src/fbx`, `src/gltf`, `src/maya`, `src/io` file formats and references. `src/render` Vulkan. `src/ui` Qt. `src/mcp` MCP server. `src/link` + `ue/LilaLink` Unreal link.
- Extensions: `extensions/<Name>` (SDK headers only, `sdk/include/lila`). Built-in registrations use the same registries with owner "lila".
- DLLs: LilaFoundation (core, ops), LilaScene (scene and everything non-UI), LilaUI. Exported symbols need `LILA_<LIB>_API`.
- Other `src` modules: `app` hosts (`lila`, `lilabatch`; Windows also `lilacrash`, `lilawer`), `batch` batch jobs, `python` embedded interpreter, `extensions` extension manager, `math`, `rigmath` rig expressions, `retarget` BVH/retargeting, `motion` MotionBricks (ONNX), `groom` hair, `brush`, `clay`, `layout`, `pointcloud`, `tiles` 3D Tiles, `media` audio/video decode, `stream` change stream, `vcs` Git/Perforce, `debug` debug draw; importers `blend`, `collada`, `ifc`.
- Each `src/<area>` is an OBJECT library declared with `lila_module(<name> Foundation|Scene|UI ...)` (`src/CMakeLists.txt`) and linked into one of the three DLLs. Executables and libraries land in `<build>/bin/<config>` (Ninja Multi-Config); extensions build as `<build>/bin/<config>/extensions/<Id>.lilaext/` packages (manifest `extension.json`, library, `resources/`) via `lila_add_extension` (`cmake/LilaExtension.cmake`). Sample extensions (C++ and Python) are in `extensions/examples`.
- Elsewhere: `python/lila` Python API package (+ `python/tests`), `resources/` shipped data (materials, brushes, samples, icons, roadmap), `ue/` Unreal plugins (LilaLink and its Crowd/MeshTerrain/PCG/Settlement add-ons), `vcpkg.json` + `vcpkg-ports/` overlay ports, `cmake/triplets` and `cmake/toolchains`, `third_party/` vendored sources, `tools/` asset-generation tools, `services/telemetry-worker`, `eval/` notes from unattended runs.
- CMake options (root `CMakeLists.txt`, `cmake/LilaBuildSpeed.cmake`, `cmake/LilaPySide.cmake`): `LILA_USD`, `LILA_VOLUMES`, `LILA_BUILD_TESTS`, `LILA_NO_TRACY`, `LILA_PYSIDE`, `LILA_COMPILER_CACHE`, `LILA_PCH`, `LILA_UNITY_BUILD`, `LILA_LLD`.

## Adding a feature (the usual touch points)

- Command: `ops::registerCommand` (`src/ops/Command.h`), usually in a `register*Commands()` next to the feature. Typed flags, long names, a doc string. Undoable via the command's do/undo.
- Node type and attributes: `AttrDef` list with `AttrFlags` (`src/scene/Plug.h`); see `registerPlanar` in `src/curve/PlanarNodes.cpp` for a compact example.
- Option box: `ops::options::setOverride` (labels, ranges, layout, editors) in `src/ops/CommandOptions.*`, fields drawn by `src/ui/FlagFields.cpp`.
- Attribute Editor: plain attributes appear automatically; a custom section is `attributeEditor::addSection(type, title, factory)` (`src/ui/AttributeEditor.h`).
- Action, menu item, hotkey: `actions::add` (`src/ui/Actions.h`). Panels: `panels::add` (`src/ui/Panels.h`).
- Renames: no public name (command, flag, action, panel, node type, attr) is renamed or removed without registering the old name in `resources/aliases.json` (`src/core/Aliases.h`), with the version it changed in. Lessons, recordings, shelves and scripts depend on the old names. Each release commits `registryDump(path="compat/releases/<version>/registry.json")` run in the GUI; ctest `lila_compat_registry` fails a name a release had that is gone without an alias. A change to what a command's call means (a flag's meaning, a default, an enum value) raises `CommandDef::version` with an upgrader, so saved calls in recordings and lessons still run.
- Tests: doctest suites under `tests/` (`lila_tests` plus per-area executables such as `tests/curve`, `tests/docks`); add new files to that folder's CMakeLists.
- Python stubs `python/lila/ops.pyi` regenerate at startup of lila/lilabatch; don't hand-edit.
- Unreal materials (LilaLink, any feature): always ship a material function (`MF_...`) users drop into their own materials, and offer the generated material or instance as a second option built on that function. Never only a provided material; when touching an existing feature that ships only a material (VAT, Masonry, Trim Sheets, imposters), add its function.
- User docs: `X:\Lila-3D\docs` (not this repo). Essentials only for day-one things; document only what the UI doesn't already show. A new page in `_sidebar.md` needs its icon in `docs/theme.css` (the `::before` selector list and an `--icon` line); Lila-3D's pre-commit hook rejects a page without one.

## User requests: work out the need, then design it

A request, from the tracker, Discord or a tester, names a symptom or the way another app does it. Most people can't say what they actually need, so finding that out is part of the job. Never build the request as worded, or copy the screenshot it came with.

- Before proposing or building, work out: who hits this and at what point in their work, on production-size data; what they are trying to get done; what they do before and after it; and what happens when they change their mind.
- Read what Lila already has around it, and how the other apps handle the whole job (not only the one named). Design the integrated workflow: where it lives, its defaults, what it replaces. Prefer extending the existing flow over adding a window or menu item beside it.
- Propose that design to Jared, saying where it departs from the request and why. Build after he agrees.

## Build and test

- Build with `scripts\b.cmd <dir> [config] <target...>` and test with `scripts\t.cmd <dir> [config] -R <area>`: they print only errors, failures and a summary (full logs in `<dir>\last_build.log`, `last_test.log`). Build only the targets you touched, run their tests, then hand back.
- Never finish a task with a full or `-nounity` build: Jared's own `build.bat` and the nightly cover every target. `-full` (every target, or every suite) is only for a release, a merge to main, or when Jared asks. If you changed a struct or class in a header that extensions include, say so at handback, because their DLLs are stale until the next full build.
- One build or test run goes at a time on this machine, across all sessions and worktrees; `b.cmd` and `t.cmd` queue by themselves, targeted ones first. "queued behind ..." is normal: run them in the background and wait, never retry, kill the other run, or call `cmake --build` or `ctest` directly to get around it. `-full` returns the last result if the same source already had a full build in another dir (`-fresh` builds anyway).
- Test only the suites for the area you touched (`t.cmd <dir> <config> -R <area>`). A full ctest run is for the release gate or before pushing a large body of work, never a routine end-of-task step and never from a subagent; it needs `-full`, and suites are cut off at 20 minutes unless you pass another `--timeout`. Never leave a test run going when you report back.
- `build` is Jared's only: no session builds there, runs lila.exe from it or starts test instances out of it, whether or not his Lila is running. Never kill or launch his lila.exe.
- Sessions build in the pool `build-a1` to `build-a6`. Claim one with `mkdir <dir>\.lock` (atomic; if it fails, try the next) and `rmdir` it when done, including on handback. A lock whose dir no running process uses is stale: remove it and claim. `b.cmd` configures a fresh pool dir itself; sccache makes it mostly cache hits. Worktree sessions use their own `build-wt` instead. `build-night` is the nightly's.
- Always pass your pool dir to `b.cmd`/`t.cmd`; with no dir they use `build`.
- Run executables only from the pool dirs or your `build-wt` (new paths trigger firewall prompts). No popups, ever.
- Compiles go through sccache (shared cache in `X:\sccache`) and link with lld-link, so a fresh build dir or worktree is mostly cache hits.
- Test instances: set `LILA_CONFIG_DIR=<scratch dir>` and `LILA_MCP_PORT=<free port>`, drive over MCP, kill only that instance's PID afterwards.
- Known failing: `lila_tailor_tests_nedo_pull` (with our NeDO weights a pulled-out garment settles slightly slower than its limit). A test that has to be parked carries the CTest label `known_failing`, which the release gate and nightly skip (`-LE known_failing`); fix it, drop its label. `lila_material_pack_tests_0..3` and `_smart` are labelled `slow` (about 9 minutes each, run them with `-j`).
- Nightly: scheduled task `LilaNightly` (04:00, `scripts\nightly_task.ps1` registers it) runs `scripts\nightly.py`: full build and tests in build-night, line coverage on Sundays in `build-coverage` (unoptimized RelWithDebInfo, the only other dir that may run executables; OpenCppCoverage in `%LOCALAPPDATA%\OpenCppCoverage`, report in `build-coverage\report`). Results in `build-night\nightly\latest.txt`; a failure there is a regression to chase. It skips if another session is using build-night.
- Unity builds are on (PCH too when the compiler cache is off): use `Q_EMIT`/`Q_SIGNALS`/`Q_SLOTS`; a unity clash means rename the file-local helper or add the source to `cmake/LilaUnitySkip.cmake`.
- Line endings are mixed per file. `sed -i` in git-bash strips CRLF; restore with `sed -i 's/$/\r/'` or edit with the Edit tool.
- Other Claude sessions often work in this repo at the same time. Check `git status` and peer sessions before large moves or renames of shared files.

## Verifying UI work cheaply

- Check state, not pixels, by default: over MCP `execute_python`, read attributes (`ops.getAttr`), widget state (find widgets by class and read text, checked state, enabled, items) and command results. Assert the numbers.
- Take a screenshot (`captureView`, or a widget grab) only where the visual result is the point: viewport drawing, layout, styling, icons. One capture at the end of a check, not one per step. `captureView` draws curves, locators and Soft Nets only with `overlays=True`.

## Token hygiene

- Find symbols with the LSP tool (clangd: workspaceSymbol, goToDefinition, findReferences) before grepping; then Read with offset/limit. Large sources: `src/maya/MayaImport.cpp`, `src/render/Renderer.cpp`, `extensions/OpenUSD/UsdStage.cpp`.
- Never print raw build or test output; use `b.cmd`/`t.cmd`, or grep the log for `error|FAILED|LNK`.
- Commit only when asked: subject line only.

## Linux (branch `ymesh_dev`)

The Windows rules above (`b.cmd`/`t.cmd`, the `build-a*` pool, `X:\` paths, the nightly) don't apply on a Linux host. The Linux port lives on the fork branch `ymesh_dev`, which merges `upstream/main` (merge, don't rebase pushed commits). Setup, distro packages, tested toolchains and troubleshooting: [BUILD.md](BUILD.md).

- Build: `VCPKG_ROOT=<vcpkg clone> ./build.sh [dir] [config]` (defaults `build`, RelWithDebInfo). It fetches Python 3.14 into `.deps` (`scripts/fetch-python.sh`) unless `LILA_PYTHON_DIR` is set, configures once (when `<dir>/build.ninja` is missing) with `-DLILA_USD=ON -DLILA_BUILD_TESTS=OFF`, then builds everything. Qt and all libraries come from vcpkg, never the distro.
- Daily build is Clang: `LILA_PRESET=linux-clang ./build.sh build-clang` (distro Clang 22 with gcc-toolset-15's libstdc++; triplet `x64-linux-clang`, packages in `vcpkg_installed-clang/`). GCC (`linux` preset, gcc-toolset-15 via `cmake/toolchains/linux-gcc.cmake`, `build/`, `vcpkg_installed/`) is rebuilt after upstream merges and before pushing. `LILA_VCPKG_INSTALLED_DIR` gives a container build its own packages.
- Each build has its own build dir and `vcpkg_installed*` dir. Never run two builds at once (they share vcpkg's buildtrees under `VCPKG_ROOT`). After a failed configure, delete the build dir first (it caches NOTFOUND compilers). A port change needs an explicit `cmake -S . -B <dir>` to reconfigure. Long builds and configures: ask first; the user may want to run them in their own console.
- Tests: configure with `-DLILA_BUILD_TESTS=ON`, then `ctest --test-dir <dir> -C RelWithDebInfo -R <area> --output-on-failure` (there is no `t.cmd`); same scope rules as above.
- Headless smoke test: `QT_QPA_PLATFORM=offscreen LILA_CONFIG_DIR=<scratch> <dir>/bin/RelWithDebInfo/lilabatch` (a path argument is a scene, not a script). GUI launches are the user's call.
- Shared libraries may link with undefined symbols, so a missing dependency shows only at load time.
- OS-specific fixes: keep the original Windows code verbatim under `#ifdef _WIN32` / `if(WIN32)` and put the Linux variant in the else branch, with a short comment; compiler-specific ones key on `__clang__` / `CMAKE_CXX_COMPILER_ID`. A real bug Linux merely exposes (UB, dangling temporaries) is fixed for all platforms.
- USD on Linux: never compare a `TfWeakPtr` (e.g. `SdfLayerHandle`) with a `TfRefPtr` directly; under C++20 it recurses forever. Compare `get_pointer()` results.
