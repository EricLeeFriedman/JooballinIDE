# CLAUDE.md

This file is read by every Claude Code session working in this repo.
Follow it for every task.

## Project
- A Windows IDE for C/C++ solutions that behaves like Visual Studio, but faster.
- Written in C-style C++. No third-party libraries.
- Build (Windows, Visual Studio 2026, the only supported version; Visual
  Studio's Open Folder configurations use Ninja with MSVC, so keep those
  Debug and Release builds working too):
  ```powershell
  cmake -S . -B out\build\msvc -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=ON
  cmake --build out\build\msvc --config Debug --parallel
  cmake --build out\build\msvc --config Release --parallel
  ```
- Tests: run in both configurations.
  ```powershell
  ctest --test-dir out\build\msvc -C Debug --output-on-failure --no-tests=error
  ctest --test-dir out\build\msvc -C Release --output-on-failure --no-tests=error
  ```
- Profiling: `jooballin_dump --profile/--repeat/--reindex`
- Code layout:
  - `src/` - every module, in one flat folder. Each header opens with a
    comment that states its contract. `win32_*.cpp`, `platform_win32.cpp` and
    `render_d3d11.cpp` are Windows only; the rest is the platform independent
    core (`platform_posix.cpp` exists only so the core builds and tests on
    Linux).
  - `src/shaders/` - the HLSL shaders, compiled at build time. Keep them in
    sync with `src/render_cpu.cpp`.
  - `tests/` - the test programs; `tests/data/Sample` is the sample solution
    and `tests/golden` holds the reference images.
  - `tools/` - `jooballin_dump`, the command-line loader, indexer and
    benchmark.
- Hot-path code:
  - Solution loading: `solution*.cpp`, `project.cpp`, `xml.cpp`, `tree.cpp`,
    `jobs.cpp`, `platform_win32.cpp`.
  - Indexing and search: `search.cpp`, `symbols.cpp`, `symbol_colors.cpp`,
    `finder.cpp`.
  - Editing: `editor.cpp`, `ui_editor.cpp`, `syntax.cpp`.
  - Every frame: `ui*.cpp`, `dock.cpp`, `explorer.cpp`, `draw.cpp`,
    `font.cpp`, `glyph_atlas.cpp`, `render_d3d11.cpp`, and the frame code in
    `win32_main_*.cpp` (mostly `_frame`, `_views` and `_windows`) and
    `win32_window.cpp`. A release build builds a frame in under 2 ms
    (`tests/app_tests.cpp`).

## Where things live

Read this before searching; it answers most "where is X" questions.

- **Parts.** `win32_main.cpp` and `completion.cpp` `#include` their
  `win32_main_<part>.cpp` and `completion_<part>.cpp` files in order. Each is
  one translation unit: a part sees everything defined before it. Never add a
  part to CMake as a compiled source; it is listed under
  `JOOBALLIN_APP_PARTS` or `JOOBALLIN_CORE_PARTS`. Put new code in its
  feature's part, and forward-declare anything it needs from a later part.
- **The Windows app** (`src/win32_main*.cpp`). `win32_main.cpp` has the
  constants, `enum GpuMessage` (window messages), `enum GpuCommand` (every
  command), the `g_gpu` state, then the parts:
  - `_layout`: fonts, recent solutions, the saved docking layout.
  - `_documents`: opening, activating and closing tabs; the unsaved-changes
    question (`gpu_request_close_panel`).
  - `_explorer`: Solution Explorer views; open, load, reload and watch the
    solution (`gpu_workspace_loaded` runs when a load finishes).
  - `_finder`: Open Any File, Go To Symbol, Find in Files; Find Results.
  - `_defender`, `_build` (toolbar choices, MSBuild, Output), `_terminal`.
  - `_commands`: editing and navigation helpers (`gpu_edit` runs Edit menu
    commands on the active editor).
  - `_dialogs`: New Solution/Project/Item, Add and Remove Reference.
  - `_execute`: `gpu_execute`, the switch that runs every `GpuCommand`.
  - `_views`: drawing each panel; the document and Solution Explorer context
    menus (`g_document_context`, `g_explorer_context`).
  - `_windows`: floating windows; the tab right-click menu (`gpu_dock_area`,
    the clicked panel is `g_gpu.context_panel`).
  - `_frame`: toolbar, status bar, the main menus (`gpu_build_ui`),
    shortcuts (`gpu_shortcuts`), the window message switch (`gpu_hook`).
  - `_lifetime`: start-up (`gpu_init`) and `WinMain`.
