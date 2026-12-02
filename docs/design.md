# Design and performance

How JooballinIDE is built and how to measure it. The rules every change
follows are in [CLAUDE.md](../CLAUDE.md).

## Design

The code is C++ written in C style: plain structs and free functions, no
classes, templates, STL, exceptions or RTTI (a few operator overloads such as
`String == String` are used). It is data oriented:

* **One allocation.** `memory_init` reserves and commits a single block at
  start-up and splits it into arenas, one per aspect of the program
  (`src/base/memory.h`): `permanent`, `files` (raw file contents), `strings`
  (constructed strings), `model` (the parsed solution), `tree` (the explorer
  tree), `scratch` (temporaries), `ui` and `search` (the file/symbol index,
  which lives across solution loads). Nothing is freed individually;
  opening another solution simply resets the solution arenas.
  The editor's documents (16 tabs, each with room for 2 MiB of text, its line
  index, undo log and carets) and the syntax color buffers are carved from
  `permanent` at startup; editing, switching tabs,
  scrolling or changing themes never allocates. Edits that do not fit are
  refused whole.
* **Fixed capacities, graceful degradation.** Arena pushes never crash when
  full; they return null and the loaders record a "truncated" diagnostic and
  show what fit.
* **Flat data.** The solution model (`src/solution/solution.h`) is a set of flat arrays
  (projects, items, references, targets, ...) with index ranges per project.
  Strings are zero-copy slices into the loaded file buffers wherever possible.
  The explorer tree (`src/solution/tree.h`) is one array of nodes linked by indices.
* **GPU rendering** (`src/render/draw.h`, `src/render/render_d3d11.h`).
  Every frame is recorded into a flat draw list of textured quads (rectangle,
  atlas texels, color), split into batches by clip rectangle, in one of two
  alternating frame arenas carved from the UI arena (`src/ui/ui_memory.h`). The
  Direct3D 11 backend copies the list into one dynamic instance buffer and
  issues one instanced draw per batch; solid rectangles sample an opaque
  corner of the glyph atlas and icons sample an RGBA image page next to it,
  so a single shader pair draws everything. Text
  outside the clip rectangle is culled while recording and long lines stop at
  the clip edge, so only visible glyphs cost anything. Frames are drawn only
  when something changed, after waiting on the swap chain's frame latency
  object together with input, so idle windows use no CPU or GPU and input
  reaches the next frame. One device serves every window surface; WARP is
  used when no hardware device exists. Shaders are compiled at build time.
* **Fonts** (`src/render/font.h`, `src/render/glyph_atlas.h`). TrueType files (and
  collections) are read in place from the font arena: `cmap` formats 4 and 12,
  `hmtx`, `kern` and simple and composite `glyf` outlines. Quadratic outlines
  are flattened to line segments and rasterized with exact signed-area
  coverage accumulation (grayscale, no hinting, a quarter pixel horizontal
  positioning). Glyphs live in one fixed 2048 x 2048 8-bit atlas packed into
  shelves; a fixed-capacity hash table maps font, glyph, size and subpixel
  offset to atlas rectangles. When the atlas or its slots run out, the least
  recently used shelves are evicted (never ones used by the frame being
  drawn) and adjacent free shelves merge. Only the changed rectangle is
  uploaded. Every read of font data is bounds checked; damaged fonts produce
  missing glyphs, never crashes. Coverage is shaped by a luminance-dependent
  gamma so light-on-dark and dark-on-light text have similar weight.
* **Immediate-mode UI** (`src/ui/ui.h`). Widgets are function calls made every
  frame that cut rectangles for layout, record quads and report interaction;
  only state that must survive between frames is kept, in a fixed table keyed
  by widget id. Hit testing uses the previous frame's geometry (what is on
  screen when the user clicks): widgets register rectangles in a fixed hit
  list per window, and popups and dialogs draw into higher layers that are hit
  first. Menus, context menus and dialogs take keys before everything else
  and handle keys typed ahead in order. Each OS window is a viewport with its
  own input, hit lists, popups and DPI scale. `src/win32/win32_window.h` turns window
  messages into UI input and answers non-client hit tests from the UI (the
  title bar background moves the window, the caption buttons report
  `HTMAXBUTTON` and friends so Windows offers snap layouts). Widgets that
  show many items, like the tree view (`src/ui/ui_widgets.cpp`), register one hit
  rectangle and describe only their visible rows, so their cost does not
  depend on the number of items.
