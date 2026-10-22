# Contributor and agent instructions

## Implementation

- Keep the existing C-style C++ design: plain structs and free functions, no
  classes, templates, STL, exceptions or RTTI. Use the existing arenas and handle
  allocation failure.
- Write tests from intended product behavior, not merely current implementation.
- Keep compiler warnings enabled and treated as errors for every target. Fix
  diagnostics rather than disabling warnings or removing `/WX` or `-Werror`.

## Required build verification

Windows/MSVC is the product toolchain. Linux and MinGW checks are supplemental;
neither proves that the Windows application builds with MSVC.

For code, build-system or workflow changes:

1. Build **all targets** with native Windows/MSVC in **Debug and Release**,
   including the GUI, dump tool, core tests and Windows UI tests. Run CTest in
   both configurations. Use a fresh build directory when changing toolchains.
2. On Windows with Visual Studio 2022, run:

   ```powershell
   cmake -S . -B out\build\msvc -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=ON
   cmake --build out\build\msvc --config Debug --parallel
   ctest --test-dir out\build\msvc -C Debug --output-on-failure --no-tests=error
   cmake --build out\build\msvc --config Release --parallel
   ctest --test-dir out\build\msvc -C Release --output-on-failure --no-tests=error
   ```

   With Visual Studio 2026, use `-G "Visual Studio 18 2026"` and a separate build
   directory. Visual Studio's Open Folder configurations use Ninja with MSVC;
   preserve compatibility with those Debug and Release builds as well.
3. If native MSVC is unavailable (for example, a Linux agent), run available
   local checks, push the changes to the PR, and wait for the `CI` workflow's
   Windows/MSVC Debug and Release jobs for **both VS 2022 and VS 2026** on the
   **latest commit**. Inspect failures, fix them and wait again. Do not use the
   agent workflow's success or a Linux/MinGW pass as a substitute. Use
   `gh pr checks <number> --watch` to wait and
   `gh run view <run-id> --log-failed` to investigate.
4. Before declaring the PR ready, verify that `Build verification` passed on the
   latest commit. If CI cannot run or results cannot be retrieved, explicitly
   report Windows/MSVC verification as blocked; do not claim the work is fully
   verified.

The CI workflow runs on PRs, main pushes and merge groups, and can be dispatched
manually. Repository administrators should require `Build verification` in
branch protection/rulesets when the repository plan supports required checks.
