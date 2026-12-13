# Unreal asset viewer (design, not implemented)

Status: proposal for review. Nothing here is built yet.

## Goal

When the open solution is an Unreal Engine 5 game, the IDE can show the
game's assets without opening the Unreal Editor:

1. **Static meshes** (first): geometry, LODs, material sections, bounds.
2. **Skeletal meshes and animations**: skeleton, skinning, animation playback.
3. **DataAssets** (later): read-only property view, then editing.

The asset data is read by **the engine code of the engine that game is built
on**, never by our own `.uasset` parser. A small host program built against
that engine loads the asset and sends the IDE plain geometry and property
data; the IDE draws it in its own viewport with its own renderer.

Why not parse `.uasset` ourselves: each asset type has its own `Serialize()`
full of custom versions, tagged properties and bulk data, and it changes with
every engine release. Using the engine's own code means the viewer reads
exactly what that engine version reads, including the game's own classes
(a DataAsset of a game type only makes sense with the game's modules loaded).

Non-goals: cooked or paked content, editing meshes, material graph
rendering, replacing the editor's asset browser.

## How it fits the IDE

The existing architecture already has every shape this needs:

| Need | Existing pattern |
| --- | --- |
| Talk to an outside program without blocking the UI | `build.h` (one runner thread, child process in a job object, fixed ring), `debugger.h` (thread that owns an IPC connection, newest request replaces older), `jumplist.h` (helper process with a line protocol) |
| Find what the game builds and runs with | `build_eval.cpp` already evaluates Unreal's NMake projects: the `NMakeBuildCommandLine` (`Engine\Build\BatchFiles\Build.bat ... -Project=Game.uproject`) and `LocalDebuggerCommand` (`...\UnrealEditor.exe`) |
| A new view in a dock | `APP_PANEL_*` kinds in `win32_main.cpp`, document panels (`DOCK_PANEL_DOCUMENT`) |
| Drawing | `render_d3d11` (one device, offscreen surfaces exist), `render_cpu` as the reference |
| Fixed memory | arenas from `memory.h`, capacities chosen up front |

Layering of the new code:

- `base/`: named pipe and shared section primitives in `platform.h`
  (ntdll on Windows, like file I/O; POSIX stubs for tests).
- `solution/`: `.uproject` reading (JSON, already in `base/json.h`).
- `ide/unreal.*`: engine detection, the host's lifetime, the protocol and the
  `AssetHost` runner thread. Platform independent and testable on Linux with
  a fake host.
- `render/mesh*`: the mesh pass (CPU reference and Direct3D 11).
- `ui/ui_asset.*`: the viewer view (camera, LOD picker, animation timeline,
  property grid).
- `tools/unreal_host/`: the Unreal plugin source (C++ against the engine;
  not built by our CMake, see "Host").

## 1. Detecting an Unreal solution and its engine

Done on the loader thread right after a solution loads, so it costs the UI
nothing and adds no time to the "ready" measurement beyond reading one small
JSON file.

1. **Is it a UE game?** A `.uproject` next to the solution (UnrealBuildTool
   writes `Game.sln` beside `Game.uproject`), or named by `-Project=` in a
   project's NMake build command line. No `.uproject`: the feature stays off
   and the UI shows nothing of it.
2. **Which engine?** In order, first hit wins:
   1. **What the solution actually builds with.** The evaluated
      `NMakeBuildCommandLine` names `<Engine>\Build\BatchFiles\Build.bat`, and
      `LocalDebuggerCommand` names `<Engine>\Binaries\Win64\UnrealEditor.exe`.
      This is the most reliable answer because it is the engine the game is
      compiled against, and the evaluator already exists.
   2. **`EngineAssociation`** in the `.uproject`:
      - empty: a native project; the engine is the nearest parent directory
        holding `Engine/Binaries`.
      - a version (`"5.4"`): a launcher install, listed in
        `%ProgramData%\Epic\UnrealEngineLauncher\LauncherInstalled.dat` (JSON,
        `AppName` `UE_5.4` with `InstallLocation`), or in the registry at
        `HKLM\SOFTWARE\EpicGames\Unreal Engine\5.4` (`InstalledDirectory`).
      - a GUID: a source build registered under
        `HKCU\SOFTWARE\Epic Games\Unreal Engine\Builds` (value named by the
        GUID, data is the root).
      Prefer the JSON file; registry reads should go through ntdll
      (`NtOpenKey`, `NtQueryValueKey`) so they don't touch the heap.
3. **Validate**: `<Engine>/Build/Build.version` gives the exact
   major/minor/patch (shown in the UI and used for the host's cache key) and
   `<Engine>/Binaries/Win64/UnrealEditor-Cmd.exe` must exist.

Every file read here is hostile input (axiom 7): a bad `.uproject`, a missing
engine or a registry value pointing nowhere produces a diagnostic in the
viewer ("Engine 5.4 not found: install it or regenerate project files"),
never a failed solution load.

## 2. The host

The host is the engine itself, running headless:

```
UnrealEditor-Cmd.exe "<Game>.uproject" -run=JooballinAssetHost
    -pipe=\\.\pipe\jooballin-<ide pid>-<nonce> -section=<name>
    -unattended -nosplash -nullrhi -nosound -stdout
```

A commandlet named `JooballinAssetHost` lives in a small editor plugin. It
starts once, then loops: read a request from the pipe, load the asset with
the engine's normal `LoadObject`, convert it to the wire format, write the
reply. It stays up for the whole session, so the engine's start-up cost
(module load, asset registry scan, typically 10 to 60 seconds on a large
project) is paid once, in the background, and never by a request.

`-nullrhi` keeps the GPU out: geometry comes from the mesh's render data on
the CPU (static mesh `FStaticMeshLODResources` vertex and index buffers kept
CPU-accessible in the editor, or the `MeshDescription` source model).
Animations are sampled with the engine's own decompression
(`UAnimSequence::GetBonePose` or the 5.x `UE::Anim` equivalents), so every
compression codec, additive mode and retargeting rule works for free.

### Running the game's modules

The host runs the game's **Editor** target modules, so a DataAsset of a game
class loads correctly. This has three consequences:

- **The editor target must be built** (`Development Editor`). If the game's
  editor DLLs are missing or stale, the host fails to start; the viewer says
  "Build Development Editor to view assets" with a button that runs that
  build through the existing build runner.
- **The host locks the game's DLLs.** A build of the editor target would fail
  to overwrite them. The IDE owns builds, so the rule is simple: before any
  build of the editor target, the IDE ends the host (it is stateless, so
  killing it is safe) and starts it again lazily on the next request.
- **The user's own Unreal Editor may be open.** That is fine for reading.
  Editing (phase 4) must coordinate (see Risks).

### Plugin: IDE-provided or built into each project?

The code is IDE-provided either way: it ships with the IDE as source
(`tools/unreal_host/JooballinAssetHost/`, a `.uplugin` with one editor
module). The question is only where it gets built and how the engine finds
it. Options, in order of preference:

| Option | How | Pros | Cons |
| --- | --- | --- | --- |
| **A. Out-of-project build, per engine** | The IDE runs `RunUAT BuildPlugin -Plugin=<ours>.uplugin -Package=%LOCALAPPDATA%\JooballinIDE\UnrealHost\<engine version>-<hash>` once per engine, then points the engine at that folder when starting the host | Nothing in the user's repo changes; one build serves every project on that engine; works for launcher and source engines | Needs a supported way to add a plugin search path on the command line or environment (to verify, see Open questions); a rebuilt source engine needs the plugin rebuilt |
| **B. Copy into the project's `Plugins/`** | The IDE copies the plugin into `<Game>/Plugins/JooballinAssetHost` (git-ignored) and it builds with the game's editor target | Uses the most common, best supported path; always matches the game's build settings | Writes into the user's project; adds a plugin to every editor build of that game |
| **C. Copy into the engine's `Plugins/`** | Install into `<Engine>/Plugins/Marketplace` | Every project on that engine gets it | Writes into a shared install (often read-only, admin owned); bad for launcher installs |

Recommendation: **A**, falling back to **B** with the user's consent if a
given engine version has no way to add a search path. Either way the plugin
is editor-only and never ships in the game.

A prototype that needs no C++ at all is possible first: the engine's Python
plugin (`-run=pythonscript`) can load a static mesh and export it with the
engine's glTF exporter. It is too slow and too limited to ship (one process
per asset, Python plugin not always enabled, no animation sampling control),
but it proves the end-to-end experience in a day.

## 3. Protocol

**Transport.** A named pipe the IDE creates (via ntdll, like file I/O, so it
doesn't allocate) carries small framed control messages; a shared memory
section the IDE creates at start-up carries the bulk data. The host writes
the asset into the section and replies with offsets. Rationale:

- Not the host's stdout: Unreal writes its log there and interleaving would
  corrupt frames. The log still goes to the IDE's Output panel ("Unreal
  Asset Host") through the existing process output ring.
- Not a TCP port: no firewall prompt, no port collisions, and no new Winsock
  use (axiom 4 lists Winsock only for raddbg).
- A section means a 50 MB mesh never passes through a pipe or a copy on our
  side; the IDE reads it in place and uploads to the GPU from it.

Phase 1 can start with the pipe only and add the section once profiling says
the copy matters.

**Framing.** Like the newer raddbg framing: `u32 magic | u32 type | u32 id |
u32 size | payload`. Little-endian, versioned by a `HELLO` exchange that
carries the protocol version, engine version and plugin build hash.

**Messages (IDE to host):**

| Message | Payload | Reply |
| --- | --- | --- |
| `HELLO` | protocol version | `HELLO_OK` (engine version, capabilities) |
| `LIST_ASSETS` | path prefix, class filter | streamed `ASSET_ROWS` (object path, class, size on disk), from the asset registry |
| `LOAD_STATIC_MESH` | object path, max LOD count, vertex budget | `MESH` |
| `LOAD_SKELETAL_MESH` | object path, budgets | `MESH` + `SKELETON` |
| `LOAD_ANIMATION` | object path, sample rate, frame budget | `ANIMATION` |
| `LOAD_TEXTURE` | object path, max size | `IMAGE` (RGBA8, one mip) |
| `GET_PROPERTIES` | object path | `PROPERTIES` |
| `SET_PROPERTY` (phase 4) | object path, property path, value text | `PROPERTIES` or error |
| `CANCEL` | request id | none |

Requests follow axiom 2 exactly as completion and search do: the UI posts
the newest request; an `AssetHost` runner thread sends it; a newer request
cancels the one in flight (the host checks for `CANCEL` between LODs and
sections); only the newest reply is kept; closing the viewer throws work
away.

## 4. Data formats

Everything is flat structure-of-arrays with first/count ranges (axiom 3),
shaped for direct GPU upload. The host does the conversion; the IDE only
validates and copies.

**`MESH`**

- Header: bounds (box + sphere), LOD count, section count, material slot
  count, flags (has normals, tangents, colors, UV count).
- Per LOD: `first_vertex, vertex_count, first_index, index_count,
  first_section, section_count, screen_size`.
- Vertex streams, each one contiguous array for all LODs:
  positions `f32 x3`, normals and tangents packed `s8 x4`, UV0 `f16 x2`,
  colors `u8 x4` (optional).
- Indices `u32`.
- Sections: `first_index, index_count, material_slot`.
- Material slots: name (offset into a string table) and an optional base
  color texture path and constant color, enough to shade without the
  material graph.
- Skinned meshes add per-vertex bone indices `u16 x4` and weights `u8 x4`
  (the engine's 8-influence meshes are reduced to 4 by the host, with the
  weights renormalized; noted in the UI when it happens).

**`SKELETON`**: bone count, parent indices `u16`, names (string table), reference
pose (translation, rotation quaternion, scale) and inverse bind matrices.

**`ANIMATION`**: frame count, sample rate, then per frame, per bone,
local `T, R, S` (f32), sampled by the engine at the requested rate. The IDE
never decompresses or retargets anything; playback is a lookup and a lerp
(slerp for rotations) between two frames.

**`PROPERTIES`**: a flat table of rows (depth, name, type, value as text,
flags: editable, inherited from class default, array element) in the
engine's own property order. Structs and arrays are rows with depth, not
nested data, so the property grid draws only visible rows like the tree
view does.

**Validation (axiom 7).** The host is a separate program and its output is
untrusted: every offset and count is checked against the section size, every
index against its LOD's vertex count, every parent index against the bone
count, floats are checked for NaN and infinity. A reply that fails is
dropped with a diagnostic; it never reaches the GPU.

**Capacity (axiom 5).** The IDE side has fixed budgets (to be tuned; for
example 8 M vertices, 24 M indices, 1024 bones, 64 MB of animation samples).
The budgets travel with the request so the host trims instead of the IDE
refusing: when LOD0 doesn't fit, the host sends the LODs that do and the
viewer says "LOD0 has 12.4 M vertices, over the viewer's 8 M: showing LOD1".

## 5. Rendering in the IDE

The renderer draws only 2D quads today. The viewer adds a separate mesh
pass rather than bending the quad pipeline:

- **Mesh pass** (`render/mesh.h`, `render_d3d11.cpp`, a new
  `shaders/mesh.hlsl`). Each viewer owns an offscreen color + depth target
  (a fixed number of viewers, for example 4, created at start-up). The pass
  draws the mesh's sections with a simple lit shader (base color times a
  key light plus a hemisphere ambient), optional wireframe, normals and UV
  checker modes, and skins on the GPU from a bone palette. No materials
  graph, no shadows, no post processing.
- **Composition.** The viewer's target appears in the UI as a quad in the
  draw list that samples that viewer's texture: a new texture page kind next
  to `DRAW_TEXTURE_GLYPHS` and `DRAW_TEXTURE_IMAGES`. This touches the draw
  list rules, so `render_cpu.cpp` and `ui.hlsl` change together.
- **Reference renderer.** Axiom 9 says the software renderer defines every
  pixel. The mesh pass gets a CPU implementation too (top-left fill rule,
  depth test, the same shading math), used for golden tests. Exact equality
  with a GPU rasterizer is not realistic for 3D (interpolation precision
  differs per vendor), so the golden test compares with a small tolerance on
  WARP. This is a deliberate exception to call out (see Open questions).
- **GPU memory.** Vertex, index and bone buffers are created at start-up
  with fixed sizes (axiom 4). A new mesh is uploaded in slices of a few MB
  per frame from the section, smallest LOD first, so the frame stays under
  the 2 ms budget and the model appears immediately at low detail and
  sharpens, like search results streaming in.
- **When frames are drawn (axiom 6).** Only when the camera moves, the asset
  changes or an animation is playing in a visible viewer. A paused or hidden
  viewer costs nothing.
- **Camera and keys.** Match the Unreal Editor's asset editor viewport
  (axiom 10): left drag orbits, right drag looks, middle drag pans, wheel
  zooms, `F` frames the asset, `G` toggles game view. LOD is a toolbar combo,
  as in the editor.

## 6. UI

- **Unreal Assets panel.** A virtualized tree of `Content/` (and plugin
  content), drawn from the IDE's own directory scan at once, then decorated
  with asset classes and icons when the host's `LIST_ASSETS` answers. It
  works before the host is up; only opening an asset needs the host.
- **Asset viewer document.** Opening a mesh opens a document tab like a file
  (`DOCK_PANEL_DOCUMENT`): the viewport, a toolbar (LOD, view mode, show
  bones, show bounds), a details strip (vertices, triangles, sections,
  materials per LOD) and, for skeletal meshes, an animation picker and
  timeline. The tab shows the engine's state while the host starts
  ("Starting Unreal Engine 5.4 in the background...") without blocking input.
- **Go to asset from code.** A string literal like
  `TEXT("/Game/Props/SM_Chair.SM_Chair")` or a `ConstructorHelpers` path in
  the editor gets an "Open Asset" item in the editor's context menu and in
  its Quick Actions list (Alt+Enter, the IDE's existing Quick Actions key,
  which is Visual Studio's editor binding too). No key changes meaning: F12
  stays Go To Definition everywhere, including on an asset path, where it
  does what it does today. This is something the Unreal Editor can't do
  from Visual Studio.
- **Host status.** The status bar shows the host's state (off, starting,
  ready, failed) with its log one click away in the Output panel.

## 7. Phasing

| Phase | Scope | Done when |
| --- | --- | --- |
| 0. Spike | Python + glTF exporter prototype; verify plugin search path options (A vs B) on 5.3 to 5.7; measure host start-up on a large project | Decision on plugin delivery; real start-up numbers |
| 1. Static meshes | Detection, host lifecycle, pipe protocol, `MESH`, mesh pass + CPU reference, viewer tab, Content tree | Opens any uncooked static mesh of a real project; validated against hostile replies by tests with a fake host |
| 2. Skeletal + animation | `SKELETON`, `ANIMATION`, GPU skinning, timeline | Plays any animation sequence on its skeletal mesh |
| 3. DataAssets (read) | `GET_PROPERTIES`, property grid | Shows every property of a DataAsset, nested structs and arrays |
| 4. DataAssets (edit) | `SET_PROPERTY`, save through the engine, source control checkout | Edits round-trip and the Unreal Editor sees them |
| Later | Textures with materials' base color, other asset types (textures, sound waves, curves, data tables) | |

## 8. Axioms this touches

- **2. The UI thread never waits.** All host traffic is on the `AssetHost`
  thread; the UI posts and polls. GPU uploads are sliced per frame.
- **4. Memory reserved at start-up.** Adds a new process to the "starting
  processes" exception (`UnrealEditor-Cmd.exe`), which issue #36 wants to
  shrink. There is no alternative short of reimplementing the engine's
  serialization, which this design deliberately rejects. The pipe and
  section avoid adding Winsock. Viewer memory (asset arena, GPU buffers) is
  fixed and reserved at start-up; to avoid costing non-Unreal users, it
  could be reserved as address space and committed only when a UE solution
  opens (open question).
  Two more processes come with it, both started through the existing build
  runner (`build.h`) like any build, so they add no new process code:
  `Build.bat` (building the game's editor target is already an Unreal NMake
  build the IDE runs today, so it is covered by the existing build
  exception) and `RunUAT BuildPlugin` for plugin option A (new: it is a
  build, but it is a process the IDE does not start today, so it is listed
  here as an addition). Their output reaches the IDE the way every build's
  does: through the build runner's fixed 1 MiB ring into the Output panel's
  read-only document, and errors into the Error List's fixed table, so no
  heap is used on our side. The host's own log uses the same kind of ring.
- **5 and 7.** Covered by budgets in requests and full validation of
  replies.
- **9. Deterministic, reference renderer.** The mesh pass needs a tolerance
  exception for GPU vs CPU comparison.
- **10. Behave like Visual Studio.** Visual Studio has no asset viewer; the
  viewer follows the Unreal Editor's viewport controls instead.

## 9. Risks

- **Host start-up time.** Large projects can take a minute or more to boot
  an editor commandlet (asset registry, shader compiler with `-nullrhi`
  mostly skipped). Mitigation: start it in the background when a UE solution
  opens (a setting, off by default until measured), keep it running, show
  progress, and make the Content tree useful without it.
- **Memory of the host.** A headless editor takes several GB. It is a
  separate process, but it competes with the user's own editor and builds;
  the IDE can end it after a period of disuse.
- **Engine API drift.** The plugin's C++ uses engine APIs that move between
  versions (mesh render data, animation sampling). Keep it small, guard with
  `ENGINE_MAJOR_VERSION`/`ENGINE_MINOR_VERSION`, and test against each
  supported minor version. This is far smaller than a `.uasset` parser.
- **Build interference.** The host locks the game's editor DLLs; the IDE
  must stop it before building the editor target. Live Coding from the
  user's own editor is unaffected.
- **Editing with the editor open (phase 4).** Two processes writing the same
  package can lose changes. Phase 4 needs a rule: refuse to edit a package
  the running editor has loaded and dirty, or route edits to the editor
  itself (Remote Control API) when it runs.
- **Source control.** Saving a package in a Perforce workspace needs a
  checkout; the engine's source control module can do it inside the host.

## 10. Open questions

1. **Plugin search path.** Can an installed engine load a plugin from an
   outside folder given only the command line or the environment (candidates
   to verify: an additional plugin path environment variable, a plugin
   argument on the command line, `AdditionalPluginDirectories` in a
   temporary copy of the `.uproject`)? This decides option A vs B.
2. **Start the host eagerly or lazily?** Eager hides the boot time but costs
   GB of memory for users who never open an asset.
3. **Engine solutions.** Should the viewer also work for the engine's own
   `UE5.sln` (engine content only, no game)?
4. **Reference renderer tolerance.** Is a tolerance-based golden test for the
   mesh pass acceptable under axiom 9, or should the mesh pass use a fixed
   point rasterization that matches exactly?
5. **Memory for non-Unreal users.** Reserve viewer memory for everyone, or
   commit it only when a UE solution opens?
6. **Which engine versions?** Proposal: 5.3 and newer.
