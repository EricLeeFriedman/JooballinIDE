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
* **View > Dark Mode** switches between dark and light appearance immediately.
  The app starts in dark mode each time.
* Selecting a node shows its details (full path, item type, project
  properties, ...) in the pane on the right; the status bar shows counts,
  request-to-ready, load/tree timings and memory use.
* Loading and shell file-icon lookup run in the background. Opening another
  solution while loading queues the latest request; closing discards the
  in-flight result. The window remains usable while loading.
* Only the solution root opens automatically. Folder expansion, Expand All,
  Collapse All and removal of old tree items run in bounded UI slices, so a
  folder with thousands of children does not monopolize the message loop.

`jooballin_dump [--kinds] [--quiet] [--profile] [--repeat N] [--threads N] file.sln`
prints the same tree to the console (Windows and Linux); it is used for
testing and benchmarking.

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
* **Fast UI.** The Win32 tree view stores only node indices; labels and cached
  icons are produced on demand and children are inserted lazily on expansion.
  Siblings are inserted in reverse order at the head of the native list to
  avoid repeated end-of-list scans. Large insertions and removals yield to the
  message loop between short batches. A single loader owns the solution arenas
  until its thread finishes; UI temporaries use a separate arena.
* **Parallel loading** (`src/jobs.h`). A job pool started with the program
  (one worker per logical processor, minus one) loads every project as a
  coarse job. Directory scans for globs and implicit SDK items fan out as one
  fine job per directory (pruned by the glob's literal segments), and each
  `.filters` file is parsed on another worker while its project is parsed.
  Workers write into their own chunked arenas, carved atomically out of the
  global ones, and stage per-project results that are merged serially in
  project order, so threaded and single-threaded loads produce identical
  solutions. Windows file and directory access goes straight to ntdll
  (`NtOpenFile`, `NtQueryDirectoryFile`) because the kernel32 wrappers allocate
  from the process heap.

| Path | Purpose |
| --- | --- |
| `src/base.*`, `src/arena.*`, `src/hash.*`, `src/memory.*` | types, strings, arenas, hash map, memory layout |
| `src/text.*` | BOM / UTF-16 detection and conversion to UTF-8 |
| `src/xml.*` | small non-allocating XML pull parser |
| `src/solution*.cpp` | `.sln` and `.slnx` parsers, solution loading |
| `src/project.cpp` | MSBuild project reader (items, globs, filters, references, targets, ...) |
| `src/jobs.*` | job pool used by the loader |
| `src/tree.*` | builds and sorts the Solution Explorer tree |
| `src/platform_win32.cpp`, `src/platform_posix.cpp` | thin OS layer (POSIX is only for CI/tests) |
| `src/win32_main.cpp` | the Windows application |
| `tools/sln_dump.cpp` | console tree dumper |
| `tests/` | unit and integration tests with a sample solution |

## Building

Requires CMake 3.16+.

`Release` is the shipping configuration (and the default for single-configuration
generators). It explicitly enables speed optimization (`/O2`, inlining and
intrinsics on MSVC; `-O3` on GCC/Clang), dead-code elimination, and interprocedural
optimization (LTO) when supported. MSVC Release links are non-incremental with
identical COMDAT folding. No machine-specific instruction set or relaxed
floating-point semantics is required.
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

## Performance measurements

Build `Release`, then run `jooballin_dump --quiet path/to/UE5.sln` to measure
complete project loading and tree construction without console output overhead.
In the GUI, **ready** measures from the open request until the initial tree has
been populated; **load** and **tree** isolate parsing/I/O and model-tree building.
Remaining large folder populations continue incrementally.

For the load benchmark use:

```
build\Release\jooballin_dump.exe --quiet --profile --repeat 10 path\to\UE5.slnx
```

`--repeat` reports min/avg/max over warm loads. `--profile` breaks the last
load down by phase, worker utilisation, and the slowest projects (read, parse,
directory scan and `.filters` time, directories and entries scanned). It also
shows peak arena use and whether the process obtained memory from the OS (private
bytes or process-heap bytes) during the first and later loads; both must stay at
`+0`. `--threads N` changes the worker count (`0` loads on one thread).

The target for a regular UE5 solution is below **500 ms**. Reference results
on a Ryzen 9 5900X (12 cores/24 threads), NVMe, warm cache, for a UE 5 `.slnx`
with 204 projects, 102,612 files and 311 project/filter files (50 MB):

| Version | load | tree |
| --- | --- | --- |
| single-threaded (before the job pool; it also dropped UE5's `.filters` when scratch overflowed) | ~1650 ms | ~50 ms |
| job pool, 24 workers | ~210 ms | ~47 ms |

The critical path is now `UE5.vcxproj` (23.7 MB, about 155 ms to parse) and
the `Gauntlet.Automation` glob `Plugins/**/Build/Scripts/Gauntlet/**/*.cs`,
which lists about 32,000 directories. Measure the actual
generated solution, projects and filters on the target Windows machine; a
synthetic fixture or responsive background loading alone does not prove that
target. Compare both first-open (cold filesystem cache) and repeated-open
timings, keeping the same files, configuration and machine.

## Limitations

This is a viewer, not a build system: MSBuild conditions are not evaluated
(all items are shown), imported `.props`/`.targets` files are not followed
and only common properties are expanded in paths.