* **Solution Explorer model** (`src/ide/explorer.h`, `src/ide/workspace.h`). The
  explorer's visible rows are a flat array of node indices rebuilt in one pass
  when something is expanded or collapsed. A workspace loads a solution on a
  background thread (parse, tree, rows, index start) and owns the solution
  arenas only while it runs; requests made meanwhile are coalesced to the
  newest. File icons (`src/win32/win32_icons.h`) are extracted once per file type on
  the loader thread, with alpha, and resampled into the atlas for the window's
  DPI.
* **Reference renderer** (`src/render/render_cpu.h`). A software implementation of
  the draw list rules (pixel centers, clipping, texel lookup, text gamma,
  straight alpha blending) defines what every backend must produce. Golden
  images in `tests/golden` are written by it and checked on every platform;
  the Windows tests require the Direct3D backend (on WARP) to match them.
* **Parallel loading** (`src/base/jobs.h`). A job pool started with the program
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
* **Search index** (`src/code/search.h`, `src/code/symbols.h`). A fast, non-allocating
  lexical scanner (not a compiler) finds declarations in C/C++ and C#. Index
  threads claim files with an atomic counter and append symbols to flat
  arrays (name offset, file, line, kind, parent) that are published with an
  atomic count, so searching the partial index while it grows is safe. A
  dedicated search thread scores names against the latest query (a character
  mask rejects most candidates first) and keeps the best 256 results; the UI
  thread only polls the results from its work timer. The cache is a single
  streamed file validated per file by size and modification time; a damaged
  or outdated cache is ignored and rebuilt.
  For the editor's colors, index threads also enter each declared type,
  function, macro, enumerator, namespace and variable name into an
  open-addressing table of symbol indices (a slot per symbol the index can
  hold, so every name fits) as they publish it, from a scan or the cache. A
  name keeps its strongest declaration, a type before a function (a
  constructor), macro, enumerator, namespace or variable (which are only
  looked up, not colored). The UI thread only looks names up, lock-free, and
  colors again when the table changes; it never builds anything.
