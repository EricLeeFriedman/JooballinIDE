# JooballinIDE
Vibe Coded Fast Open of a Sln File

JooballinIDE is the shell of a Visual Studio–like IDE for Windows. It opens a
`.sln` or `.slnx` file and shows everything in it in a Solution Explorer–style
tree: solution folders, solution items, projects, the files of each project
(using `.vcxproj.filters` filters, `Link` metadata and SDK-style implicit
globbing), references, package references, configurations, key project
properties, MSBuild targets and load warnings. It does not edit anything.

## Using it

* **File > Open Solution...** (`Ctrl+O`), drag and drop a solution on the
  window, or pass the path on the command line: `JooballinIDE.exe path\to\My.sln`.
* **File > Reload Solution** (`F5` / `Ctrl+R`) re-reads everything from disk.
* **View > Expand All / Collapse All**.
* Selecting a node shows its details (full path, item type, project
  properties, ...) in the pane on the right; the status bar shows counts,
  load/tree timings and memory use.

`jooballin_dump [--kinds] [--quiet] file.sln` prints the same tree to the
console (Windows and Linux); it is used for testing and benchmarking.

## Design

The code is C++ written in C style: plain structs and free functions, no
classes, templates, STL, exceptions or RTTI (a few operator overloads such as
`String == String` are used). It is data oriented:

* **One allocation.** `memory_init` reserves and commits a single block at
  start-up and splits it into arenas, one per aspect of the program
  (`src/memory.h`): `permanent`, `files` (raw file contents), `strings`
  (constructed strings), `model` (the parsed solution), `tree` (the explorer
  tree), `scratch` (temporaries) and `ui`. Nothing is freed individually;
  opening another solution simply resets the solution arenas.
* **Fixed capacities, graceful degradation.** Arena pushes never crash when
  full; they return null and the loaders record a "truncated" diagnostic and
  show what fit.
* **Flat data.** The solution model (`src/solution.h`) is a set of flat arrays
  (projects, items, references, targets, ...) with index ranges per project.
  Strings are zero-copy slices into the loaded file buffers wherever possible.
  The explorer tree (`src/tree.h`) is one array of nodes linked by indices.
* **Fast UI.** The Win32 tree view stores only node indices; labels and icons
  are produced on demand and children are inserted lazily on first expansion,
  so very large solutions open instantly.

| Path | Purpose |
| --- | --- |
| `src/base.*`, `src/arena.*`, `src/hash.*`, `src/memory.*` | types, strings, arenas, hash map, memory layout |
| `src/text.*` | BOM / UTF-16 detection and conversion to UTF-8 |
| `src/xml.*` | small non-allocating XML pull parser |
| `src/solution*.cpp` | `.sln` and `.slnx` parsers, solution loading |
| `src/project.cpp` | MSBuild project reader (items, globs, filters, references, targets, ...) |
| `src/tree.*` | builds and sorts the Solution Explorer tree |
| `src/platform_win32.cpp`, `src/platform_posix.cpp` | thin OS layer (POSIX is only for CI/tests) |
| `src/win32_main.cpp` | the Windows application |
| `tools/sln_dump.cpp` | console tree dumper |
| `tests/` | unit and integration tests with a sample solution |

## Building

Requires CMake 3.16+.

`Release` is the shipping configuration. It uses the toolchain's optimized
release flags and enables interprocedural optimization (LTO) when supported.
For Visual Studio, build with `--config Release`; for single-configuration
generators, configure with `-DCMAKE_BUILD_TYPE=Release`.

Windows (Visual Studio 2022):

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
build\Release\JooballinIDE.exe
```

Linux (core library, dump tool and tests only):

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Cross-compiling the Windows app with MinGW-w64:

```
cmake -S . -B build-mingw -DCMAKE_SYSTEM_NAME=Windows \
  -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres
cmake --build build-mingw
```

## Limitations

This is a viewer, not a build system: MSBuild conditions are not evaluated
(all items are shown), imported `.props`/`.targets` files are not followed
and only common properties are expanded in paths.
