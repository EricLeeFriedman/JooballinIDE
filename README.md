# JooballinIDE

A lightweight IDE for Windows that works like Visual Studio, only faster. It
opens C++ and C# solutions (`.sln`, `.slnx`) or a folder, edits code with
IntelliSense, builds with MSBuild or CMake, runs and debugs the result, and
handles Git and GitHub, with the keys and behavior Visual Studio users
already know.

Speed is the point. An Unreal Engine 5 solution loads in about 210 ms, Find
All References answers in about a millisecond, and the UI never waits on disk,
builds or other processes. Everything on screen is drawn by the IDE's own
Direct3D 11 renderer, font rasterizer and immediate-mode UI, written in
C-style C++ with no third-party libraries.

## Highlights

* **Solutions and projects.** Solution Explorer for `.sln` and `.slnx` with
  filters, solution folders, references and NuGet packages; Open Folder for
  any directory, with CMake targets on the toolbar. Create blank solutions
  and add C++ empty projects, C++ Windows desktop applications (with a
  starter `wWinMain`), C++ static libraries and C# console apps, add
  new items, and add project references (a referenced C++ library is linked
  and its folder added to the include path). Switch a C++ project's linker
  subsystem between Console and Windows from its context menu. Rename files and projects in
  place (F2), and the project, filters and solution files follow.
* **Code editor.** Multiple carets and column selection, auto-indent and
  bracket snapping, syntax highlighting for C/C++, C# and common languages,
  with types, functions and macros colored from the solution's symbol index.
* **IntelliSense.** Completion for C/C++ and C#, including members after
  `.`, `->` and `::`, and C# namespaces, types and members read straight from
  .NET and NuGet assemblies. The Windows SDK and MSVC headers your files
  `#include` (`<Windows.h>`, `<vector>`) are indexed too, as Visual Studio's
  External Dependencies. Parameter info with overloads (Windows API macros
  like `CreateFile` show the `CreateFileW` they stand for), Go To Definition
  (`F12`), Rename across the solution (`Alt+Shift+R`), and Quick Actions and
  Refactorings (`Alt+Enter`).
* **Navigation and search.** Go To Symbol, Open Any File, Toggle
  Header/Source, Find in Files and Find All References, all instant and
  available while the solution is still indexing. The index stays live as you
  type and as files change on disk.
* **Build, run and debug.** Pick configuration, platform and startup project
  on the toolbar, then Build, Rebuild, Clean or Start, mapped to projects the
  way Visual Studio maps them. Output streams into the Output panel and
  diagnostics land in the Error List (`F8` steps through them). `F5` debugs
  under the [RAD Debugger](https://github.com/EpicGamesExt/raddebugger),
  which follows the editor and takes breakpoints with `F9`.
* **Git and GitHub.** Current branch and ahead/behind counts on the status
  bar, Switch Branch, Fetch, Pull, Push and Sync, a Git Changes window to
  stage, undo and commit, Compare with Remote, Clone Repository, and Create
  Git Repository to put the open solution on GitHub.
* **Workspace.** Visual Studio-style docking with floating windows and
  auto-hide, a built-in PowerShell terminal, dark and light themes, per-monitor
  DPI, recent solutions in the taskbar Jump List, and open tabs restored with
  each solution.
* **Updates.** Release builds install per user and update themselves from
  this repository's GitHub releases.

## Running it

```
JooballinIDE.exe [--warp] [solution, folder or file]
```

Open a solution with **File > Open Solution** (`Ctrl+O`), drag one onto the
window, or pass it on the command line. `--warp` uses the Windows software
rasterizer instead of the GPU.

Building and running projects needs Visual Studio 2026 or 2022 (or its Build
Tools) for MSBuild, the .NET SDK for C# projects, and CMake for CMake folders.
Git features need Git for Windows; debugging needs `raddbg` next to the exe or on `PATH`.

## Building

Requires Visual Studio 2026 (the only supported version) with the C++
workload, and CMake 3.16+. The HLSL shaders are compiled with `fxc.exe` from
the Windows SDK, which CMake finds automatically.

```
cmake -S . -B out\build\msvc -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=ON
cmake --build out\build\msvc --config Release --parallel
ctest --test-dir out\build\msvc -C Release --output-on-failure
out\build\msvc\Release\JooballinIDE.exe
```

`Release` is the shipping configuration. Compiler and linker warnings are
errors on every target, and changes must build and pass tests in both Debug
and Release. See [CLAUDE.md](CLAUDE.md) for the full verification commands
and contributor rules.

On Linux, only the platform-independent core, the `jooballin_dump` tool and
the tests build:

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

A build's version comes from `-DJOOBALLIN_VERSION=N` (with
`JOOBALLIN_COMMIT`, `JOOBALLIN_UPDATE_REPOSITORY` and
`JOOBALLIN_GITHUB_CLIENT_ID`), which CI sets for pushes to `main`. Without
them a build is version 0 ("dev") and never updates itself.

Golden images (`tests/golden/*.png`) come from the software reference
renderer. After an intended rendering change, regenerate them with
`JOOBALLIN_UPDATE_GOLDENS=1 ctest --test-dir build -R jooballin_render_tests`
and review the image diff.

## More

* [docs/design.md](docs/design.md): architecture, the module map, and how to
  profile loading, indexing and search with `jooballin_dump`.
* Known limits: MSBuild conditions are not evaluated in the Solution Explorer
  (every item is shown), CMake files are read rather than run, and the symbol
  scanner is lexical (the first `#if` branch only, no macro expansion).

## License

JooballinIDE is source-available under the
[PolyForm Noncommercial License 1.0.0](LICENSE). You may use, change and share
it for any noncommercial purpose. Commercial use needs separate permission from
the copyright holder.

Required Notice: Copyright (c) 2026 Eric Lee Friedman