* **Completion** (`src/code/completion.h`, `src/ui/ui_completion.h`) is lexical
  like the index and runs on a completion thread started with the program.
  The editor posts a snapshot of the document and what it wants (the list,
  parameter info, an item's declaration) and draws the newest result; it
  never waits. Requests and results pass through lock-free triple buffers,
  so a newer request replaces one not yet taken and the newest result is
  the one read. Until the worker answers, the editor filters the newest
  list by the word typed since (each item carries what its context adds to
  the match), so the keys act on what is shown. On the worker, one forward
  pass over the document up to the caret (no allocation, about a
  millisecond per 200 KB) finds whether the caret is in code, the word
  being typed, a member access before it, the enclosing class of an inline
  or `Type::name` member function, the locals, parameters and members in
  scope with their declared types, and the class bodies already closed;
  typing on in the same word reuses that analysis. Member accesses are
  resolved through those declarations, then through the index: a symbol's
  declaration is read from its file on disk (two files are kept) and parsed
  again to find its type, a function's return type, a class's bases or an
  alias's target. Items are copies, ranked best-first in a fixed array of
  256 (name hashes deduplicate). The worker reads the index in slices of
  256 K symbols between `search_read_begin` and `search_read_end`;
  replacing the index waits for the slice to end, so any solution size
  works while the list improves.
  Content search has its own startup-created worker pool, separate from symbol
  indexing. Files are classified once into stable tier ranges. Workers claim
  files from those ranges and use disjoint fixed I/O, path and result buffers;
  contents are streamed, not cached in memory. The first partial batch is
  published immediately, further updates at most every 16 ms (plus completion).
  Sorted 32-match worker batches merge linearly into the capped result set; cancellation
  is checked within each chunk as well as between reads and files.
  Query generations cancel obsolete work and hide stale results immediately.
  The UI never waits for a complete content scan; workers drain before a
  solution's arrays are replaced or the process shuts down.
  **Find All References** uses a reference index built in the same pass:
  every identifier occurrence becomes one row of three parallel columns, a
  16-bit key and a 32-bit check (two halves of a 64-bit name hash) and a
  packed line/column, appended per file like the symbols and cached with
  them. A query hashes the name once and streams over only the key column of
  each file's live range with SSE2 compares (32 keys per step); the check and
  position columns are read on key matches only. Files are split into
  contiguous groups of about equal reference counts, one per content worker,
  so the per-group hits concatenate into results that are already in
  solution file and source order: no sorting, no pointer chasing and no
  allocation. Previews are then filled per file by the same workers.
  Reference queries have their own query slot and results, so a newer
  query of the other kind interrupts but never replaces them; the
  interrupted query is answered again afterwards, and queries that only
  wait for indexing take turns. The index holds up to 128 M identifier
  occurrences and 8 M symbols (about 1.3 GB and 0.3 GB of the 2 GB search
  arena, plus 32 MB of declared-name slots), sized for an Unreal Engine solution. A file whose symbols or
  references no longer fit keeps the other, is counted, and is left out of
  the cache so the next run scans it again.
  **Live updates** (`search_live_*`, `src/ide/source_watch.h`): the UI posts
  a changed document's text to one of 8 fixed 1 MB slots (a newer text of a
  file replaces one not yet taken) and the source watcher posts changed
  paths to a fixed ring (a full ring checks every file instead). A live
  thread of the index scans each file into its own scratch memory and
  publishes it like an index thread, appending its symbols and references
  and pointing the file's live ranges at them; the old rows are retired, not
  moved, so readers never see a half-written file. When the room retired
  rows took runs out, the live thread starts the index over from its cache
  (only changed files are read again) and bumps `search_live_generation`,
  which makes the UI post its edited documents again. The source watcher
  works out its folders on its own thread, reading the index's paths in
  short read sections, and opens them through ntdll; their events and
  notification buffers are made at start-up.
* **Building** (`src/ide/build.h`). One build thread is started with the
  program and takes one request at a time; the request is copied out of the
  solution, so reloading meanwhile is safe. MSBuild runs as a child process
  (`platform_process_*`) whose standard output and error share one pipe, in
  a Windows job object: cancelling ends MSBuild and everything it started
  at once, and the build ends when MSBuild exits even if a process it
  started (`mspdbsrv.exe`, build servers) keeps the pipe open. Output goes
  through a fixed 1 MiB single-producer ring that the UI drains on a timer
  into the Output panel's read-only document, which drops its oldest lines
  beyond 4 MiB. The build thread parses each line for errors and warnings
  into a fixed table (8192 diagnostics, 1 MiB of text, a hash set to keep
  each once) that the Error List reads as it grows; what does not fit is
  counted and the list says so.
* **Terminal** (`src/ide/terminal.h`, `src/ui/ui_terminal.h`). The shell runs on a
  pseudo terminal (`platform_terminal_*`: ConPTY on Windows, looked up at run
  time, a pty on POSIX) in a job object, so it and what it started end with
  the IDE. Three threads made at start-up serve it: one starts, resizes and
  ends sessions and writes the input the UI queues (a 64 KiB ring), one reads
  the output into a 1 MiB ring (waiting while it is full, so nothing is
  lost), and one waits for the shell to exit and closes the pseudo console.
  The UI thread only posts requests and drains the ring when notified, at
  most 256 KiB per message, into a VT/xterm emulator (`TerminalScreen`) whose
  grid, 5000-line scrollback and alternate screen are carved once. The view
  draws only the visible rows, in runs of one color.

Sources live in one folder per layer. A folder uses only its own headers and
those of the folders above it in this table (`render/` uses only `base/`), and
includes name the folder: `#include "base/arena.h"`. File names are unique
across `src/`.

