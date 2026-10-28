# Review checklist

The reviewer task uses this file to review every pull request.
The rules come from the Development axioms in `CLAUDE.md`. When in doubt,
the axioms win.

## How to review

1. Read the PR description and the full diff.
2. Read the code around each change, not just the changed lines. Check who
   calls a changed function and from which thread.
3. Go through every section below.
4. Give each finding a severity:
   - **Blocker:** breaks an axiom or will cause a bug. Must be fixed.
   - **Warning:** probably wrong, or risky. Explain why.
   - **Nit:** small style or clarity issue.
5. Leave each finding as an inline comment on the exact line. Say:
   - What's wrong
   - Which axiom or checklist item it breaks
   - How to fix it
6. Leave one summary comment with counts by severity and the decision.

## Decision rules

- **Any Blocker:** add label `needs-changes`. Do not merge. Stop.
- **No Blockers:**
  - If the PR touches hot-path code, add label `needs-perf`.
  - Squash-merge into `main` and delete the branch.
- **Not sure if something is a Blocker:** treat it as a Blocker and explain
  what you're unsure about.
- Never merge a PR that already has the `needs-changes` label or a
  `do-not-merge` label.

## 1. Memory (Blocker)

Flag any of these in code that can run after start-up:
- `new`, `delete`, `malloc`, `calloc`, `realloc`, `free`
- Anything from `std::` (`std::vector`, `std::string`, `std::map`, etc.)
- OS or C runtime calls that allocate behind the scenes, for example
  string-formatting or file APIs that return allocated buffers
- Arrays that grow at runtime instead of using a fixed capacity
- Freeing arena memory piece by piece instead of resetting the arena

Also check:
- New fixed capacities have a clear, reasonable size.
- Any start-up allocation is listed as an allowed exception in `CLAUDE.md`.

## 2. Running out of capacity (Blocker)

Every place that writes into a fixed-size buffer, array or arena must handle
"full":
- No crash, no overflow, no corrupted state.
- The app keeps running and shows what was dropped.
- An edit that doesn't fit is refused whole, not half-applied.

Flag any write that doesn't check whether there's room.

## 3. Hostile input (Blocker)

For every read of data from outside (solution files, projects, XML, fonts,
the index cache, any file on disk):
- Every index, offset and length is bounds checked before use.
- Sizes read from a file are never trusted. Check them against the real
  buffer size.
- Watch for integer overflow when adding or multiplying sizes/offsets.
- Bad input leads to a diagnostic or missing data, never a crash.
- A damaged cache is ignored and rebuilt, not trusted.

## 4. UI thread (Blocker)

Flag any of these if they can run on the UI thread:
- Disk I/O (opening, reading, writing, listing files)
- Parsing, scanning, searching, indexing or building
- Talking to other processes
- Waiting on locks, events, threads or sleeps without a short time limit
- Loops whose cost grows with the size of the solution

Background requests must follow these rules:
- A new request replaces the one in flight. Only the newest result is kept.
- Closing or switching throws away work still running.

## 5. Cost scales with what's visible or changed (Blocker on hot paths, Warning elsewhere)

Flag:
- Loops over all files, all rows or all items in per-frame or per-keystroke
  code
- Drawing rows or text that are off screen
- Redrawing when nothing changed, or a timer that wakes an idle window
- Rescanning or recomputing everything when only a few files changed
- A scan where a precomputed lookup should be used

## 6. Data layout (Warning)

Flag:
- Pointers where a `u32` index would work
- Nested containers instead of flat arrays with first/count ranges
- Copying strings instead of using slices into the owning buffer
- Data shaped for writing convenience instead of how it's read

## 7. Code style (Blocker for the first list, Nit for the second)

Blocker:
- Classes, templates, STL, exceptions (`throw`, `try`, `catch`), RTTI
  (`dynamic_cast`, `typeid`), virtual functions
- Any new third-party library or dependency
- Abstractions. Write the direct code instead. Flag:
  - Wrapper functions or structs that only forward to something else
  - Function-pointer tables or callbacks used to make code "generic"
  - Generic helpers built for cases that don't exist yet
  - Macros that hide logic or control flow

Nit:
- Unclear names or missing comments on tricky code

## 8. Determinism (Blocker)

Flag:
- Threaded code whose result depends on which thread finishes first
- Merging worker results in any order other than a fixed one
- Sorting that isn't stable when scores are equal
- Using hash table iteration order, pointer values or timing in results

## 9. Visual Studio behavior (Warning)

Flag changes to keys, sort order, configuration mapping, MSBuild properties or
editing behavior that differ from Visual Studio, unless the PR description
explains why.

## 10. Unneeded work (Nit)

Flag:
- Cleanup code on exit that the OS would do anyway
- Recomputing something that could be cached

## 11. Tests (Warning)

- New behavior has tests.
- Tests check what the product does, not how the code does it.
- Changes to memory, responsiveness or input handling have tests for those
  too (for example: heap doesn't grow, bad input doesn't crash).
- Bug fixes include a test that would have caught the bug.

## 12. The PR itself (Warning)

- The description says what changed and why.
- It says which axioms the change touches.
- It says whether the code was built and tested. If it says "built" or
  "tests pass" but this is a cloud session that can't build a Windows app,
  flag it.
- The PR does one thing. Flag unrelated changes mixed in.

## Hot-path code

Use the hot-path list in the Project section of `CLAUDE.md`. If that list is
missing, treat these as hot paths: drawing, text rendering, input handling,
search, indexing, and anything that runs per frame or per keystroke.
