# JooballinIDE
Vibe Coded Fast Open of a Sln File

JooballinIDE is the shell of a Visual Studio–like IDE for Windows. It opens a
`.sln` or `.slnx` file and shows everything in it in a Solution Explorer–style
tree: solution folders, solution items, projects, the files of each project
(using `.vcxproj.filters` filters, `Link` metadata and SDK-style implicit
globbing), references, package references, configurations, key project
properties, MSBuild targets and load warnings. Text files open in a code
editor with multiple carets, column selection, undo and syntax highlighting.

Everything in its windows is drawn by the IDE's own Direct3D 11 renderer,
TrueType rasterizer, glyph atlas and immediate-mode UI, including the title
bar, menus, context menus, dialogs, the Solution Explorer, the editor, tabs
and the status bar. It does not use GDI, DirectWrite or common controls (only
the native Open dialogs and the shell's file icons).

## Using it

`JooballinIDE.exe [--warp] [solution or file]`; `--warp` forces the Windows
software rasterizer.

* **File > Open Solution...** (`Ctrl+O`), drag and drop a solution on the
  window, or pass the path on the command line. Other files open in a tab
  (**File > Open File...**).
* **File > Open Folder...** (`Ctrl+Shift+Alt+O`) opens a folder, like Visual
  Studio's Open Folder. The **Folder Explorer** (the Solution Explorer's
  panel, named for what it shows) lists every directory and file below it
  in the same tree, sorted the same way, with the same Track Active Item,
  views, search and context menus. Hidden entries (`.git`, `.vs`,
  `.jooballin`, names starting with `.`) and CMake build trees (directories
  holding a `CMakeCache.txt`) are not listed. The folder picker runs on a
  thread of its own, so the window keeps drawing while it is open. Recent
  folders show in **File > Open Recent** and the Jump List next to
  solutions, and the open tabs and toolbar choices are kept in the
  folder's `.jooballin`.
  * With a `CMakeLists.txt` in the folder, the toolbar builds its targets:
    the configurations are CMake's (Debug, Release, RelWithDebInfo,
    MinSizeRel, on x64) and the startup projects are the targets the CMake
    files declare (`add_executable`, `add_library` and `add_custom_target`,
    following `add_subdirectory` and expanding the variables `set()` and
    `project()` make; the first program the top `CMakeLists.txt` declares
    starts out chosen). Build, Rebuild, Clean, Start and Debug work as they
    do for a solution, with CMake instead of MSBuild: each configuration
    builds in its own tree, `out\build\jooballin-x64-<Configuration>`, which
    the first build configures (`cmake -S <folder> -B <tree>
    -DCMAKE_BUILD_TYPE=<Configuration> -A x64`, with CMake's default
    generator, Visual Studio's, which needs no developer prompt; set
    `CMAKE_GENERATOR` to choose another); then `cmake --build <tree> --config
    <Configuration> --target <target>` (`--clean-first` to rebuild, the
    `clean` target to clean). Start and Debug run the program CMake's file
    API says the target builds, in its folder. The CMake that comes with
    Visual Studio (its C++ CMake tools) is used, else `cmake` on `PATH`; set
    `JOOBALLIN_CMAKE` to use another command.
