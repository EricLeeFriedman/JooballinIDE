# CLAUDE.md

This file is read by every Claude Code session working in this repo.
Follow it for every task.

## Project
- A Windows IDE for C/C++ solutions that behaves like Visual Studio, but faster.
- Written in C-style C++. No third-party libraries.
- Build: [TODO: build command]
- Tests: [TODO: test command]
- Profiling: `jooballin_dump --profile/--repeat/--reindex`
- Code layout: [TODO: one line per main folder, e.g. `src/ui/` - UI and input]
- Hot-path code: [TODO: list the folders/files where speed matters most]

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
   - Any wait on the UI thread must be under [TODO: X] ms.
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
   - Allowed exceptions: [TODO: list any start-up allocations or OS calls that
     are OK, or write "none"]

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

### Cloud sessions can't build this app
- This is a Windows app. Cloud sessions usually run on Linux and can't build or
  run it.
- If you can't build or run tests, say so plainly in your final message and in
  the PR description. Never claim code compiles or tests pass unless you
  actually ran them.
- Still write and update tests for your change.

### Performance
- If your change touches hot-path code (see Project above), say so in the PR
  description and explain why it won't slow anything down.
- Add the label `needs-perf` to the PR so it gets profiled locally.

### Finishing work
- When a task is done: commit, push your branch, and open a pull request into
  `main`.
- Never finish a task without an open PR.
- Never push directly to `main`.
- PR description must include:
  - What changed and why
  - Which axioms the change touches, if any
  - Whether you built and tested it, or couldn't

### Review comments
- When a PR gets review comments, fix them on the same branch and push.
- If you disagree with a comment, reply explaining why instead of ignoring it.