| Path | Purpose |
| --- | --- |
| `src/base/` | the foundation; uses nothing else |
| `src/base/base.*`, `arena.*`, `hash.*`, `memory.*` | types, strings, arenas, hash map, memory layout |
| `src/base/text.*` | BOM / UTF-16 detection and conversion to UTF-8 |
| `src/base/xml.*` | small non-allocating XML pull parser |
| `src/base/jobs.*` | job pool used by the loader |
| `src/base/platform.h`, `platform_win32.cpp`, `platform_posix.cpp` | thin OS layer (POSIX is only for CI/tests) |
| `src/solution/` | the solution model |
| `src/solution/solution*` | `.sln` and `.slnx` parsers, solution loading |
| `src/solution/project.cpp` | MSBuild project reader (items, globs, filters, references, targets, ...) |
| `src/solution/tree.*` | builds and sorts the Solution Explorer tree |
| `src/code/` | reading, indexing, completing and editing source text, without UI |
| `src/code/symbols.*` | lexical C/C++/C# symbol scanner |
| `src/code/syntax.*` | allocation-free syntax classification for editor text |
| `src/code/search.*` | background file/symbol index, on-disk cache, search thread and live updates |
| `src/ide/source_watch.*` | watches the folders of the source files and posts changed files to the index |
| `src/code/symbol_colors.*` | colors identifiers the index declares (types, functions, macros, enumerators) |
| `src/code/completion.*` | IntelliSense analysis: context at the caret, type resolution, ranked items, parameter info |
| `src/code/dotnet.*` | .NET namespaces, types and members from assembly metadata, and the assemblies a solution's C# projects compile against |
| `src/code/finder.*` | search queries, streaming results and result text for the finder |
| `src/code/editor.*` | editor document model: gap buffer, line index, multiple carets, undo |
| `src/ide/` | what the IDE does, without UI |
| `src/ide/workspace.*`, `explorer.*` | background solution loading, Solution Explorer rows, details, text files, recent list |
| `src/ide/watch.*` | noticing outside changes to the solution's own files |
| `src/ide/build.*`, `build_eval.cpp` | configuration mapping, startup project, MSBuild command lines, what Start runs, the build runner thread |
| `src/ide/debugger.*` | finding raddbg, its command lines, its text commands and the thread that sends them (locations, breakpoints) |
| `src/ide/scaffold.*` | new solutions, projects and items |
| `src/ide/exclusions.*` | the folders to suggest for an antivirus exclusion |
| `src/ide/reveal.*` | Open Containing Folder in File Explorer or a terminal |
| `src/ide/jumplist.*` | the recent solutions in the taskbar's Jump List: the helper's protocol and the thread that runs it |
| `src/ide/session.*` | the open tabs kept with a solution: their list, and the thread that writes it and reads the tabs back |
| `src/ide/terminal.*` | the terminal emulator (VT/xterm screen, scrollback, alternate screen), the default shell and the shell's runner threads |
| `src/render/` | drawing; uses only `base/` |
| `src/render/font.*`, `glyph_atlas.*` | TrueType parser and rasterizer, glyph cache and atlas |
| `src/render/draw.*`, `render_cpu.*` | draw lists, text layout, software reference renderer |
| `src/render/ico.*` | Windows icon (.ico) files |
| `src/render/render_d3d11.*`, `shaders/ui.hlsl` | Direct3D 11 backend and its shaders (Windows only) |
| `src/ui/` | the immediate-mode UI and the views drawn with it |
| `src/ui/ui.*`, `ui_menu.cpp`, `ui_chrome.cpp` | immediate-mode UI: layout, input, hit testing, menus, dialogs, title bar |
| `src/ui/ui_widgets.cpp` | images, scroll bars, splitters, tab bars, text fields, virtualized tree and list views |
| `src/ui/ui_memory.*` | frame, font, glyph, scratch, renderer, widget and temporary arenas of the UI |
| `src/ui/dock.*` | docking layout: split tree of tab groups per window, auto-hidden panels, saved layouts |
| `src/ui/ui_dock.*` | docking UI: tab groups, splitters, auto-hide strips and flyouts, drag and drop guides |
| `src/ui/ui_editor.*` | the code editor view: drawing, keys, mouse, carets and selections |
| `src/ui/ui_completion.*` | the completion list and parameter info popups of the editor |
| `src/ui/ui_create.*` | the dialog that names a new solution, project or item |
| `src/ui/ui_terminal.*` | the terminal view: drawing, key encoding, selection, copy and paste |
| `src/win32/` | the Windows application (Windows only) |
| `src/win32/win32_window.*` | GPU-drawn Win32 windows (main and floating): input, custom caption, DPI, message loop |
| `src/win32/win32_icons.*` | shell file icons for the UI |
| `src/win32/win32_main.cpp` | the Windows application |
| `tools/sln_dump.cpp` | console tree dumper |
| `tools/mark_icon.cpp` | build step that draws the app mark into the exe's icon (`app.ico`, embedded by `src/win32/app.rc.in`) |
| `tests/` | unit and integration tests with a sample solution; golden images in `tests/golden` |