- **Editor.** Model: `editor.cpp` (gap buffer, carets, undo; edits made by
  one command undo as one group). Keys and mouse: `ued_key` in
  `ui_editor.cpp`.
- **Completion.** Contract in `completion.h`. `completion.cpp` (lexer,
  keywords, matching), then `_analysis` (`completion_analyze`), `_index`
  (types and members through the symbol index), `_items` (ranking; C#
  `using` namespaces), `_dotnet` (assembly types and members), `_signatures`
  (parameter info) and `_worker` (the background thread). Popups:
  `ui_completion.cpp`.
- **Data flows.**
  - Load: `workspace_open` or `workspace_reload` (`workspace.cpp`, loader
    thread) parses (`solution*.cpp`, `project.cpp`), builds the tree and
    starts the index (`search.cpp`), then posts `GPU_WM_WORKSPACE`.
  - C# references: `project.cpp` reads them, the loader writes
    `dotnet_solution_spec`, `gpu_post_references` hands it to
    `completion_worker_references`, and the worker resolves and reads the
    assemblies (`dotnet_resolve`, `dotnet_read_assembly`).

### Recipe: add a command
1. Add `GPU_CMD_<NAME>` to `enum GpuCommand` and handle it in `gpu_execute`.
   Commands picked while a frame is built are posted and run from the message
   loop, so they may open dialogs.
2. Add menu items: the main menus in `gpu_build_ui` (disable with a flag like
   `unless_tab`), `g_document_context`, `g_explorer_context`, or the tab menu
   in `gpu_dock_area`. Add the key to `gpu_shortcuts`.
3. Put the logic in a platform independent function in a core module, and
   test it in `tests/tests_<area>.cpp`. Keep the Windows glue thin.
4. `tests/app_tests.cpp` clicks some menu items by position (the tab menu)
   and counts the main menus (5). Add items at the end of a menu, or update
   those tests.

### Recipe: work off the UI thread
- Copy `src/reveal.cpp`, the smallest example. It has a thread, a spin lock
  (`atomic_cas_u32` and `cpu_relax`), a request slot where a new request
  replaces the pending one, and a semaphore that wakes the thread. When the
  thread finishes it calls a notify callback.
- The app's callback posts a message. Add it to `enum GpuMessage` (never
  number one by hand). Handle it in `gpu_hook`: take the result and call
  `gpu_dirty()`.
- Start processes with `platform_process_start` (`platform.h`). Pass
  `PLATFORM_PROCESS_GUI` for GUI programs so no console window flashes.

### Tests
- Core tests run on every platform. They live in `tests/tests_<area>.cpp`.
  Write a `static` test function and call it from that file's
  `run_<area>_tests()` at the bottom.
- `tests/tests.h` declares the helpers several areas share:
  - `test_budget` and `test_capacity`, and the `Fixture`, `SearchFixture`
    and `SearchSession` fixtures.
  - `test_put_file`, `test_make_directory` and `test_remove_tree`.
  - The fake .NET assembly writers, `test_assembly` and `test_library`.
  - `g_self`: tests that start processes run this executable as a fake
    MSBuild, raddbg or shell (`--fake-*` in `main`).
- Other test programs:
  - `tests/ui_tests.cpp`: the UI core.
  - `tests/render_tests.cpp`: fonts, draw lists and the reference renderer.
  - `tests/app_tests.cpp`: the Windows app. It includes `win32_main.cpp` and
    runs on Windows only.
- Known traps:
  - `test_budget()` has only 1 MB of permanent memory. Raise it in your test
    when that test needs more.
  - `tests/ui_tests.cpp` checks that `completion_worker_memory_required()`
    stays under a limit. Growing the worker means raising that check.

## Development axioms

The app is designed around these rules. When they conflict, the one higher on
the list wins. A change that breaks one is wrong, even if it works.

**Exception:** "Every input is hostile" and "Full is not fatal" are never traded
away for speed. Never crash, never read out of bounds, never corrupt state.

1. **Speed is the product.**
   - Every feature has to feel instant on the largest real solutions.
   - Unreal Engine is the benchmark, not a sample project.
   - "Instant" is a requirement you measure, not a goal you hope for.
   - Current numbers: UE5.slnx loads in about 210 ms. Find All References
     answers in about 1 ms. Expand All is instant at any size. The find box
     opens before indexing finishes.
   - Profile with `jooballin_dump --profile/--repeat/--reindex` before and after
     any change on a hot path.