* **File > New > Blank Solution...** (`Ctrl+Shift+N`) creates an empty
  solution and opens it, and **File > Add > New Project...** (also in the
  Solution Explorer's context menu) adds an empty project to the open one,
  as Visual Studio's Blank Solution, Empty Project, Static Library and
  Console App templates do. A dialog asks for the format (`.slnx`, the
  default, or `.sln`) or the template (an empty C++ project, a C++ static
  library, `<ConfigurationType>StaticLibrary</ConfigurationType>`, which
  builds a `.lib`, or an SDK-style C# console application
  for `net10.0`, `<OutputType>Exe</OutputType>`, which Start runs), the
  name and the location (typed or pasted; there is no Browse button,
  because a native folder picker would make the UI thread wait), and says
  what it will create: a solution or project named `Name` goes to
  `<location>\Name\Name.slnx` (or `.sln`, `.vcxproj` with Visual Studio's
  Source/Header/Resource Files filters, `.csproj`). Names Visual Studio
  refuses are refused the same way. A new C++ project builds with the
  toolset of the MSBuild that builds it (`$(DefaultPlatformToolset)`).
  * A new C# project gets its `Program.cs` unless the dialog's check box
    (checked by default) is cleared: `Console.WriteLine("Hello, World!");`
    as a top-level statement, so the project builds and runs as created.
    It opens once the solution has loaded. Without it the project needs a
    file with an entry point before it builds.
  * A new C# project also gets a `NuGet.Config` in its folder that clears
    the package and audit sources (unless the folder has one), so building
    it never downloads anything: an SDK-style project still needs the
    restore that writes `obj\project.assets.json`, but without packages that
    restore only uses the targeting packs that come with the .NET SDK (the
    framework's assemblies, `System.IO` and the rest, need no reference).
    **Add > Reference...** turns nuget.org on in that file when it adds a
    package; a `NuGet.Config` written by hand is left alone.
  * The project is added to the solution file with Visual Studio's
    configuration mappings: in a `.sln`, a line pair for every solution
    configuration (Debug-like names build Debug, others Release; `x86`
    builds `Win32`; C# builds `Any CPU`), and a solution without
    configurations gets the ones Visual Studio gives a first project; in a
    `.slnx`, the first C++ project adds the `x64` and `x86` platforms. The
    rest of the file, its line endings and its byte order mark are kept, and
    it is replaced in one step through a temporary file.
  * Nothing that exists is overwritten, and a solution file that cannot be
    edited leaves the disk as it was; a dialog says why.
  * The files are written on the solution loader's thread, which then loads
    the solution and selects the new project. Like Reload Solution, adding a
    project keeps the open documents (unsaved changes and all) and the
    Solution Explorer's expanded folders.
* **File > Add > New Item...** (`Ctrl+Shift+A`, also in the Solution
  Explorer's context menu) adds an empty file to the project holding the
  Solution Explorer's selection (else the startup project), like Visual
  Studio's Add New Item: a C++ file (`Source.cpp`) or header (`Header.h`)
  in a C++ project, a code file (`CodeFile1.cs`) in a C# project. The name
  is the first one the location's folder does not have yet (`Source1.cpp`,
  ...), as in Visual Studio: the dialog opens at once, a thread of its own
  looks at the folder (a few file checks, whatever the project's size) and
  the free names replace the first ones when it answers; typing another
  location asks again, the newest request replacing the one in flight. A
  name typed without an extension gets the template's, and the location
  is the project's folder (a missing folder is created). A file that
  exists or that the project lists is refused when creating, on the loader
  thread.
  * A C++ file goes into the `.vcxproj` as `ClCompile` (sources), `ClInclude`
    (headers) or `None`, in a new `<ItemGroup>` before the import of
    `Microsoft.Cpp.targets`, and into the `.vcxproj.filters` under Source
    Files or Header Files when the project has them. An SDK-style C#
    project lists `.cs` files by itself and is not changed; an older C#
    project gets a `Compile` item. The project keeps its line endings and
    byte order mark and is replaced in one step.
  * As with a new project, nothing is overwritten, the files are written on
    the loader thread, the open documents stay open, and the new file is
    selected and opened once the solution has loaded again.
* **File > Add > Reference...** (also in the Solution Explorer's context
  menu) adds a reference to the C# project holding the selection: a NuGet
  package by its id (`Anthropic`) at the version typed, a floating version
  or range, or the latest (`*`) when the version is left empty, written as
  `<PackageReference Include="..." Version="..." />`; or an assembly file
  by its full path, written as `<Reference>` with a `HintPath` relative to
  the project. The project's `NuGet.Config` gets nuget.org (see above), so
  the next build restores the package. A reference the project has is
  refused; like Add New Item, the project is rewritten on the loader thread
  and the solution loads again.
  On a C++ project it adds another C++ project of the solution, typed by
  name (the first static library is suggested), written as Visual Studio
  writes it: `<ProjectReference Include="..\Engine\Engine.vcxproj">` with
  the referenced project's `<Project>{guid}</Project>`, so MSBuild builds
  that project first and links its `.lib`. Unlike Visual Studio, it also
  adds the referenced project's folder (`..\Engine`) to the project's
  include directories in every configuration, as an unconditional
  `<ItemDefinitionGroup>` that sets
  `AdditionalIncludeDirectories` to `..\Engine;%(AdditionalIncludeDirectories)`,
  so the library's headers can be included by name; a folder the project
  lists already is not added again. The project itself and a
  project that is not a loaded C++ project are refused in the dialog; one
  that already builds on this project (a cycle, found by following the
  project files' references on the loader thread) is refused when adding.
* **Remove** (`Del`, or the Solution Explorer's context menu on a reference)
  removes a package, assembly or project reference from its C# project, or
  a project reference from its C++ project (with the include directory it
  added, unless another reference in that folder still needs it, and only
  while that group is as it was written):
  its item goes from the project file, with its lines and the `<ItemGroup>`
  it leaves empty, and the rest of the file is kept as it was. A reference
  the project file does not list itself (one from an imported `.props`, or
  one listed with others in a single item) is not removed; a dialog says
  why.
* **File > Open Recent** lists the eight most recently opened solutions and
  persists them between runs in the user's local app-data directory.
* **The taskbar's Jump List** shows the same recent solutions: right-click
  the IDE's taskbar button (or its pinned shortcut) and pick one to start the
  IDE with it, as in Visual Studio. Windows' own **Pin to this list**,
  **Unpin from this list** and **Remove from this list** work on them; a
  solution removed there leaves File > Open Recent too, the next time the
  list is written (at start-up and whenever another solution is opened),
  unless it is the solution open then. The list is written by the IDE's exe
  in a helper mode (`JooballinIDE.exe --jump-list`), on a background thread,
  so the shell's COM objects never run in the IDE's process.
* **Open tabs are kept with the solution**, as Visual Studio keeps them in
  its `.suo`: opening a solution again (in this run or the next) opens the
  files it had open, in their order, with each caret and scroll position
  where it was and the tab that was active active. The list is
  `.jooballin\<solution file name>.tabs` next to the solution, written on a
  background thread whenever a tab opens, closes, moves or is activated, and
  with the carets when the solution closes or the IDE exits; files are
  stored relative to the solution's folder when they are inside it. Tabs
  stream in as a background thread reads them; files that can no longer be
  opened are skipped, and a damaged list is ignored.
* **File > Reload Solution** re-reads everything from disk. The open
  documents stay open, unsaved changes and all, and the reload stays on the
  one being edited: its node is selected in the Solution Explorer, whose
  expanded folders come back, and the keyboard stays where it was.
* **File > Rebuild Symbol Index** deletes the solution's index cache and
  reloads the solution the same way, so every source file is scanned again
  (useful to test indexing changes or to measure a first-time index).
* **Changes made by other programs** to the solution file, a project file or
  a C++ project's `.filters` reload the solution as Reload Solution does,
  like Visual Studio. A background thread compares the files' sizes and
  write times twice a second while the IDE is the active application (it
  opens no file) and sleeps while it is not; switching back to the IDE
  checks at once. A program that writes in several steps causes one reload,
  and the IDE's own changes (adding or removing something) are not news. A
  change that comes while a dialog is open reloads once it closes.
* **File > Exclude Solution Folders from Defender...** offers to exclude the
  folders holding the solution's source files from Microsoft Defender
  real-time scanning (see below).
* Solutions load in the background; the window stays responsive, opening
  another solution while one loads queues the newest request and closing
  discards the load in flight.
* **The Solution Explorer** is a virtualized tree with Explorer's file icons:
  arrows, `Home`/`End`, `Page Up`/`Page Down`, `Left`/`Right` and `Enter`
  navigate it, and **View > Expand All**/**Collapse All** are instant on any
  solution size. Selecting a text file opens it in a document tab (`Ctrl+W`
  or a middle click closes it), and so does selecting a project, whose
  project file opens as text; other nodes show their details (full path,
  item type, project properties, ...). **View > New Solution Explorer View**
  adds up to three more Solution Explorers that expand independently.
  **Track Active Item**, the button on each Solution Explorer's toolbar (and
  in its context menu), is on by default: when a file of the solution
  becomes the active tab (a tab clicked, a file opened), the view expands
  its folders, selects it and scrolls to it, like Visual Studio's option of
  that name. Each view has its own, kept between runs. The Folder Explorer
  of an opened folder tracks the active file the same way.
  Right-clicking a file, project or solution (or a document's tab) offers
  **Open Containing Folder in File Explorer** (the file selected) and **Open
  Containing Folder in Terminal** (Windows Terminal, else `cmd.exe`); a
  background thread starts them so the window never waits.
* **View > Navigate Backward**/**Navigate Forward** (the mouse's back and
  forward buttons, or a keyboard's Browser Back and Forward keys) walk the
  tab history: the documents in the order they were activated, like a
  browser's history. Activating another tab drops the entries ahead; a
  closed tab leaves the history.
* **A tab's context menu** (right-click it) has **Close Tabs to the Left**
  and **Close Tabs to the Right**, which close every tab on that side of it
  in its group and show it. Each tab with unsaved changes asks first: Save
  or Don't Save closes it and goes on with the rest; Cancel keeps it and
  the tabs after it.
* **Resting the mouse on a document's tab** shows the file's full path in a
  tooltip, as in Visual Studio. It waits for the system's hover time, then
  moves straight from tab to tab while it shows; a click hides it.
* **The editor** keeps each document in a gap buffer with a line index, undo
  log and caret table allocated once per tab, and edits like Visual Studio:
  arrows, `Home`/`End`, `Page Up`/`Page Down` (`Shift` selects, `Ctrl` moves
  by words or to the ends), `Backspace`/`Delete` (`Ctrl`: words), `Enter`
  keeps the indentation, `Tab`/`Shift+Tab` indent selected lines,
  `Ctrl+A`/`C`/`X`/`V` (without a selection whole lines), `Ctrl+Z`/`Ctrl+Y`
  with grouped typing. Multiple carets: `Ctrl+Alt`+click adds one,
  `Ctrl+Alt+Up`/`Down` adds one above or below, `Alt`+drag and
  `Alt+Shift`+arrows select columns, a paste with one line per caret gives
  each caret its line, and `Escape` returns to one caret. `Ctrl` + wheel or
  `Ctrl` + `+`/`-`/`0` changes the code font size.
* **File > Save** (`Ctrl+S`) and **Save All** (`Ctrl+Shift+S`) write files
  through a temporary file that then replaces the original. Unsaved changes
  are marked on the tab and in the title; closing a changed tab, changing
  solutions or exiting asks to save first.
* Syntax highlighting colors keywords, strings, comments, numbers and
  directives in both themes, plus the types, functions, macros and enum
  values the solution's symbol index knows as it fills in (every declared
  name, wherever it is used; a class's constructor does not turn its name
  into a function). C# documents also color the public types of the
  assemblies their projects compile against (the same ones IntelliSense
  reads, below), and the values of their enums, as Visual Studio does:
  `Console`, `List`, `AnthropicClient`, `ConsoleColor.Red`. A type colors
  where the document sees it: its namespace imported (a `using` directive,
  a namespace the document declares, the SDK's implicit usings) or written
  out (`System.Text.StringBuilder`, `global::`), and also at `new T(` and
  in attributes (`[Obsolete]`). After a `.` only what follows a namespace
  or an enum colors, so a member named like a type does not. The colors
  come once the completion thread has read the assemblies (opening a C#
  document starts it); the editor never waits for them. Lexical
  highlighting covers C/C++, C#, JS/TS/Java/Go/Rust, Python, JSON and
  XML/HTML/MSBuild markup; other files are plain text.
* **IntelliSense** completes C/C++ and C# code from the solution's symbol
  index and the document itself. Typing the first letter of a word, `.`,
  `->` or `::` opens a list under the caret; more letters filter it (prefix
  matches first, then word starts like `ad` in `app_active_document`,
  initials like `aad` and substrings), `Up`/`Down`/`Page Up`/`Page Down`
  choose, `Enter` or `Tab` insert the choice (a word already typed out in
  full leaves them their usual work), `Escape` closes it, and a double click
  inserts. Likely names come first: parameters and locals in scope, then
  the members of the class whose member function holds the caret (inline in
  its body or defined as `Type::name`) and its base classes' members, then
  the file's own symbols, keywords, other words of the document and every
  other symbol in scope (other classes' members only after a qualifier).
  After `.`, `->` or `::` the list holds the members of the type before it:
  locals' and members' declared types, `auto`/`var` initializers
  (`new T`, calls' return types, casts), `this`, typedefs and `using`
  aliases, smart pointers' targets after `->`, containers' elements in
  range-based `for`, and chains such as `a.b()->c[0].`; namespaces and enums
  list what they contain. Under the list the chosen item's declaration and
  where it comes from are shown. Typing `(` after a function shows its
  declaration, return type included, above the caret with the current
  parameter highlighted as you type commas (`Up` and `Down` step through
  overloads; constructors too). Functions the document declares itself are
  shown before the index has them (unsaved, or no solution open). In C#,
  methods and constructors of the referenced assemblies (the .NET libraries,
  NuGet packages: `Console.WriteLine(`, `client.Messages.Create(`, `new
  HttpClient(`) show every overload as the assembly declares it, the way
  Visual Studio does (`void WriteLine(string? value)`). **Edit >
  IntelliSense** has **List Members** (`Ctrl+J`), **Parameter Info**
  (`Ctrl+Shift+Space`), **Complete Word** (`Ctrl+Space`, which inserts
  at once when only one name matches) and **Quick Actions and
  Refactorings** (`Alt+Enter`, below). Class bodies the document declares
  are used before the index has them (unsaved, or no solution open); other
  text files complete the document's own words.
  * `Alt+Enter` opens **Quick Actions and Refactorings** at the caret: a
    menu of what can be done there, and only that. `Up` and `Down` choose,
    `Enter`, `Tab` or a click runs the choice, `Escape` closes it; with
    nothing to offer it says so. Its actions:
    * **Use explicit type**, on the `var` of a C# local whose type is
      known: writes the type in place of `var` (`var list = new
      List<string>();` becomes `List<string> list = ...`), as one undo
      step. It works for literals, `new`, casts, `as`, `await` of a
      `Task<T>`, `foreach` over arrays and collections, `out var` arguments
      of library methods, and chains of locals, members and calls whose
      declared type is known; a type not known for certain is not offered.
    * **Rename...**, on an identifier that can be renamed (see Rename
      below).
  * In a C# `using` directive (`using`, `global using`, `using static`,
    `using Alias =`) the list holds namespaces, one part at a time:
    `using System.` lists `Collections`, `IO`, `Text`, ... They come from
    the solution's C# files and from the assemblies its C# projects compile
    against: the target framework's reference assemblies in the .NET SDK
    (and those of the shared frameworks they use, such as ASP.NET Core),
    the NuGet packages they reference once a restore has put them in the
    global packages folder, and the assembly files they reference. The
    namespaces are read straight from each assembly's .NET metadata on the
    completion thread, once a C# document is shown, one assembly between
    requests; a list shown meanwhile fills in as they come. They are read
    again after a build, when a restore may have added packages, and on
    **Reload** or **Rebuild Index**; an assembly file a project references
    directly is read again whenever its size or write time changed (a
    rebuilt library).
  * The same assemblies' public types complete in C# code where their
    namespace is imported (the document's `using` directives, the
    namespaces it declares, and the SDK's implicit usings); `Ns.` lists a
    namespace's namespaces and types, `Type.` a type's static members (an
    enum's values), `value.` the instance members of a value whose declared
    type is an assembly type (and of its bases), and `using static` types'
    static members complete unqualified. Members are known by name only, so
    nothing after an assembly member resolves. When more types or members
    than fit are read, the list says some are missing.
* **Edit > Find...** (`Ctrl+F`) opens a find bar over the active document: it
  highlights and counts the matches as you type, `Enter`/`F3` and
  `Shift+Enter`/`Shift+F3` step through them (wrapping), and `Escape` closes
  it. The search is literal and ASCII-case-insensitive and sees unsaved
  edits.
* **File > Open Any File...** (`Alt+Shift+O`) finds any file in the solution
  (source files, projects, solution items, the solution itself) by name, or by
  path when the query contains `/` or `\`.
* **File > Toggle Header/Source File** (`Alt+O`, also in the editor's context
  menu) switches between a header (`.h`) and its source file (`.cpp` or `.c`)
  of the same name, ignoring case; other extensions (`.hpp`, `.cc`, ...) do
  not take part.
  A solution file in the same folder comes first, then one next to it on disk
  (even when the solution does not list it, or no solution is open), then the
  solution's file whose folder is nearest (so `Public\Widget.h` and
  `Private\Widget.cpp` pair up). `.cpp` is preferred to `.c`. When nothing
  pairs with the file, it beeps. Solution files are
  looked up by name in a table the indexer builds in the background moments
  after a solution loads, so a lookup costs the same on any solution size;
  the disk is checked on a background thread and the file opens when the
  answer arrives, so the window never waits.
* **File > Go To Symbol...** (`Alt+Shift+S`) finds classes, structs, unions,
  enums and enumerators, interfaces, namespaces, functions and methods,
  global and member variables, properties, typedefs/aliases and macros in
  C/C++ and C# files. `Type::member` (or `Type.member`) narrows to members of
  a type. Matching is case-insensitive: exact, prefix, word-start and
  substring matches rank above scattered ("fuzzy") subsequence matches.
* **Edit > Find in Files...** (`Ctrl+Shift+F`) lists matching files with
  1-based line/column locations and source-line excerpts across the
  solution's text files on disk (up to 256 results). The search is literal
  and ASCII-case-insensitive; results stream in while you keep typing, code
  is searched before ordinary text and project metadata, and completed
  results follow stable file/line order within each tier.
* **Edit > Find All References** (`Alt+Shift+F`, or the editor's context
  menu) lists every occurrence in the solution's C/C++ and C# files of the
  identifier at the caret. Matching is lexical, exact and case sensitive:
  uses, declarations (marked with their kind), locals, macros and code in
  inactive `#if` branches are all found; comments, string literals and
  `#include` paths are not. Results are in solution order with
  `path:line:column` and the source line. Up to 32768 results are listed (the
  total is always reported). The search reads a precomputed reference index
  instead of the files, so the results are complete about a millisecond
  after the key press, even for millions of identifiers.
* The references are listed in the **Find Results** panel (**View > Find
  Results**), a tool panel docked under the documents with the Terminal and
  Output panels (as another tab of their group, and the Output panel joins it
  the same way). There is only one: finding again
  replaces its results, and the finder and other searches leave them alone.
  Its field takes another identifier (results follow as you type); arrows
  choose a result, `Enter` or a double click opens it with the identifier
  selected, and `Escape` returns to the document. When the index ran out of
  room, the status line says how many source files have no references
  indexed.
* **Edit > Rename...** (`Alt+Shift+R`, Visual Studio's `Ctrl+R, Ctrl+R`, or
  the editor's context menu) renames the identifier at the caret and every
  reference to it in the solution's C/C++ and C# files, by the same lexical
  rules as Find All References. A bar over the document takes the new name
  (it must be an identifier, not a keyword) while the Find Results panel
  shows what will change; `Enter` renames and `Escape` cancels. If the index
  is still being built, `Enter` waits for it without blocking. Open documents
  are edited in place, unsaved, and one `Ctrl+Z` puts each back; if one of
  them cannot take the rename, nothing is renamed. Every other file that
  references the name is rewritten on disk on a background thread (through a
  temporary file, a UTF-8 byte order mark kept). The status bar shows the
  progress and the result; files that could not be renamed (not UTF-8,
  larger than 2 MB, or unreadable) are listed in a message. The live index
  (below) picks up both the edited documents and the rewritten files, so a
  second rename or Find All References sees the new name.
* The first three open a search box over the window that opens instantly,
  even while the solution is still loading or being indexed; results appear
  and improve as the index fills in. Arrows choose a result, `Enter` (or a
  double click) reveals it in the Solution Explorer and opens it at the
  match, and `Escape` closes the box.
* The index is built in the background after each load (one thread per
  logical processor, at least 4 and at most 32, at normal priority) and saved to
  `.jooballin\<solution file name>.index` next to the solution. On the next
  open only files whose size or modification time changed are rescanned.
* The index stays live between loads. What an open source document says
  reaches it about 300 ms after typing stops (and while typing goes on,
  every 300 ms), without a save, so Go To Symbol, Find All References,
  colors and completion follow edits. Closing the document without saving
  hands the file back to the disk. Files other programs change (a `git
  checkout`, another editor, a code generator) are read again as soon as
  Windows reports the change: the folders holding the solution's source
  files (the fewest trees that cover them, at most 32) are watched for
  changes, with no polling. When Windows drops notifications (too many
  changes at once), every source file is checked against the disk instead.
* Microsoft Defender scans every file the indexer opens, which can make a
  first-time index of a large solution (an Unreal Engine project, say) wait on
  the scanner: the IDE uses little CPU while `MsMpEng.exe` uses a lot. The IDE
  measures both during each index run. When a run reads at least 2000 files
  and Defender spends at least 3 s of CPU, and at least half as much as the
  IDE, it offers once per solution to exclude the solution's folders: the
  solution directory and, for files outside it, the deepest folder they
  share (for example an engine installed elsewhere). Folders that contain or
  are the user profile, Desktop, Documents, Downloads, OneDrive, Windows,
  Program Files, ProgramData or the temp folder are never suggested, nor is
  a drive root. Nothing is excluded unless you choose **Yes** and approve the
  Windows administrator prompt (it runs `Add-MpPreference -ExclusionPath`).
  Choosing **No** stops the offer for that solution; the File menu command
  offers it again. Excluded folders are no longer scanned for malware.
* **The toolbar** under the title bar works like Visual Studio's: choose the
  solution configuration (Debug, Release, Development Editor, ...), the
  platform and the startup project, then press **Start** (the green triangle,
  `Ctrl+F5`) to build the startup project and run it, or **Build**
  (`Ctrl+Shift+B`). The red square (`Shift+F5`) cancels a build or stops the
  program that was started. The **Build** menu also has Rebuild and Clean.
  * The solution configuration maps to each project's own configuration as
    Visual Studio maps it: a `.sln` file's `ProjectConfigurationPlatforms`
    (Unreal Engine's "Development Editor|Win64" builds its game project as
    "Development_Editor|x64"), a `.slnx` file's `<BuildType>`, `<Platform>`
    and `<Build>` rules, and otherwise the project's own configurations with
    the same name (`Win64` is `x64`, `Any CPU` is `AnyCPU`, a space is an
    underscore).
  * Building runs MSBuild on the startup project with that configuration and
    the `SolutionDir`, `SolutionPath`, `SolutionName`, ... properties Visual
    Studio passes, saving changed documents first. Like Visual Studio, it
    restores NuGet packages first (`-restore`) for SDK-style projects and
    projects with `PackageReference` items; other projects skip it. Its
    output streams into the **Output** panel (**View > Output**,
    `Ctrl+Alt+O`) with the errors and warnings counted. The panel has a
    scroll bar and the wheel scrolls it; it follows the end while it shows
    the end, so scrolling up keeps the view still while output streams in,
    and scrolling back to the end follows again.
  * A build that ends with errors or warnings shows them in the **Error
    List** (**View > Error List**), docked with the Output panel, like
    Visual Studio's: severity, code, description, project, file and line,
    each diagnostic once, in the order printed. It reads MSBuild's
    canonical format, which the C++ (cl, link) and C# (csc) compilers and
    MSBuild print (`a.cpp(12,5): error C2065: ...`), Clang and GCC's
    (`a.cpp:12:5: error: ...`) and CMake's `CMake Error at ...`. The
    **Errors** and **Warnings** buttons hide or show each kind. A double
    click or `Enter` opens the file at the line and column; `F8` and
    `Shift+F8` (**Build > Next Error**, **Previous Error**) step through
    them. A double click on such a line in the Output panel opens it too.
  * MSBuild is looked for when the IDE starts (the toolbar says "Finding
    MSBuild..." meanwhile): with `vswhere`, else in Visual Studio's default
    folders under Program Files and Program Files (x86) (Visual Studio 2026,
    then 2022, ...; Enterprise, Professional, Community, then Build Tools).
    The newest is used and kept in `%LOCALAPPDATA%\JooballinIDE\toolchain.ini`
    (`msbuild=<path>`), which later starts use while it exists; name another
    `MSBuild.exe` there (Visual Studio 2022's, say) to build with it. When
    none is found, each build looks again. Set `JOOBALLIN_MSBUILD` to use
    another MSBuild command instead.
  * NMake projects (`ConfigurationType` `Makefile`, which is what Unreal
    Engine generates) build without MSBuild: the IDE evaluates the project
    for the chosen configuration (the project file, the files it imports
    that exist, its `.user` file, `$(SolutionDir)`, `$(ProjectDir)`, ...
    and environment variables) and runs `NMakeBuildCommandLine`,
    `NMakeReBuildCommandLine` (without one, Clean then Build) or
    `NMakeCleanCommandLine` in the project's directory, as Visual Studio's
    makefile targets do. Start runs `LocalDebuggerCommand` or the
    `NMakeOutput` with the debugger arguments, also without MSBuild. A
    command line that refers to what only MSBuild can evaluate (a property
    from the SDK's own `.props` files, a property function) is built with
    MSBuild instead, and the Output panel says why.
  * Starting asks MSBuild what Visual Studio's Start Without Debugging would
    run: the C++ debugger command (`LocalDebuggerCommand`, by default the
    NMake output or the target, with its arguments and working directory,
    also from the `.vcxproj.user` file) or, for .NET, `StartProgram` /
    `RunCommand` / the target. Console programs get a window that stays open
    until a key is pressed.
  * **Debug** (`F5`, **Build > Start Debugging**) does the same but
    starts the program under the [RAD Debugger](https://github.com/EpicGamesExt/raddebugger)
    (`raddbg --auto_run program arguments`, in the program's working
    directory), so it runs with the debugger attached at once. raddbg is
    found next to `JooballinIDE.exe`, else on `PATH` (looked for again on each
    solution load); set `JOOBALLIN_RADDBG` to use another command. Without
    it the button and the menu item are disabled. The red square ends raddbg
    and the program.
  * While that raddbg runs it follows the editor: opening or switching to a
    file, moving the caret or scrolling makes raddbg show the same file and
    line (the caret's when it is on screen, else the line in the middle of
    the view), and `F9` (**Build > Toggle Breakpoint**) places or removes a
    breakpoint in raddbg on the caret's line (the Output panel lists each
    one sent). The IDE sends raddbg's `find_code_location` and
    `toggle_breakpoint` commands from a background thread the way
    `raddbg --ipc` does, whatever the raddbg version: v0.9.29 takes the bare
    command over TCP on `127.0.0.1:7423`, later builds take it framed (the
    IDE notices from raddbg's answer), and versions without the port (up to
    v0.9.28) get it through `raddbg --ipc` itself. A debugging session sends
    everything over one connection that stays open until it ends: raddbg
    takes no more commands from anyone once a connection to it has closed
    (so do not use `raddbg --ipc` on the raddbg the IDE drives). Only the newest location
    is sent; toggles are sent in order, and what raddbg was not ready for
    yet (it starts listening a moment after it starts) is retried for a few
    seconds. Paths containing `;` or two spaces in a row are not sent,
    because raddbg's command parser would change them.
  * The first time, the startup project is the one named like the solution
    (Unreal Engine names the game's project that way), else the first one;
    the configuration is "Development Editor" or "Debug" on x64 when there is
    one. Choices are kept in `.jooballin\<solution file name>.build` next to
    the solution.
  * `jooballin_dump --targets [--config "NAME|PLATFORM"] file.sln` prints
    what the toolbar offers: configurations, platforms, every startup project
    with the configuration it builds in, and the NMake command line or the
    MSBuild command line Build runs.
* **Terminal.** The **Terminal** panel (**View > Terminal**, ``Ctrl+` ``),
  under the documents where the Output panel opens too, runs PowerShell
  (PowerShell 7, `pwsh.exe`, when it is on `PATH`, else Windows PowerShell) in
  the solution's folder, or in the user's profile without a solution. It
  starts the first time the panel shows; a session nothing was typed into
  moves to the folder of a solution that loads later. It is a real terminal
  on Windows' pseudo console (ConPTY), so colors, PSReadLine's line editing
  and history, and full-screen programs work; it keeps 5000 lines of
  scrollback (the wheel, the scroll bar or `Shift+Page Up`/`Down`; typing
  returns to the prompt). Full-screen programs on the alternate screen (a
  pager, an editor) have no scrollback, so there the wheel sends them `Up`
  and `Down`, as in Windows Terminal. Keys go to the shell, `Ctrl` and `Alt` with letters
  included, except the IDE's `Ctrl+Shift`, `Alt+Shift` and `Ctrl+Alt`
  shortcuts, `F5`, `F9` and ``Ctrl+` ``. As in Windows Terminal, dragging
  selects (a double click selects a word), `Ctrl+C` copies a selection and
  interrupts otherwise, `Ctrl+V` or `Shift+Insert` pastes, and a right click
  copies the selection or pastes. When the shell exits, `Enter` starts a new
  session. `JOOBALLIN_TERMINAL` replaces the shell (a command line). Layouts
  saved before the terminal existed get it once.
* **Git and GitHub.** When the solution is inside a Git repository (its
  folder or a folder above it has a `.git` folder, or a `.git` file as
  linked worktrees and submodules have), the status bar shows the current
  branch at its right end, like Visual Studio, with the commits to push and
  to pull once Git has counted them. The branch and the branch lists are
  read straight from the repository's files (`HEAD`, the refs, `packed-refs`
  and `config`) on a background thread, so this needs no Git and runs no
  program; the repository is read again when a solution loads and whenever
  the IDE becomes the active application, so a branch checked out in a
  terminal shows when you come back.
  * Clicking the branch, or **Git > Switch Branch**, lists the local
    branches (the current one checked) and then the remote ones. Choosing a
    local branch runs `git switch`; choosing a remote branch switches to
    the local branch of that name, or makes one that tracks it
    (`git switch --track origin/name`), as Visual Studio does. The menu
    lists 30 branches and says how many more there are.
  * **Git > Fetch** (`git fetch --all --prune`), **Pull** (`git pull`),
    **Push** (`git push`; a branch without an upstream is published with
    `--set-upstream` to `origin`, or the first remote) and **Sync** (pull,
    then push) run Git on a background thread; the status bar says what
    runs, **Git > Cancel** ends it (or drops one still waiting), and Git's output goes to the **Output**
    panel (**Git > Git Output**). Pull, Sync and switching branches ask
    you to save the open documents first (they change files on disk). Git
    runs without a
    terminal: a merge never waits for an editor (`--no-edit`) and
    credentials come from Git's credential helper. **Git > Refresh** reads
    the repository again and counts the commits to push and pull
    (`git status`).
  * **Git > Compare with Remote** opens a panel (docked with the Output
    panel) that compares the files on disk with the current branch's
    remote branch, as last fetched: its upstream, else the branch of the
    same name on `origin` (or the first remote). On the left it lists every
    file that differs, with its status (`M`odified, `A`dded, `D`eleted,
    `R`enamed) and the lines added and removed; choosing one shows its
    diff on the right, read only, with added lines green, removed lines red
    and hunk headers highlighted (Copy, Select All and Find work in it).
    It is `git diff <remote branch>` (changes not committed yet included,
    files Git does not track not), run on the Git thread with no external
    diff or text conversion programs. **Refresh** compares again, and so
    do Fetch, Pull, Push, Sync, switching branches and `HEAD` moving while
    the panel is open; the list keeps the chosen file. A diff larger than
    4 MB (or with more than 4096 files) lists what fits and says the rest
    is not shown. `.diff` and `.patch` files open with the same colors.
  * **Git > Git Changes** (also **View > Git Changes**) opens Visual
    Studio's window of that name, docked with the Output panel: what differs
    from the last commit, staged or not. On the left it lists each file with
    its status (`M`, `A`, `D`, `R`, `!` for a conflict), whether it is
    staged (`Staged`, `Partly`, `Untracked`) and the lines added and
    removed; choosing one shows its change on the right, colored as a diff
    (`git diff HEAD`; a file Git does not track yet shows its whole text as
    added, read by the IDE). **Stage** and **Unstage** act on the chosen
    file, **Stage All** and **Unstage All** on every file. **Undo
    Changes...** asks first, then puts the chosen file back as it is in the
    last commit, staged and on disk (`git restore --source=HEAD --staged
    --worktree`); for a file Git does not track it says **Delete...** and
    deletes it (`git clean`). Type a message and press Enter (or the
    button) to commit: **Commit Staged** commits what is staged, and with
    nothing staged **Commit All** stages every change first (`git add
    --all`). Staging and committing ask you to save the open documents
    first, since Git works with the files on disk, and Undo Changes asks you
    to save the file's tab if it has unsaved edits; undone files open in
    tabs are read again. Each command lists the changes again when
    it is done, and so do saving documents (once the saves pause), coming back to the IDE and the
    Git menu's commands while the window is open. The list holds 4096
    files and 4 MB of diff text and says when more did not fit. File names
    go to Git as literal paths after `--`, so none is taken for an option
    or a pattern.
  * When a command (or another program) moves `HEAD`, the solution loads
    again, keeping the open documents and your place as Reload Solution
    does, and the open documents without unsaved changes are read again (on
    the background thread) so they show the files of the new branch.
  * **Git > Clone Repository...** (also on the File menu) clones a
    repository into a folder you name, as Visual Studio's does: enter its
    URL (`https://github.com/owner/name`, an SSH URL such as
    `git@github.com:owner/name.git`, or just `owner/name` for GitHub) and
    the path, which starts as `%USERPROFILE%\source\repos\<name>` (then
    beside the last clone) and follows the URL until you edit it. Clone
    runs `git clone --progress --recurse-submodules -- <url> <path>` on the
    Git thread: Git's messages go to the Output panel, its progress
    (`Receiving objects: 45% ...`) to the status bar, and **Git > Cancel**
    ends it (which can leave part of the repository in the folder). When
    it is done the folder opens, unless you unchecked that in the dialog.
    A private repository signs in through Git Credential Manager.
  * **Git > Create Git Repository...** puts the open solution (or folder)
    on GitHub, as Visual Studio's does. The dialog asks for the GitHub
    account (the ones signed in), the repository's name (the solution's,
    with characters GitHub does not allow turned into `-`), an optional
    description and whether it is private (checked to begin with). Create
    and Push then, on the Git thread:
    1. runs `git init` in the solution's folder when it is in no repository
       (the branch is `main`);
    2. while the branch has no commit, writes GitHub's
       `VisualStudio.gitignore` (plus `.jooballin/`, this IDE's cache) and
       Visual Studio's `.gitattributes` (unless the files are there) and
       commits every file ("Add project files.");
    3. asks GitHub for the repository (`POST /user/repos` through
       `curl.exe`, with the token Git Credential Manager keeps for the
       account: `git credential fill` hands it over and it goes to curl on
       its standard input, never on a command line);
    4. adds it as `origin` and runs `git push --set-upstream origin <branch>`.
    A repository that has commits already skips step 2 and pushes what is
    committed. One that has an `origin` remote is refused (Push publishes
    to it). If GitHub refuses (a name that exists already, say) the
    repository and its commit stay, so trying again with another name only
    asks GitHub again. Each step's output goes to the Output panel.
  * **Git > Sign In to GitHub...** runs Git Credential Manager
    (`git credential-manager github login`, which comes with Git for
    Windows): it offers the browser, a device code or a token, and keeps
    the credentials that Pull, Push and Sync then use. The Git menu shows
    the account signed in (asked once when the IDE starts, and after
    signing in or out) and **Sign Out of GitHub**.
  * Git is `git` on `PATH`; set `JOOBALLIN_GIT` to use another command.
    Without Git the branch still shows; the commands say Git was not found.
* **Installing and updates.** Every push to `main` that passes CI becomes a
  GitHub release (`v<run number>`) holding `JooballinIDE.exe` and
  `latest.txt` (its version, commit, size and SHA-256). The repository is
  private, so the first copy is downloaded from the Releases page in a
  browser signed in to GitHub; after that the IDE updates itself.
  * **Installing.** A released build running from anywhere other than
    `%LOCALAPPDATA%\Programs\JooballinIDE` offers **Install Jooballin IDE**
    on the status bar (and **Help > Install for This User**): it copies itself
    there and adds a Start menu shortcut. It is per user, so there is no
    administrator prompt.
  * **Signing in.** **Help > Sign In to GitHub for Updates...** takes a
    fine-grained personal access token limited to the repository with only
    **Contents: Read**, or, in builds made with a GitHub App's client ID
    (the repository variable `JOOBALLIN_GITHUB_CLIENT_ID`), signs in with the
    browser: the IDE shows a code to enter at github.com/login/device. The
    sign-in is kept in `%LOCALAPPDATA%\JooballinIDE\github-token.bin`,
    encrypted for the Windows user (DPAPI); **Help > Sign Out of Updates**
    deletes it. Everyone who should get updates needs read access to the
    repository and signs in as themselves.
  * **Updating.** The IDE checks on launch and then hourly (**Help > Check
    Automatically** chooses: only when asked, on launch, hourly or every
    minute; **Help > Check for Updates** checks now). A newer release is
    downloaded next to the running exe, checked against the size and SHA-256
    in `latest.txt` (a bad download is deleted and tried again later), and
    put in place of the running exe, which becomes `JooballinIDE.exe.old`.
    The status bar then says **Update ready: restart to apply**; clicking it
    asks about unsaved changes, starts the new build on the open solution
    and closes this one. If a new build fails before it draws its first
    frame, its next launch puts the previous build back and that version is
    never downloaded again.
  * Everything runs on a background thread; the network is reached through
    Windows' own `curl.exe` (Windows 10 1803 and later; set `JOOBALLIN_CURL`
    to use another command), which reads its settings, the token included,
    from a pipe, never from its command line. Builds made outside CI are
    version 0: they never update or install themselves.
* **Docking.** Every panel (documents, the Solution Explorers, Details,
  Renderer Statistics, the Output, Error List, Find Results and Terminal panels, the
  welcome page) lives in a docking layout like
  Visual Studio's: drag a tab along its bar to reorder it, or away from it to
  move the panel; guides over the group under the mouse put it into that
  group or beside it, and guides at the window's edges dock it along the
  whole window, with a preview of where it goes. Splitters resize groups. A
  tab's context menu splits documents into new vertical or horizontal
  document groups (new files open next to the active one) and auto-hides
  tool panels: they become tabs on the window's side strips and slide out
  over the layout when chosen (the pin docks them again). Dropping a tab
  where nothing docks floats the panel in a window of its own; dragging a
  tab between windows docks it anywhere in another window, and moving a
  floating window by its caption over a guide docks the whole window there.
  The layout, floating windows included, is saved in
  `%LOCALAPPDATA%\JooballinIDE\layout.txt`; **View > Reset Layout** restores
  the default.
* Menus work with the mouse and the keyboard (`Alt`, `Alt` + letter, `F10`,
  arrows, mnemonics). **View > Renderer Statistics** shows frame times,
  quads, memory and glyph cache use, and **View > Dark Mode** switches
  themes. The window keeps Windows snap layouts, resizing and moving although
  it draws its own caption, and follows each monitor's DPI. Its taskbar and
  Alt+Tab icon is the title bar's mark (the accent square with the J),
  rendered by the reference renderer at start-up at the icon sizes for the
  window's DPI.

`jooballin_dump [--kinds] [--quiet] [--profile] [--repeat N] [--threads N]
[--search-threads N] [--index] [--reindex] [--find-file TEXT]
[--find-symbol TEXT] [--find-text TEXT] [--find-refs NAME] [--targets]
[--config "NAME|PLATFORM"] file.sln` prints the same
tree to the console (Windows and Linux); it is used for testing and
benchmarking. `--reindex` does what **Rebuild Symbol Index** does (delete the
cache, index once from scratch, write the cache) and reports the time and the
CPU used by the tool and by Microsoft Defender meanwhile.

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

Windows builds compile the HLSL shaders with `fxc.exe` from the Windows SDK
(installed with the Visual Studio C++ workload); CMake finds it automatically.

Windows (Visual Studio 2026):

```
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
build\Release\JooballinIDE.exe
```

Visual Studio 2026 is the only supported Visual Studio version. Compiler
warnings are errors on every target; MSVC linker warnings are errors too. Changes must pass native MSVC builds and tests in **both Debug
and Release**, not just Linux. CI builds with Visual Studio 2026
on an explicitly matched Windows runner. See [CLAUDE.md](CLAUDE.md) for the
verification commands and contributor rules. CI's `Build verification` check
only passes after all platform jobs succeed; make it a required status check
where branch protection is available.

A build's version comes from `-DJOOBALLIN_VERSION=N` (with
`JOOBALLIN_COMMIT`, `JOOBALLIN_UPDATE_REPOSITORY` and
`JOOBALLIN_GITHUB_CLIENT_ID`); CI sets them for pushes to `main`, which its
`Release` job publishes. Without them a build is version 0 ("dev"), shown in
**Help > About** and Explorer's file details, and never replaces itself.

Linux (core library, dump tool and tests only):

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Golden images (`tests/golden/*.png`) are produced by the software reference
renderer. After an intended rendering change, regenerate them on any
platform with `JOOBALLIN_UPDATE_GOLDENS=1 ctest --test-dir build -R jooballin_render_tests`
and review the image diff. The Direct3D tests never rewrite goldens; on a
mismatch every test writes `<name>.actual.png` to the build directory, and CI
uploads those files as an artifact.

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

## Limitations

This is a viewer, not a build system: MSBuild conditions are not evaluated
(all items are shown), imported `.props`/`.targets` files are not followed
and only common properties are expanded in paths.

An opened folder's CMake files are read, not run: conditions are ignored
(a target declared in any branch is listed), `include()`d files, functions
and macros are not followed, and a target whose name refers to a variable
the IDE does not know is not listed. CMakePresets.json and
CMakeSettings.json are not read yet. A dropped folder (or one passed on the
command line without a trailing `\`) is not opened as a folder; use File >
Open Folder.

The symbol scanner is lexical: only the first branch of `#if`/`#else` is
scanned, macros are not expanded, local variables are not indexed, and
unusual code can produce a missing or extra symbol.
