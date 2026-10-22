# JooballinIDE
Vibe Coded Fast Open of a Sln File

JooballinIDE is the shell of a Visual Studio–like IDE for Windows. It opens a
`.sln` or `.slnx` file and shows everything in it in a Solution Explorer–style
tree: solution folders, solution items, projects, the files of each project
(using `.vcxproj.filters` filters, `Link` metadata and SDK-style implicit
globbing), references, package references, configurations, key project
properties, MSBuild targets and load warnings. Recognized UTF-8 text files can
be edited in the right pane and saved with **File > Save File** (`Ctrl+S`).

## Using it

* **File > Open Solution...** (`Ctrl+O`), drag and drop a solution on the
  window, or pass the path on the command line: `JooballinIDE.exe path\to\My.sln`.
* **File > Reload Solution** (`F5` / `Ctrl+R`) re-reads everything from disk.
* **View > Expand All / Collapse All**.
* **View > Dark Mode** switches between dark and light appearance immediately.
  The app starts in dark mode each time.
* Selecting text files opens them in tabs in the right-hand editor; each tab
  keeps its unsaved edits when you switch files. Use **File > Save File**
  (`Ctrl+S`) to save and **File > Close Tab** (`Ctrl+W`) to close the active tab.
  Other nodes show read-only details (full path, item type, project properties,
  ...). Unsaved edits are marked in the title and prompted before closing tabs,
  changing solutions or exiting. The status bar shows counts, timings and memory use.
* Loading and shell file-icon lookup run in the background. Opening another
  solution while loading queues the latest request; closing discards the
  in-flight result. The window remains usable while loading.
* Only the solution root opens automatically. Folder expansion, Expand All,
  Collapse All and removal of old tree items run in bounded UI slices, so a
  folder with thousands of children does not monopolize the message loop.

* **Build > Select Target...** (`Ctrl+Alt+B`) lists buildable projects and their
  configuration/platform pairs. Discovery runs on the solution loader, including
  when a solution is supplied at startup; the window remains usable. Type to
  filter by project, configuration or platform and press `Enter` to select.
* **Build > Build Target** (`Ctrl+Shift+B`) saves modified editor tabs and builds
  the selected project. **Build > Build and Run** (`Ctrl+F5`) builds first, then
  asks MSBuild for the evaluated output instead of guessing an executable path.
  Library projects are buildable, not launchable. Executable metadata in the
  picker is only a candidate: conditions and imports are resolved on Run.
* **Build > Output** shows a bounded, read-only log. Builds and launched programs
  run in the background, so opening/reloading/closing solutions does not wait for
  them. A submitted command owns a copy of its paths and settings. Exiting the IDE
  stops its execution shell and child processes. One build/run action is active
  at a time.