2. **The UI thread never waits.**
   - Disk I/O, parsing, scanning, searching, building and talking to other
     processes all run on background threads.
   - The UI posts a request and polls for the result.
   - No waits on the UI thread, of any length: no disk, no process, no GPU, no
     modal dialog. The only place it may block is the message loop waiting
     for input or an event when there is nothing to do.
   - Existing waits are tracked in issue #35. Don't add new ones; when you
     touch code with one, move it off the UI thread.
   - Users never see a spinner that blocks input.
   - Requests work like this:
     - Results stream in and improve while the user keeps typing.
     - A new request replaces the one in flight. Only the newest result is kept.
     - Closing or switching throws away work that is still running.

3. **Data-oriented design.** Shape the data around how it's read.
   - Use flat arrays, structure-of-arrays, u32 indices instead of pointers, and
     first/count ranges instead of nested containers.
   - Strings are zero-copy slices into the buffer that owns them.
   - Precompute whatever the hot path needs so it becomes a lookup, not a scan.
     Examples: the reference index, the visible-row array, the declared-names
     table, and draw lists batched by clip rectangle.

4. **All memory is reserved once at start-up.**
   - After start-up: no malloc, no new, no heap use, including from OS APIs.
   - Bypass any wrapper that allocates. Windows file I/O goes through ntdll for
     this reason.
   - Each lifetime gets its own arena. Arenas are reset, never freed piece by
     piece.
   - Capacities are fixed and chosen up front.
   - Tests check that the process heap doesn't grow while frames are built.
   - Allowed exceptions: heap use inside OS components the app cannot do
     without, and never in the app's own code. There is no supported way to
     make Direct3D or Windows allocate from our memory, so instead these must
     happen at start-up wherever possible and never on the per-frame path:
     - Direct3D, DXGI and DWM, including their own threads.
     - Window creation and the native Open dialogs.
     - Shell file icons (`SHGetImageList`, `SHGetFileInfoW`).
     - Starting processes (MSBuild, the program, raddbg, the Defender
       exclusion prompt) and Winsock sockets for raddbg.
   - Shrinking this list is tracked in issue #36. Don't add to it; prefer
     replacing an OS component with our own code (as the renderer, fonts and
     UI already do).