## Performance measurements

Build `Release`, then run `jooballin_dump --quiet path/to/UE5.sln` to measure
complete project loading and tree construction without console output overhead.
In the IDE, **ready** measures from the open request until the solution is
shown; **load** and **tree** isolate parsing/I/O and model-tree building.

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

To measure the complete Windows open from the recent list, including tree
construction, icons, search-index setup and showing the solution:

```
build\Release\jooballin_app_tests.exe --benchmark path\to\UE5.slnx 20
```

This optional benchmark opens a visible window (hardware renderer) and fails
if any open takes 500 ms or more. It does not change your saved recent list or
layout. It reports each open's phases and min/average/max; the first open
includes a fresh application icon cache, while later opens reuse it and wait
for background indexing between runs. Run it in a fresh process to repeat
first-open measurements (this does not flush the OS file cache).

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

For **Find All References**, use `--find-refs NAME`:

```
build\Release\jooballin_dump.exe --quiet --repeat 5 --find-refs FVector path\to\UE5.slnx
```

It reports the occurrences and files found, the scan time of the reference
index, the time until the result set is published and until all previews are
loaded. On a 4-core Linux VM, a synthetic 4,800-file solution (91 MB of C++,
6.3 M identifier occurrences) took 0.4–0.5 ms to scan for a rare name and
1–2 ms for names with thousands of occurrences; previews followed in 3–16 ms.

For **Find in Files**, use `--find-text` (literal ASCII-case-insensitive text):

```
build\Release\jooballin_dump.exe --quiet --profile --repeat 3 --search-threads 4 --find-text FVector path\to\UE5.slnx
```

This warms the query, then reports first-result and complete-query latency for
each repetition, participating content workers, files scanned and OS memory
deltas. First-result timing is sampled by a 1 ms polling loop; `-1` means no
match. `--search-threads` selects the startup index/content pool sizes (1–16);
`--threads` independently selects solution-loading workers. Compare a common
query, a sparse query and an absent query: reaching the 256-result cap can
finish early, whereas proving absence still requires reading every text file.
Warm repeated content queries must report zero private/heap memory growth.
Cold filesystem/antivirus costs and real Unreal project sizes still need
measurement on the target Windows machine; synthetic Linux timings are not
a promise of instant complete scans.

A synthetic Linux Release run on 100,000 distinct generated C++ files
(395.39 MiB, warm filesystem) reduced an absent-query scan from 1.08–1.18 s
on the old serial scanner to 0.53–0.60 s with four content workers (the new
single-worker scanner took 0.85–0.86 s). A two-match sparse query streamed its
first result in 0.1–4.3 ms and completed in 0.53–0.58 s; a common query reached
the 256-result cap in 2.5–4.0 ms. Repeated queries reported zero private/heap
growth. These are generated-source measurements, not an Unreal/MSVC benchmark.
The 1.08–1.18 s baseline used the pre-change serial content scanner, not the
new parallel implementation configured with one worker.