* **File > Open Any File...** (`Alt+Shift+O`) finds any file in the solution
  (source files, projects, solution items, the solution itself) by name, or by
  path when the query contains `/` or `\`.
* **File > Go To Symbol...** (`Alt+Shift+S`) finds classes, structs, unions,
  enums and enumerators, interfaces, namespaces, functions and methods,
  global and member variables, properties, typedefs/aliases and macros in
  C/C++ and C# files. `Type::member` (or `Type.member`) narrows to members of
  a type. Matching is case-insensitive: exact, prefix, word-start and
  substring matches rank above scattered ("fuzzy") subsequence matches.
* Both open instantly, even while the solution is still loading or being
  indexed; results appear and improve as the index fills in. Use the arrow
  keys / Page Up / Page Down to choose, `Enter` (or double-click) to reveal
  the file in the tree (for symbols the declaration line is selected in the
  preview) and `Esc` to close.
* The index is built in the background after each load (one thread per
  logical processor minus one, at most 12, at below-normal priority) and saved to
  `.jooballin\<solution file name>.index` next to the solution. On the next
  open only files whose size or modification time changed are rescanned.

`jooballin_dump [--kinds] [--quiet] [--profile] [--repeat N] [--threads N]
[--index] [--find-file TEXT] [--find-symbol TEXT] file.sln` prints the same
tree to the console (Windows and Linux); it is used for testing and
benchmarking.

## Design

The code is C++ written in C style: plain structs and free functions, no
classes, templates, STL, exceptions or RTTI (a few operator overloads such as
`String == String` are used). It is data oriented:

* **One allocation.** `memory_init` reserves and commits a single block at
  start-up and splits it into arenas, one per aspect of the program
  (`src/memory.h`): `permanent`, `files` (raw file contents), `strings`
  (constructed strings), `model` (the parsed solution), `tree` (the explorer
  tree), `scratch` (temporaries), `ui` and `search` (the file/symbol index,
  which lives across solution loads). Nothing is freed individually;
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
  message loop between short batches. A single startup-created loader owns the
  solution arenas until its completion event is signaled; UI temporaries use a
  separate arena. Its committed stack and synchronization handles are reused
  across solution loads.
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
* **Search index** (`src/search.h`, `src/symbols.h`). A fast, non-allocating
  lexical scanner (not a compiler) finds declarations in C/C++ and C#. Index
  threads claim files with an atomic counter and append symbols to flat
  arrays (name offset, file, line, kind, parent) that are published with an
  atomic count, so searching the partial index while it grows is safe. A
  dedicated search thread scores names against the latest query (a character
  mask rejects most candidates first) and keeps the best 256 results; the UI
  thread only polls the results from its work timer. The cache is a single
  streamed file validated per file by size and modification time; a damaged
  or outdated cache is ignored and rebuilt.
* **Build/run** (`src/build.h`). A flat, bounded array borrows project/configuration
  strings from the loaded model; no recursive output-directory scan is needed.
  The existing model arena holds the records and reclaims them on reload. A
  persistent Windows PowerShell broker, pipes, worker and fixed command/log buffers are
  created once at startup using the existing permanent arena. Command dispatch
  and output collection do not invoke process-creation APIs inside the IDE at
  runtime. The broker decodes UTF-8 commands explicitly and invokes Windows
  command lines without losing Unicode paths. External shells, build tools and launched programs have their own
  memory; they are not allocation-free. The existing native UI controls also
  retain their Windows-managed storage.

| Path | Purpose |
| --- | --- |
| `src/base.*`, `src/arena.*`, `src/hash.*`, `src/memory.*` | types, strings, arenas, hash map, memory layout |
| `src/text.*` | BOM / UTF-16 detection and conversion to UTF-8 |
| `src/xml.*` | small non-allocating XML pull parser |
| `src/solution*.cpp` | `.sln` and `.slnx` parsers, solution loading |
| `src/project.cpp` | MSBuild project reader (items, globs, filters, references, targets, ...) |
| `src/jobs.*` | job pool used by the loader |
| `src/tree.*` | builds and sorts the Solution Explorer tree |
| `src/symbols.*` | lexical C/C++/C# symbol scanner |
| `src/search.*` | background file/symbol index, on-disk cache and search thread |
| `src/build.*`, `src/build_win32.cpp` | build/run target discovery and background execution |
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

For Visual Studio 2026, use `-G "Visual Studio 18 2026"` in a separate build
directory. Compiler warnings are errors on every target; MSVC linker warnings
are errors too. Changes must pass native MSVC builds and tests in **both Debug
and Release**, not just Linux or MinGW. CI covers Visual Studio 2022 and 2026
on explicitly matched Windows runners. See [AGENTS.md](AGENTS.md) for the
verification commands and agent requirements. CI's `Build verification` check
only passes after all platform jobs succeed; make it a required status check
where branch protection is available.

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

For the search index benchmark add `--index`:

```
build\Release\jooballin_dump.exe --quiet --profile --repeat 10 --index --find-symbol FVector path\to\UE5.slnx
```

It reports `--repeat` full scans without a cache (time and MB/s), then a cold
build that writes the cache and a warm build that reuses it, followed by the
time of each `--find-file` / `--find-symbol` search. With `--profile` it
also reports OS memory growth across the repeated index runs, which must be
`+0`. On a 2-core Linux CI machine, 11,165 system headers (179 MB, 1.0 M
symbols) took ~500 ms to scan on one index thread (~360 MB/s), ~85 ms to
reuse from the cache, and searches took 1–2 ms.

## Limitations

The explorer is not an MSBuild evaluator: conditions are not evaluated for its
items (all items are shown), imported `.props`/`.targets` files are not followed
and only common properties are expanded in displayed paths. Build and Run delegate
evaluation to an installed MSBuild rather than duplicating it. Select targets
explicitly; opening a solution never executes its build scripts.

Build/run requires a supported MSBuild installation (Visual Studio/Build Tools or
an appropriate .NET SDK); Run requires MSBuild's evaluated-property query support.
Projects that require additional workloads, SDKs, environment setup or unsupported
toolchains report tool/build errors in Output. Launch profiles, custom program
arguments and target-framework selection are not supported; console input is not
forwarded. Shell metacharacters in paths or configuration values are rejected
rather than interpreted as commands.
Target discovery and output have fixed capacities; the picker reports truncation.

The symbol scanner is lexical: only the first branch of `#if`/`#else` is
scanned, macros are not expanded, local variables are not indexed, and
unusual code can produce a missing or extra symbol.