5. **Full is not fatal.**
   - When a fixed capacity runs out, the app degrades visibly and keeps running.
   - Show what fit and say what was dropped ("N files have no references
     indexed").
   - An edit that doesn't fit is refused whole.
   - A full draw list drops quads.
   - Running out of capacity never crashes the app, corrupts state, or makes it
     grow without bound.

6. **Cost scales with what's on screen or what changed, not with data size.**
   - Lists, trees and the editor draw only their visible rows.
   - Off-screen text is culled before it reaches the glyph cache.
   - A frame is drawn only when something changed. An idle window uses no CPU
     or GPU.
   - Reloading rescans only files whose size or modification time changed.

7. **Every input is hostile.**
   - Solutions, projects, XML, fonts, the index cache and files on disk may all
     be damaged or malicious.
   - Every read is bounds checked.
   - Bad input produces a diagnostic or missing data, never a crash or an
     out-of-bounds read.
   - A damaged cache is ignored and rebuilt.

8. **Own the stack and keep it simple.**
   - No third-party libraries. The app has its own renderer, rasterizer, glyph
     atlas, UI, XML parser and hash table, and uses only the OS beneath them.
   - Code is C-style C++: plain structs and free functions.
   - No classes, templates, STL, exceptions or RTTI.
   - Prefer the obvious loop over the clever abstraction.

9. **Results are deterministic.**
   - A threaded run produces exactly the same result as a single-threaded one.
     Workers stage their results and merging happens in order.
   - Results with equal scores appear in a stable solution order.
   - The software reference renderer defines what every pixel must be. GPU
     output has to match it.

10. **Behave like Visual Studio.**
    - Users bring Visual Studio muscle memory.
    - Match its keys, sort order, configuration mapping, MSBuild properties and
      editing behavior unless there's a deliberate reason not to.
    - Where this IDE differs, it's because it's faster.

11. **Don't do work nobody needs.**
    - On exit, don't tear down what the OS reclaims.
    - Don't recompute what can be cached.
    - Don't draw what hasn't changed.

12. **Tests describe the product, not the implementation.**
    - Write tests from intended behavior.
    - Responsiveness, steady memory and robustness against bad input are
      product behavior and get tests like any feature.

## How to work in this repo

### Build rules
- Windows/MSVC is the product and the only supported Windows toolchain. Linux
  checks are supplemental; they don't prove the Windows app builds.
- For code, build-system or workflow changes, build all targets (GUI, dump
  tool, core tests, Windows application tests) with MSVC in Debug and Release
  and run CTest in both. Use a fresh build directory when changing toolchains.
- Keep compiler warnings enabled and treated as errors on every target (MSVC
  linker warnings too). Fix diagnostics; never disable warnings or remove
  `/WX` or `-Werror`.
- Zero-initialize any local that is written only through a pointer or
  out-parameter, or only on some branches, before it is read:
  `T x; memset(&x, 0, sizeof(x));` or `T x = {};`. MSVC reports these as
  C4701/C4703 (errors under `/WX`) even when every path that reads them wrote
  them first, and GCC and Clang don't warn, so a Linux build can't catch them.
  Example: `CompletionDecl d;` filled by `ok = k > seg && parse(..., &d)`.
- Use the existing arenas and handle allocation failure.
- `src/render_cpu.*` defines the draw list rules; keep it and
  `src/shaders/ui.hlsl` in sync. Regenerate golden images only for intended
  rendering changes (see README) and review the diff.
- CI (`.github/workflows/ci.yml`) runs on PRs, main pushes and merge groups,
  and can be dispatched manually. Its `Build verification` check passes only
  after all platform jobs succeed. Make it a required status check in branch
  protection where the plan allows.

### Cloud sessions can't build this app
- This is a Windows app. Cloud sessions usually run on Linux and can't build or
  run it.
- If you can't build or run tests, say so plainly in your final message and in
  the PR description. Never claim code compiles or tests pass unless you
  actually ran them.
- Still write and update tests for your change.
- `tools/check.sh` builds everything that builds off Windows and runs CTest
  (`--release`, `--all`); it takes about 10 seconds. It can't compile
  `win32_*.cpp`, `platform_win32.cpp` or `render_d3d11.cpp`, so re-read your
  changes there for MSVC-only errors (C4701, duplicate `case` values).

### Performance
- If your change touches hot-path code (see Project above), say so in the PR
  description and explain why it won't slow anything down.
- Add the label `needs-perf` to the PR so it gets profiled locally.

### Branch names
- Every branch starts with `claude/`, followed by a type and a short summary
  of what the change does: `claude/<type>-<short-kebab-summary>`.
  - Types: `feat`, `fix`, `perf`, `refactor`, `test`, `docs`, `build`, `ci`.
  - Examples: `claude/perf-solution-load-arena-reuse`,
    `claude/fix-editor-undo-crash`, `claude/test-frame-heap-growth`.
  - Under 60 characters including the prefix. Describe the change, not the
    files. No random suffix.
- If the task names a branch, use exactly that name.
- Cloud sessions are assigned a branch like `claude/<adjective>-<name>-<id>`.
  That suffix is a placeholder, not a description. Unless the task names a
  branch, rename it to the format above before the first push:
  `git branch -m <new-name>`, then `git push -u origin <new-name>`. This is
  explicit permission to push to the renamed branch instead of the assigned
  one.
- Pick the name once you know what the change is, and rename before the first
  push. Never rename after a push or after a PR is open: that orphans the PR.
  If the scope changes after the first push, keep the name and say so in the
  PR description.
- Never push to `main`.

### Finishing work
- When a task is done: commit, push your branch (named per "Branch names"),
  and open a pull request into `main`.
- Never finish a task without an open PR.
- Never push directly to `main`.
- PR description must include:
  - What changed and why
  - Which axioms the change touches, if any
  - Whether you built and tested it, or couldn't
- Right after opening the PR, call `subscribe_pr_activity` on it. Do this
  without asking.
- You own the PR until it merges or closes. Don't end the session before then,
  unless you are blocked on something you can't fix. If blocked, say exactly
  what.
- On every CI failure or review comment: fix it on the same branch and push.
  Don't ask first.
- The reviewer routine does the merging. Never merge your own PR.
- CI is the only proof that Windows code builds, so:
  - `Build verification` (Windows Debug and Release) must pass on the latest
    commit before the PR counts as ready.
  - `gh` is not available in cloud sessions. Use the PR activity events to
    learn CI results.
  - If CI can't run or its results can't be read, say so. Never claim the PR
    is verified.

### Review comments
- The reviewer routine re-checks the PR each time you push. Expect it to look
  at the newest commit.
- Fix every Blocker and Warning on the same branch and push. Nits are optional.
- If you disagree with a comment, reply explaining why instead of ignoring it.
- Reply on a thread only when you have something to say. Don't narrate fixes.
