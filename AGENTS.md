# AGENTS.md

Guidance for AI coding agents (Claude Code, Codex, etc.) in this repository. `CLAUDE.md` is a symlink to this file. Read `AGENTS_LOCAL.md` in the repository root as well: it holds local, machine-specific instructions and is not committed (git-ignored).

DOOM 3 BFG Edition (id Tech 4, GPL) ported to a CMake build on modern Windows. Only 64-bit MSVC (x64) builds are supported. You need VS2022 or its Build Tools, the Windows 10 SDK, and XAudio2 2.9 (Windows 10+). The legacy DirectX SDK is not used.

The project is often open in a separate git worktree. What git does not track is then missing there and lives in the main checkout: `AGENTS_LOCAL.md`, the game installs `testing_1/` … `testing_5/`, `external/` (the Direct3D 12 SDK, FFmpeg, Qt), `research/`, and the submodules of `third_party/` until they are initialized. `git worktree list` names the main checkout first (`git rev-parse --path-format=absolute --git-common-dir` gives its `.git`): read `AGENTS_LOCAL.md` from there, and point the build and the game at its folders (`-DD3BFG_D3D12_SDK_ROOT=<main>/external/d3d12-x64`, `-DD3BFG_FFMPEG_ROOT=<main>/external/ffmpeg-x64`, `+set fs_basepath <main>/testing_1`) instead of copying them.

This file holds what applies to every change. Before you change one of these areas, read its document:
- `docs/d3d12.md`: the Direct3D 12 backend, its render programs, caches, descriptors, render graph, cvars, `d3d12Tests` and the visual gate.
- `docs/hdr.md`: the HDR scene, its colours, the resolve, eye adaptation, bloom, local exposure and the output to an HDR display.
- `docs/ray-tracing.md`: the ray traced passes (R14-R20): G-buffer, GPU scene, acceleration structures, traced shadows and their history, indirect light, reflections, debug views.
- `docs/editor.md`: the editor's modules, hosting, document, previews, material editor, Play in Editor, brushes, and the map and AAS compilers.
- `docs/texgen.md`: the texture generator (`texgen/`, `editor/texgenui/`): ONNX Runtime and the models, upscaling and PBR maps for a material, the panels (Material Maps, Upscale All), the checks.

Keep them current: a change of what they describe changes their text in the same commit.

## Shell

- Run commands in Bash (Git Bash) by default. Use PowerShell only where Bash can't do the job: Windows cmdlets and the repository's own `.ps1` tools (`tools\vdemo\*.ps1`, `tools\d3d12\install-d3d12-sdk.ps1`, ...).
- Git Bash rewrites arguments that look like paths: a `<ref>:<path>` such as `origin/master:.github/workflows/ci.yml` needs `MSYS_NO_PATHCONV=1`.

## Build

```
cmake --preset vs2022-x64            # configure (VS 2022 generator, x64)
cmake --build --preset release       # also: debug, retail
```

- The build needs CMake 3.30 or newer (NRD's own `CMakeLists.txt` asks for it).
- zlib is a git submodule in `third_party/zlib` (upstream madler/zlib at a release tag), compiled into the `external` target from its `.c` files. After cloning run `git submodule update --init`, or configure stops with that hint.
- NVIDIA NRD 4.18.0, the denoiser of the ray traced passes, is a submodule in `third_party/NRD`, with the MathLib (v11) and ShaderMake it pins in `third_party/MathLib` and `third_party/ShaderMake`.
  - `third_party/CMakeLists.txt` points NRD's FetchContent at those submodules, so the configure needs no network. It builds NRD as a static library whose DXIL ShaderMake compiles with the `dxc.exe` of `external\d3d12-x64`.
  - `D3BFG_NRD` (ON when the submodule is there) links it into the exe and the tests and defines `USE_NRD`; `-DD3BFG_NRD=OFF` builds without it.
  - NRD is under the NVIDIA RTX SDKs License, not the GPL: an exe built with it can't be passed on as GPL software (README.txt).
  - The configure copies `NRD.hlsli` and its generated `NRDConfig.hlsli` into `base/shaders/include/nrd/` (gitignored), from where the render programs include them at run time.
- The output is `build\vs2022-x64\bin\<Config>\Doom3BFG.exe`. The generated `.sln` in `build\vs2022-x64` can also be opened in Visual Studio.
- For Ninja, run these from an "x64 Native Tools Command Prompt for VS 2022": `cmake --preset ninja-x64`, then `cmake --build --preset ninja-release` (or `ninja-debug`, `ninja-retail`).
- `Retail` is `Release` plus `ID_RETAIL`.
- The language is **C++23**. The root `CMakeLists.txt` sets `CMAKE_CXX_STANDARD 23` and pins `/std:c++23preview` (CMake would otherwise pick `/std:c++latest`), plus `/Zc:__cplusplus`. You need MSVC 19.43 (VS 2022 17.13) or newer.
- C++20 and later imply the `/permissive-` conformance mode. That means:
  - string literals are `const char[]`;
  - two-phase name lookup is enforced;
  - `requires` is a keyword;
  - `==` has reversed candidates, so comparison operators need `const` parameters.
- `doomclassic` and `timidity` keep `/Zc:strictStrings-`, because the 1993 C code passes literals as `char *` everywhere.
- The Direct3D 12 backend needs DXC, the Agility SDK and WARP: `tools\d3d12\install-d3d12-sdk.ps1` downloads them at pinned versions (SHA-256 and Microsoft signatures checked) into `external\d3d12-x64` (gitignored; `-DD3BFG_D3D12_SDK_ROOT=<dir>` points elsewhere), and the configure stops without them. The build copies `dxcompiler.dll` and `dxil.dll` next to the exe and `D3D12Core.dll` and `d3d12SDKLayers.dll` into `D3D12\` beside it: copy both into the game install with the exe (`run-vdemos.ps1` does). `d3d10warp.dll` (WARP with feature level 12_2) goes only next to `d3d12Tests.exe`: its license allows testing, not shipping it.
- AMD's FidelityFX SDK v2.4.0, the FFX API headers and AMD's signed DLLs of FSR, is a shallow submodule in `third_party/FidelityFX-SDK` (322 MB checked out, nothing else to download).
  - `D3BFG_FSR` (ON when the submodule is there) defines `USE_FSR` and copies `amd_fidelityfx_loader_dx12.dll` and `amd_fidelityfx_upscaler_dx12.dll` from its `Kits/FidelityFX/signedbin` next to `Doom3BFG.exe` and `d3d12Tests.exe`; `-DD3BFG_FSR=OFF` builds without FSR.
  - Copy both DLLs into the game install with the exe (`run-vdemos.ps1` does). They need the VC++ 2015-2022 runtime; without them FSR is not offered.
  - They are under AMD's license, not the GPL (README.txt).
- Build all three configs after language-level changes. `Debug` and `Retail` compile code that `Release` doesn't (`assert` bodies, `#ifndef ID_RETAIL`).
- Engine code builds at /W4. `-DD3BFG_WARNINGS_AS_ERRORS=ON` adds /WX.
- The Bink videos play through FFmpeg (optional). `tools\ffmpeg\build-ffmpeg-x64.cmd` builds a minimal 64-bit LGPL FFmpeg 7.1 into `external\ffmpeg-x64` (gitignored; needs MSYS2 in `C:\msys64` with `pacman -S make diffutils`), then re-run the configure. CMake finds it there (`-DD3BFG_FFMPEG_ROOT=<dir>` to point elsewhere), defines `USE_FFMPEG` and copies `avformat-61.dll`, `avcodec-61.dll` and `avutil-59.dll` next to the exe. Copy them into the game install with the exe. Without FFmpeg, or without the DLLs at runtime (they are delay-loaded), the videos stay black.

## Tests

`idlibTests` is a console exe (`neo/tests/`) that links the idLib objects plus engine stubs (`idlib_test_stubs.cpp`: NULL `common`/`cvarSystem`/`fileSystem`, a stub `idSys` for the threads, and `Sys_Milliseconds` etc.). It covers math, MatX, LCP solvers, trace-model mass properties, SIMD-vs-generic joint routines, the global `operator new`/`delete` and the job lists (`JobList_*`, on the job threads of the machine: many small jobs, sync points, submit and wait repeated, the waiting thread running jobs).

```
cmake --build --preset release --target idlibTests
ctest --preset release                                      # or: ctest --test-dir build/vs2022-x64 -C Release
build/vs2022-x64/bin/Release/idlibTests.exe LCP_Symmetric   # one test (substring filter), or "all"
build/vs2022-x64/bin/Release/idlibTests.exe all noftz       # run without FTZ/DAZ
```

- Run the tests in `Release`. Some tests feed out-of-range inputs on purpose. In `Debug`, those trip `assert`, and `AssertFailed` calls `common->Warning` on the NULL stub `common`, so the test crashes.
- The runner enables FTZ/DAZ by default, like the engine, and `noftz` turns that off.
- Set `IDLIB_TESTS_VERBOSE=1` to print every failed check. By default each test prints its first 20.
- `lcp_generic.cpp` recompiles `Lcp.cpp` under renamed classes (`idLCP_*_Generic`) with the SSE macros undefined, so the solvers can be compared. Right now both copies are the same code (see SIMD below).
- `ctest` also runs `renderApiLeaks` (`tools/check-render-api-leaks.ps1`): it fails when any file uses an OpenGL name (the OpenGL backend is removed), or a file outside `neo/renderer/D3D12/` and `neo/tests/d3d12_*` a Direct3D 12, DXGI or DXC name. `precompiled.h` includes no API header, so their types don't compile there either. GL's conventions keep their names (`GLS_*`, `GLMatrix`, `GLClipToD3D`).
- `ctest` also runs `d3d12Tests` (see Direct3D 12 below).
- `ctest` also runs `editorModules` (`tools/check-editor-modules.ps1`): it fails when a file of `editor/ui/` includes an engine or bridge header, one of `editor/bridge/` a Qt header, or one of `editor/api/` and `editor/mtr/` either. `renderApiLeaks` scans `editor/` as well.
- There is no other test suite. Game code is checked by running the game and the visual demos (below).
- Collision queries have a reference: `testTraces <n> [seed]` asks the clip world n pseudo-random queries of every kind (point, translation, rotation, contents, contacts, `TraceBounds`, clip models touching bounds) and prints a hash of the answers. `python tools/gametest/run_traces.py --out <dir> [--game-dir <install>]` runs the demos `base/vdemos/_tt*.vdemo` without frames and compares the hashes with `tools/gametest/traces-expected.txt`; every tic asks twice and the two hashes must be the same.
  - Run it after a change of `neo/cm` or of `idClip`. `--update` rewrites the expected hashes: only when the answers are meant to change, with the reason in the commit.
  - Render models are not asked (`CONTENTS_RENDERMODEL`). The feature of a polygon contact is the index of the polygon within its collision model.
  - `testTraces <n> [seed] [threads]` with threads > 1 then asks the same queries in a query phase on that many threads of its own (not jobs), twice: split among them, and all of them on every thread. Every answer must equal the one of the game thread byte for byte; the last line is `testTraces: threads 4: split PASS, all PASS`, the one before has the wall times and how deep the stack of a thread went. Each demo asks so at its last tic, and `run_traces.py` fails a demo without that line or with a FAIL in it.
  - Every `testTraces` then asks the queries that `idClip::RunQueries` has a kind for through it (point, translation, rotation, contents, contacts; the others as before), as jobs and on the calling thread, and compares with the first pass byte for byte: `testTraces: batch: jobs PASS, inline PASS; jobs 4.9 ms, inline 27.6 ms` (the time inside `RunQueries`). `run_traces.py` fails a `testTraces` without that line or with a FAIL in it.
  - The demos: `_tt1_physics` … `_tt4_gallery` are frame demos with `testTraces` added; `_tt5_ragdolls` is the scene of the batches, 56 commandos and imps killed in the air above the cpuboss arena (56 ragdolls of 11 bodies: up to 627 contact queries a tic in 57 batches), then four barrels among them.
  - `python tools/gametest/run_gametests.py --out <dir> [--repeat 10] [--game-dir <install>] [--build-dir build/vs2022-x64/bin/Debug --timeout-scale 6]` repeats `run_traces.py` (a race shows only now and then), waits while another game runs and stops at the first failure. Run it after a change of what the queries share, in Release and in Debug: the asserts of the query phase only exist in Debug, and `run_traces.py` fails on an `ASSERTION FAILED` of `neo/cm` or `neo/d3xp/physics` in the log.
- Savegames are checked in the game, not in ctest (they need the game data): `python tools/gametest/run_saves.py --out <dir> [--game-dir <install>]` runs the pairs `base/vdemos/_sg*.vdemo` and reports these checks per scene.
  - Save twice: `testSaveGame` writes the stream two times in a row; they must be the same, or a field is not written the same way twice (uninitialized memory, an address).
  - Round trip: a demo with `saveload <tic>` and `set g_saveGameCheckDump <name>` saves, loads that save and saves again before the first tic (`sgtest/<name>_before`, `<name>_after`).
  - Later saves and frames: that demo must give the saves of two tics after the load and of a late tic (`dumpSaveGame <name>`), and the frames from the tic after the load, of the same demo without the load. Frames pass with up to 0.05 % of pixels over 16 levels (`--frame-share`).
  - The pairs include `_sg_setup`: `r_hdr 0 r_antiAliasing 0 r_rayTracing 0`, so a frame has no history, and `g_decals 0 g_smoke 0`, because a save holds neither decals nor smoke. In the tic of the load the view weapon has no earlier pose to blend from, so that tic's frames are not compared.
  - A difference is named by object, by the class whose `Save` wrote it and by the source line of the `Write` call. `python tools/gametest/show_save_fields.py` prints the fields of one object from two streams side by side. The streams that are compared name objects by entity or thread number, strings by a hash and render handles by used or not, so they cannot be loaded.
  - `tools/gametest/saves-allowed.txt` lists the fields whose differences are accepted, by the text of the `Write` call (`<File.cpp>: <source line>`, `[class]` to narrow), each with its reason. A new entry needs a reason that is not "it differs".

## Format

The new C++ code is formatted with clang-format (`.clang-format`): `python tools/format/format.py` formats in place, `--check` only reports, `--list` prints the files it covers.

- A file is covered when it is tracked and starts with this project's three-line licence header. id's code, the vendored libraries, the submodules and the generated `neo/renderer/BlueNoise.h` are never formatted: don't reformat them by hand either.
- clang-format must be the version pinned in `tools/format/requirements.txt` (`pip install -r tools/format/requirements.txt`): another version formats differently, and the script refuses it.
- Run it before a commit that touches covered files. HLSL, Python, PowerShell and CMake files are not formatted.
- A commit that only reformats goes into `.git-blame-ignore-revs`.

## CI

GitHub Actions, in `.github/`:

- `workflows/ci.yml` runs on every push to a branch and on pull requests from forks: `format` (the check above) and `build`, which builds `release`, `debug` and `retail` and runs `ctest --preset release` after the Release build.
- `workflows/release.yml` runs on a tag `v*`: it builds Release, runs the tests, packs the archives with `tools\package-release.ps1` and publishes them in the tag's GitHub release. Started by hand (`workflow_dispatch`), or by a pull request that changes `release.yml`, `actions/build` or `tools/package-release.ps1`, it only keeps the archives as an artifact of the run.
- `actions/build` is the shared part: it caches `external\d3d12-x64`, `external\qt-x64` and `external\ffmpeg-x64` by the hash of their install scripts, installs what is missing, configures and builds one preset. Qt and FFmpeg are part of every CI build.
- The runner has no GPU and no game data: the `Gpu_*` tests skip themselves there (the WARP ones run), and the visual demos, the editor checks and `dmapCheck` stay local.
- `tools\package-release.ps1 -Version <name>` takes only the files it lists from the build folder (never the tests or `d3d10warp.dll`) and stops when one is missing; `-AllowIncomplete` packs a local build without FFmpeg, FSR or Qt.

## Architecture

**Single executable.** `neo/CMakeLists.txt` builds `idLib`, `external` (zlib, jpeg, etc.), `Game-d3xp` and `engine` (everything else but `WinMain`) as CMake **OBJECT** libraries and links them straight into `Doom3BFG.exe` with `d3bfg_link_engine`; the exe's own source is `sys/win32/win_entry.cpp`, a `WinMain` that calls `Sys_GameMain`. Static libraries would let the linker drop translation units that hold only self-registering globals (`idCVar`, `idTypeInfo`/`CLASS_DECLARATION`, `idEventDef`, `idCommandLink`), which would silently remove cvars, entity classes and commands. `doomclassic` and `timidity` (classic DOOM 1/2) are ordinary static libs. `amplitude` is a separate tool exe.

**Source lists are explicit.** New `.cpp`/`.h` files must be added to `neo/sources.cmake` (`IDLIB_SOURCES`, `EXTERNAL_SOURCES`, `GAME_D3XP_SOURCES`, `ENGINE_SOURCES`, `DOOMEXE_SOURCES`, `AMPLITUDE_SOURCES`) or `doomclassic/sources.cmake`. Engine files use the precompiled header `neo/idlib/precompiled.h`.

**Layout of `neo/`:**
- `idlib/`: the base library (math, containers, strings, the `idSIMD` processor, the parallel job system).
- `framework/`: common, cvars, the console, the file system, and the main frame loop (`common_frame.cpp`).
- `renderer/`: the frontend, the backend interface `RenderBackend.h` (its contract is the comment at its top) and its one backend, `D3D12/` (below). The OpenGL backend is removed; `git show d647250:neo/renderer/OpenGL/<file>` has its last state.
- `d3xp/`: game logic (entities, AI, physics, scripts), compiled into the same exe rather than as a game DLL.
- `cm/`: the collision model.
- `aas/`: bot/AI navigation.
- `sound/`: XAudio2.
- `swf/`: the Flash-based UI.
- `ui/`: legacy GUIs.
- `sys/win32/`: the platform layer (the window in `win_window.cpp`, the WGL context in `win_glimp.cpp`, input, the wndproc, the sampling profiler `win_profiler.cpp`).

**Threading and frame loop.**
- With `com_smp 1` (the default), `idGameThread` (`framework/Common_local.h`) runs game logic and the renderer frontend, while the main thread runs the render backend for the previous frame.
- Game tics are fixed-rate at `com_engineHz` (default 60). The frame loop runs a catch-up of several tics per frame when it falls behind, so one slow tic snowballs into visible hitches.
- Parallel work goes through `idParallelJobList` (`idlib/ParallelJobList.h`): jobs with no dependencies between them but the list's sync points, submitted and waited for by one thread.
  - Job threads: `jobs_numThreads`, by default (-1) the physical cores less two, at least one (6 on 8 cores with 16 logical ones). The two are the cores of the threads that are busy whatever the jobs do: the main one with the render back end, and the game thread, which runs jobs itself while it waits. A thread on every logical core less two (14) made both the front end and the back end slower than 6 did. A list of fewer jobs gets as many threads. A thread per logical core runs (at most 32), asleep until a list is given to it: for the cvar and for `JOBLIST_PARALLELISM_MAX_CORES`.
  - `Wait()` runs jobs of the list it waits for on the waiting thread, and of no other list: a wait must not grow by work nobody asked that thread for. When no job is left to take it yields until the other threads have ended theirs. A list submitted to wait for another list (`Submit( waitForJobList )`) is not touched before that one is done.
  - So a job runs on any thread, the game thread and the main one among them. `idParallelJobList::InJob()` is true inside every job function, wherever it runs: code under it does nothing that belongs to one thread (the asserts of `neo/cm` and `idClip` hold it), and an engine error there only throws.
  - The lists: `JOBLIST_RENDERER_FRONTEND` (`tr.frontEndJobList`, the game thread), `JOBLIST_RENDERER_BACKEND` (the recorder's, the main thread) and `JOBLIST_GAME` (`common->GameJobList()`, for the game thread to fill, submit and wait for: the batches of `idClip::RunQueries`, below).
- `common->Printf` from non-main threads is queued and flushed by the main thread.
- An engine error inside a job (`idParallelJobList::InJob()`) only throws its message; the thread that waits for the list makes a fatal error of it (`... (in a job)`) once the list is done. Unwinding a job thread would end the process without a word.
- A collision query (`neo/cm`) keeps its working state in a `cmQueryContext_t` of the calling thread: the trace work, the trace model of `SetupTrmModel`, the visit marks per model and the trace statistics. Loading and freeing models, and the debug tools (`DrawModel`, `DebugOutput`, `TrmFromModel`), still belong to one thread.
  - A map has as many collision models as it needs. The handle of a model is its index in the list of models: 0 the world, then in the order loaded. The list starts at 256 slots and doubles when it is full (`AssureModelSlot`); `CM_MAX_MODELS` (4 million) only stops a runaway load.
  - The list moves when it grows, so it grows only where a model is loaded anyway: on the game thread, outside a query phase (asserted). A query reads it and never writes it.
  - The trace model of a thread has the handle `TRACE_MODEL_HANDLE`, the one no model can get (`CM_MAX_MODELS`), and marks of its own in the context. The marks of the models are a table by handle that a thread grows itself, to the size of the list, when a query asks a handle beyond it: one compare a query, a growth per doubling of the list.
- A query of `idClip` (`d3xp/physics/Clip.h`) does the same with a `clipQueryContext_t` (`idClip::QueryContext()`): the touch marks by the index of the clip model, the lists of `MAX_GENTITIES` elements (`idTouchList<type>`: `idClipModelList`, `idEntityList`; taken and given back as a stack) and the counters of `g_showCollisionTraces`. A touched trace model goes to the collision model manager as a trace model, not through `SetupTrmModel`. Still for the game thread only: making, linking and freeing clip models, and a trace against a render model (`TraceRenderModel` asks the render world).
  - No array of `MAX_GENTITIES` elements goes on the stack (one of pointers is 512 KB): game code declares an `idTouchList` (`idClipModelList clipModels;`, `idEntityList entityList;`, `idTouchList<afTouch_t> touchList;`), which takes a block from the context of the calling thread and gives it back when it leaves the scope. A thread keeps its blocks, so nothing is allocated once it went as deep as it goes; a function that holds a list may call another that takes one. Elements wider than a pointer (up to three) come from blocks of their own. Debug asserts that the list given back is the one taken last.
- The game runs on the main thread (loading, console commands, `com_smp 0`) or on `idGameThread`, never on both at once: `idLib::IsGameThread()` is true on both. Between `idClip::BeginQueryPhase()` and `EndQueryPhase()` (game thread, no nesting) the clip world and the collision models are only read and any thread may ask.
  - Debug asserts hold it, Release pays nothing: a query of another thread outside a phase; in a phase every write of a clip model (make, free, load, link, unlink, move, its setters), of the trace model cache and of the collision models (`LoadMap`, `FreeMap`, a `LoadModel` that loads, the growth of their list).
  - What a query says on another thread (`ClipMessage` in `Clip.cpp`) is kept in the context of its thread; `EndQueryPhase` prints it on the game thread, by context (numbered by the first query of their threads) and then in the order raised, and raises the first error. After an error such a query goes on as a point trace; nothing may use its answer.
  - The prints of `neo/cm` queries (`invalid model handle`, `huge translation`) go through `common->Printf`, which queues them: not lost, in no fixed order.
  - `idClip::RunQueries( queries, results )` asks a batch of queries that do not depend on each other (`clipQuery_t`: a translation, rotation, contents or contacts against the world); `results[i]` is the answer of `queries[i]`, whatever thread ran it.
    - With `g_parallelQueries 1` (the default) a batch of `g_parallelQueriesMin` (32) or more runs in a query phase of its own as jobs of `common->GameJobList()`, at least 4 queries a job, and the game thread runs jobs while it waits. A smaller batch, `g_parallelQueries 0`, and a batch asked inside a job or inside a phase run on the calling thread. Both ways call `idClip::RunQuery` per query, so the answers are the same.
    - Why 32: jobs pay from 12 to 32 queries on, by what a query costs and how busy the machine is (`testTraces` batches of every size, job threads awake and asleep); 32 was the least size at which they won every time. The 11 contacts of a ragdoll as jobs took as long as on the game thread with 56 ragdolls at once and 18 % longer when few were active (`03_physics`).
    - What a query points to (`mdl`, `passEntity`, `contacts`, `skipModels`) is read by the jobs and stays as it is until the call returns. No translation or rotation of a batch may ask for render models (`CONTENTS_RENDERMODEL`): it asserts, and the batch runs on the calling thread.
    - `skipModels` are clip models that one query takes as disabled. A caller that used to enable and disable clip models between its queries (a write, not allowed in a phase) enables them all and gives each query its own list.
    - An error of a query in a job is kept like that of any other thread and raised by `EndQueryPhase`; one that a job throws (`common->Error` in `neo/cm`) becomes the fatal error of the job list, and the phase is closed before it leaves `RunQueries`.
    - Its user is `idPhysics_AF::EvaluateContacts`: the contacts of the bodies of an articulated figure are one batch, then merged body by body in the old order. Nothing but `SetupCollisionForBody` wrote between those queries, and it only enables and disables the figure's own bodies: now the skip list of each query. The bodies are left as the last query's setup left them, which later queries of the tic see.
    - `g_showCollisionTraces 1` also prints the batches of the tic: how many ran as jobs and on the game thread, their queries and the largest.
  - The limit: MSVC has no ThreadSanitizer, so nothing finds a data race as such. What guards the queries is `testTraces` on threads (`run_gametests.py`, Tests above), which only sees a race that changes an answer in that run, and the asserts of the query phase in Debug. State shared by queries that neither of them reaches is found by reading the code.
- Stacks: the exe is linked with `/STACK:16777216`, a reserve alone. The main thread has 16 MB, and a thread of `idSysThread` the reserve it asks for (`STACK_SIZE_PARAM_IS_A_RESERVATION`): the game thread 16 MB, a job thread 1 MB, the others 256 KB. Pages are committed as they are touched.
  - Never give that option a commit size: it becomes the least stack of every thread of the exe, whatever the thread asks for (`/STACK:16777216,16777216` gave each one 16 MB, committed).
  - How deep the demos go, Release (Debug): the front end's jobs 20 KB (27 KB), a query of `testTraces` 22 KB (32 KB), the game thread 141 KB (155 KB), the savegame thread 35 KB (37 KB), the threads of a save file 2 KB. A thread made without `idSysThread` (`std::jthread`) gets the 16 MB reserve.
- A failed `assert` on a thread other than the main one is printed through the queue of `common->Printf` (`WARNING: ASSERTION FAILED! ...` in the log): `common->Warning` drops whatever is not said on the main thread, so a `gameLocal.Warning` of the game thread is lost with `com_smp 1`.

**Entities.** `MAX_GENTITIES` is 65 536 (`GENTITYNUM_BITS` 16, `d3xp/Game_local.h`): the world is slot 65534, "none" is 65535, and a single player map spawns into the slots 8 … 65533, the first free one first.
- An entity handle (`idEntityPtr`, the spawn id of the network code) is 32 bits without a sign: the slot below, the generation of the slot above (`EntityHandle`). `spawnIds[]` holds the generation of the entity in a slot, 1 … 65535, the next one each time the slot is taken; 0 is a free slot, and the null handle. `spawnGenerations[]` keeps the last generation of a slot while it is free.
  - Accepted: the handle of a removed entity finds another entity after exactly 65 535 reuses of its slot. `spawnCount` only counts the spawns and limits nothing.
- `num_entities` is the highest used slot below the world's plus one, kept by every spawn and removal.
- A save holds the slots that were ever used (slot, entity, generation, last generation), not the table; `num_entities` and the first free slots are found again from it.
  - The version of a save is `BUILD_NUMBER` (`framework/BuildVersion.h`), kept in its `game.details`; nothing in the stream itself tells its layout. Raise it whenever the layout of the stream changes (1402: this entity table and the handles). A save of another version is marked "wrong version" in the menus, and `loadGame` leaves it with `WARNING: Savegame not loaded: it was written by build ...`.
- The events that wait (`idEvent`, `d3xp/gamesys/Event.cpp`) have no limit: they come from blocks of 4096, made when none is free; a block never moves and stays until the game shuts down.
  - Events are served and saved in the order of their queues (by time, then as posted), never by address or by which event of which block was taken.
  - `MAX_EVENTSPERFRAME` (1 048 576: 16 for every slot of the entity table) only catches an event that posts itself again without a delay. `MAX_EVENT_DEFS` (4096) is the number of event definitions (`idEventDef`), another thing.
- Multiplayer is not run in this fork; its code is kept consistent by reading. Replicated entities stay below `ENTITYNUM_FIRST_NON_REPLICATED` (3838): a snapshot numbers its objects in 16 bits and holds 4096 of them, so the world (slot 65534) has a snapshot object of its own (`SNAP_WORLD`). Entity numbers on the wire are `GENTITYNUM_BITS` wide, a generation 16 bits.

**SIMD paths are disabled.** `neo/idlib/sys/sys_defines.h` doesn't define `ID_WIN_X86_SSE*_INTRIN`, so idLib's `#ifdef ID_WIN_X86_SSE*_INTRIN` branches (LCP, MatX, etc.) compile to their generic C++ fallbacks. The shipped game used SSE, so these generic paths are barely tested and have hidden real bugs. For example, a wrong unrolled loop in `DotProduct_SIMD` in `idlib/math/Lcp.cpp` produced NaN ragdolls, and NaN bounds then made every collision query test the whole world. `idSIMD_SSE` in `Simd_SSE.cpp` still uses intrinsics unconditionally.

**Physics notes.**
- `idPhysics_AF` (`d3xp/physics/Physics_AF.cpp`) builds row-padded `idMatX` systems with `MATX_ALLOCA`, whose padding is uninitialized, and solves them with `idLCP`.
- `idLCP::Solve` leaves the matrix columns permuted, so callers must not reuse the matrix.
- `af_checkInvalid 1` (the default) reports the first solver stage that produced a non-finite AF state.
- `idPhysics::GetBounds`, `GetAbsBounds`, `GetLinearVelocity` and `GetAngularVelocity` return by value: no getter of a physics object hands out a function static that the next call overwrites.

**Decl patches and effects.**
- `patch <type> <name> { ... }` in any decl file puts its body before the closing brace of that decl when it is parsed, in file order (`idDeclManagerLocal::AppendPatches`): an entityDef's key overrides (no "already defined" warning), a particle or a material gets stages and keywords appended. A body that starts with `replace` takes the place of the decl's own instead: for a retail particle that maps name, which no entityDef key can redirect. A patched decl never loads its binary (`.bprt`). Retail decl text is id's, not GPL: patch it, never copy it into the repo.
- `com_enhancedEffects` (`CVAR_INIT`, 1) applies the patches of `base/def`, `base/particles` and `base/materials`, and in resource builds a particle parsed from text gets real bounds. 0 is the retail game.

## Direct3D 12

`neo/renderer/RenderBackend.h` is the backend's contract (the comment at its top); `docs/d3d12.md`, `docs/hdr.md` and `docs/ray-tracing.md` hold the detail.

- The only renderer is Direct3D 12 (`neo/renderer/D3D12/`, made by `R_CreateRenderBackend`). It needs a DX12 Ultimate GPU (feature level 12_2, shader model 6.6, resource binding tier 3); on another one Init fails and names what the GPU has.
- Windows' `d3d12.dll` and `dxgi.dll` are loaded at Init only from System32, never linked and never from the exe's folder; the DLLs that ship with the exe (FFmpeg, DXC's `dxcompiler.dll` and `dxil.dll`) load only from its folder. The runtime is the Agility SDK's `D3D12\D3D12Core.dll` when it is newer than the system's.
- Ask the device through `D3D12_CheckFeature`: the Agility debug layer warns at every plain `CheckFeatureSupport` (#989).
- The render programs are HLSL 2021 in `base/shaders`, compiled by DXC at run time: `<name>` is `shaders/<name>.hlsl` with `VSMain` (`vs_6_6`) and `PSMain` (`ps_6_6`), `<name>_skinned` the same file with `SKINNED=1`. The backend's own passes are `shaders/internal/*.hlsl` (compute stages `CSMain`, `cs_6_6`). The programs are the table `renderer/RenderProgTable.cpp`. Copy `base/shaders` into the game install with the exe.
- A stage's parms are the `float4` members of its cbuffer (b0 VS, b1 PS) named like `renderParm_t`, in that order; b3 the bindless slots of `include/bindless.hlsli`, b4 only in programs that trace. Everything is read through `ResourceDescriptorHeap`/`SamplerDescriptorHeap`: a `register( t# )`, `s#` or `u#` binding is refused. Only NRD's own compiled DXIL binds registers, under root signatures of its own (`d3d12_Nrd.h`).
- Ports of id's programs are one to one: the same math in the same order, with GL's conventions (`include/common.hlsli`). `Hlsl_ProgramInterfaces` holds every program to `neo/tests/d3d12_golden/renderProgInfo.txt` (a wanted change of an interface is a change of its line); `Hlsl_SourcesCompile` allows no DXC warning.
- Shaders compile on worker threads: code there must not call `va` (shared buffers) or `fileSystem`.
- Caches: the DXIL in `fs_savepath/base/shaders/cache`, the PSOs in `fs_savepath/base/renderprogs/dxbc`. Delete both folders for a cold start; a stale or broken file is rebuilt on its own.
- A descriptor slot that a submitted command list may read is never written again: a replaced resource gets a new slot, the old one goes through the graveyard.
- The HDR scene (`r_hdr 1`) and ray tracing (`r_rayTracing 1`, Settings > System > Ray Tracing) are on by default. TAA (`r_antiAliasing 1`) is on by default too and reads the G-buffer, which it draws with `r_rayTracing 0` as well: `r_rayTracing 0 r_antiAliasing 0` gives the frames of before without shadows (the stencil shadows are gone), `r_hdr 0` the LDR frames, which the OpenGL reference holds. AMD FSR (`r_fsr`, with `USE_FSR`) is off by default; on, it takes TAA's place. Their passes read no cvar: shared code hands them their settings (`R_DefaultPostProcessSettings`, `R_DefaultRayTracingSettings`).
- Frames repeat byte for byte from run to run (under AMD FSR 4 not quite: `docs/d3d12.md`). GPU results are read once their fence has passed (`WaitedFence()`), never by polling. The scripts that write data (`tools/rt/*.py`: maps, textures, the blue noise) give the same bytes on every run: change the script, never its output.
- A WRL `ComPtr`'s `&` releases what it holds: take its address with `std::addressof`.
- `r_debugContext` (read at Init): 1 the debug layer (`d3d12 debug: ...` lines in the log), 2 plus GPU-based validation (give the demo scripts `-TimeoutScale 6`), 3 plus DRED. `r_d3d12Stats 1` prints draws, PSOs, uploads, submits and GPU ms once a second.
- `d3d12Tests` (`neo/tests/d3d12_tests.cpp`, in ctest) runs the backend's parts without a window, on WARP with the debug layer; the `Gpu_` twins of the `Warp_` tests run on the GPU. `build/vs2022-x64/bin/Release/d3d12Tests.exe <filter>...` runs the tests whose names contain any of the filters, in the table's order, `all` every test (one process: a test runs after those before it, as in ctest).
- The visual gate is `tools\vdemo\compare-apis.ps1 -Stage <name> -Demos <list> [-Gbv] [-Hdr] [-Warmup <demo>] [-ExtraArgs <cvars>] [-Baseline <run>]`. Two runs, with and without the debug layer, must give byte-identical frames and no layer message; `analyze.py` then holds the frames to `tools/vdemo/bars-d3d12.json`. Without `-Hdr` the runs get `r_hdr 0` and the baseline is `research/vdemo/gl-ref`, the last OpenGL run, which cannot be made again: keep it. Read `docs/d3d12.md` before you run it or judge a failure: some demos need flags of their own, and it lists the known noise (`window: client`, `profile save failed`). The runs get `r_d3d12UncompressedTargets 1`: compressed textures the GPU writes make two runs on AMD differ now and then.
- Direct3D 12 has to look no worse than OpenGL, not the same: driver filtering differences, compiler last-bit noise and thin edge lines are fine. Judge a bar miss by eye on the heat maps and contact sheets that `analyze.py` writes.
- Names stay in their folder: Direct3D 12, DXGI and DXC names only in `neo/renderer/D3D12/` and `neo/tests/d3d12_*`, OpenGL names nowhere (`renderApiLeaks`). Shared code calls `renderBackend` only.

## Editor

`docs/editor.md` holds the detail.

- `editor/` is the level and material editor: `Doom3Editor.exe` (the game's engine objects plus `editor/bridge/`) loads the Qt 6 interface `editor/Doom3EditorUI.dll` (`editor/ui/`). Sources are listed in `editor/sources.cmake`. Qt is not in the repo: `tools\qt\install-qt.ps1` downloads a kit, then re-run the configure; without it only `--bare` works. Copy the `editor` folder into the game install with the exe.
- The two halves share only `editor/api/EditorEngineApi.h`: pure interfaces, plain data and `const char *`, no ownership across it. No Qt code may share a module with the engine (its `operator new`, the `Str.h` macros, the static CRT), so `editor/ui/` includes no `neo/` header and `editor/bridge/` no Qt header (`editorModules`).
- The engine is embedded through `idEngineHost` (`neo/framework/EngineHost.h`); `engineHost` is `nullptr` in the game, so every branch on it is dead there. The editor runs with `com_smp 0`: between two frames the bridge may change the world, the decls and the render world.
- Every action of the viewport and the menus has a console command (`editorSelect`, `editorSetKey`, `editorCreateBrush`, `editorBuild`, ...), so edits can be tested without a mouse. Scripted input proves no real input, though: check a new mouse feature once with the real mouse, with the editor in front.
- What the editor writes (maps, `.proc`, `.cm`, AAS files, materials, generated files) goes into `fs_savepath`, never into the game install. The game needs `fs_resourceLoadPriority 0` to load it.
- After a change they cover, these must report 0 failed: `Doom3Editor.exe +editorCheckMaps +quit`, `Doom3Editor.exe +editorCheckMaterials +quit`, `Doom3BFG.exe +set fs_resourceLoadPriority 0 +dmapCheck +quit` (about 11 minutes) and `tools\editor\run-ui-smoke.ps1`. `aasCheck` has one known miss (`game/erebus6.aas96`).
- A change of the map or AAS compiler must not change its output: compile `editor/box2` and a few retail maps (`dmapCheck <map> keep`) before and after and compare the bytes.

## Code conventions that bite

- **Write modern C++, standard C++23.** New and changed code uses the current language: `nullptr`, `constexpr`, `auto`, range-for, lambdas, `enum class`, `std::unique_ptr`/move semantics, `override`, `[[nodiscard]]`, `std::span`/`std::string_view`, and so on. Don't add things deprecated or removed since C++17:
  - `register`;
  - `std::auto_ptr`;
  - arithmetic or comparisons between different enums, or between an enum and a float;
  - `==` on arrays;
  - literals into `char *`.
- The existing code is C++03-era id style. Modernize what you touch, and keep it compiling in all three configs.
- **Breaking changes are fine.** There is no public API: the engine, the game code and the tools build into executables from this repo, with no mods or outside callers to stay compatible with. Change interfaces (`idGame`, `idRenderWorld`, `idCommon`, ...) and update every caller. Rewrite or refactor bad code instead of working around it. Only the retail game data (maps, defs, scripts, GUIs) has to keep loading.
- **Comments: at most 3 lines, compact and to the point.** A comment says what the code can't: why, a constraint, a trap. Don't repeat the code or state the obvious. Exceptions: diagrams and architecture documentation.
- `idlib/Str.h` macro-redirects the CRT string compares. `strcmp` silently becomes `idStr::Cmp`, while `_stricmp`, `strcasecmp`, `strnicmp`, `_memicmp` and similar become undefined `use_idStr_*` tokens and fail to compile. Call `idStr::Cmp`, `idStr::Icmp` or `idStr::Icmpn` directly.
- Source files use CRLF line endings. Keep them CRLF when editing with scripts, because `sed -i` and heredoc appends introduce LF.
- `idlib/Heap.cpp` replaces every global `operator new`/`delete` form (sized, nothrow, `std::align_val_t`) once, out of line, plus the tagged `new ( TAG_X ) T`. All of them, `Mem_Alloc` and `Mem_ClearedAlloc` use `_aligned_malloc`, so that memory must never reach the CRT's `free()`, and `malloc` memory must never reach `delete` or `Mem_Free`. Don't define `operator new`/`delete` inline anywhere (C4595). `new` throws `std::bad_alloc` and never returns NULL.
- `renderEntity_t`, `renderLight_t` and `renderView_t` are zeroed with `memset`, never `= {}`: `idVec3` and `idMat3` have empty constructors of their own, so `= {}` leaves them unset (a light with a garbage `lightCenter` lights nothing).
- Settings live in cvars (`idCVar` globals with flags such as `CVAR_ARCHIVE` or `CVAR_SYSTEM`). Externs for game cvars go in `d3xp/gamesys/SysCvar.h`.

## Running and diagnosing

- Game data is not in the repo. You need a retail DOOM 3 BFG install, and the built exe is copied into it. `testing_1/` … `testing_5/` are gitignored local installs. `testing_1/Doom3BFG_perf.bat` launches with logging and the perf cvars below.
- The repo's `base/` holds `default.cfg`, `shaders/` (the HLSL of Direct3D 12), the visual demos `vdemos/` and our own test maps `maps/rt/` with their materials (`materials/rt_lab.mtr`, `materials/rt_aalab.mtr`, `materials/rt_pbrlab.mtr`, `materials/rt_foglab.mtr`) and textures (`textures/rt/`). `materials/hdr.mtr` has the patterns of the HDR calibration screen; the deploy and the release copy it. The decls of `def/`, `particles/` and `materials/` (decl patches, above) go into the game install with the exe (`run-vdemos.ps1` copies them).
- `tools/rt/make_gallery.py`, `make_lightlab.py`, `make_aalab.py`, `make_pbrlab.py`, `make_lightgrid.py`, `make_foglab.py`, `make_camlab.py`, `make_entlab.py` and `make_lab_textures.py` write those maps, materials and textures, the same bytes on every run: change the script, never its output. `rt/gallery` (demo 20) is built of retail materials; `rt/lightlab` (demos 27-30: shadows, bounce, emissive, glossy) of materials whose albedo, specular and emission are known numbers, in closed rooms that share no wall; `rt/aalab` (demos 31-32: thin bars and grates, ridged mirror floors, glowing specks in the dark, things that move) the same way, with a few retail assets in its motion room; `rt/lightgrid` (demo 35) one hall under 248 small lights and 64 pillars, for what the lights cost; `rt/foglab` (demo 36) fogs with free sides and blend lights of each blend; `rt/camlab` (demo `_xh_rt_camera`) a monitor and the camera it shows in two rooms that share no portal. `rt/entlab_4k` (demo 46) one hall of 3800 entities, a regular grid of each kind: 1400 static models, 800 brush pillars, 300 movers, 400 moveables, a pen of 300 monsters (no AAS file: they stand) and 600 lights; it is what the game held with 4096 entity slots, the measure of what many entities cost. A diffuse map is read as YCoCg: a flat colour is `textures/rt/white.tga` times a stage colour, never `_white` (a little yellow there) or `_black` (blue).
  - `make_entlab.py` takes the number of entities and their mix (`--total`, `--mix`, or a kind outright: `--static 6000 --brush 0`), and `--name`/`--out` for a variant: `python tools/rt/make_entlab.py --name entlab_20k --total 20000` writes the hall of 20 000 (6 MB, not in the repo) beside the other maps. The entity table holds them (65 534 slots; it was 4094, a map of 4077 entities at most), collision models and waiting events have no fixed limit (a hall of 5200 brush entities compiles, loads and saves; 6000 timers that fire in one frame run), and a hall of 6000 with few lights loads and runs. What stops the large ones today is the renderer: every light of an area makes an interaction with every entity of it (1900 lights and 2100 models: 4 million, 288 MB, a load of 150 s), and a light draws at most 1024 surfaces (`MAX_INTERACTIONS_PER_LIGHT`; the rest go unlit, Debug asserts each frame).
- Visual demos are scripted scenes on the retail maps (`base/vdemos/*.vdemo`), stepped by a virtual 240 fps clock, so their frames repeat exactly from run to run. They are for regression checks:
  - `tools\vdemo\run-vdemos.ps1 -OutDir <dir> [-Demos 01_camera,...]` deploys the Release exe and the demos to `testing_1`, runs them and collects the frames;
  - `tools/vdemo/analyze.py <run> --baseline <run>` compares two runs (SSIM, repeats, pops);
  - in the game, `vdemo <name>|all [quit]` runs them, `vdemo_capture 0` skips saving the frames and `vdemo_realtime 1` plays them at real speed for watching (`testing_1/vdemo_<name>.bat` and `vdemo_all.bat` start them that way).
- A model that is not found is never written to `generated/`: with `fs_resourceLoadPriority 0` its loose stub would hide the real binary of a resource file from then on. A "Model ... defaulted" for a retail model means such stubs (about 1.4 KB each) lie in `base/generated` of the install: delete them. Generated models go to `fs_savepath`. A stub also changes the game: 03_physics spawns `moveable_cartonbox1`, whose `tbox1.ase` the retail data lacks, and a stub `tbox1.bcmodel` gives it another collision, so the scene drifts from tic 155. An exe of an older commit writes such stubs again.
- With `+set logFile 1`, the console log is written to `%USERPROFILE%\Saved Games\id Software\DOOM 3 BFG\base\qconsole.log`. The log survives a game crash.
- `logFile 2` also calls `FlushFileBuffers` after every print. That costs milliseconds per line, so it skews perf measurements. Use it only when Windows itself crashes or hangs.
- The console (`framework/Console.cpp`) is drawn in screen pixels with a fixed-pitch system font (`con_font`, `con_fontSize` in pixels of a 1080 lines high screen) that `renderer/MonoFont.cpp` rasterizes for the screen's height. Its list completes commands, cvars and arguments as you type: Tab takes the grey suggestion, the arrows walk the list, Esc puts it away. `conInput "<text and {keys}>"` opens the console and types into it (`+conInput "r_sh{down}{tab}"`), so a script can drive it; `screenshot` closes the console, so capture the window instead. `keyInput <key> ...` presses and releases keys by their `bind` names for whatever has the keyboard (`keyInput DOWNARROW ENTER` in a `.cfg` with `wait` between the lines drives the menus; no input goes through Windows, so the window need not be in front). Console text is UTF-8 (the font atlas has ASCII, Latin-1 and Cyrillic; the game window is a Unicode one, `SE_CHAR` carries a code point). Opening the console switches the keyboard to an English layout and closing it gives the old one back (`con_englishLayout`). The command line arrives in the ANSI code page, so text outside it goes into a UTF-8 `.cfg` that `+exec` runs.
- Useful diagnostics:
  - `com_showFPS 1`: the perf overlay. `com_showFPSScale` sets its size.
  - `com_speeds 1`.
  - `g_frametime 1` and `g_timeEntities <ms>`: per-entity think timing.
  - `r_showPrimitives 1`.
  - `r_pix 1`: GPU and CPU ms per render pass (the `renderLog.OpenMainBlock( MRB_* )` blocks), printed about once a second from GPU timestamps read back a few frames late, so nothing stalls, with the draws and indexes of each pass per frame (those of the passes inside it included). It also adds the top 3 GPU passes to `com_showFPS`. `r_pix 2` wraps the passes and render log blocks in debug groups (PIX events) for PIX, RenderDoc, Radeon GPU Profiler and Nsight, and `r_pix 3` does both. `r_pix 4` (a bit, so `5` with the passes) prints the GPU ms of every render graph pass by name, NRD's dispatches as `nrd <denoiser>: <pass>` with each denoiser's sum; its stamps cost GPU time (0.1-1.0 ms at 1440p), so time the frame without it.
  - `cm_traceStats 1|2`: per-second collision query cost by model, and with 2 also the slowest queries.
  - `sys_profile 1` together with `sys_profileTop`, and the commands `profileStart`, `profileStop` and `profileReport`: the game-thread stack sampling profiler. It resolves symbols via dbghelp, which needs the PDB next to the exe.
  - `testVideo <video/file.bik>` (cheat) plays a video over the 3D view; `exportVideo <video/file.bik>` writes its frames as TGA files to `fs_savepath`. The startup log says whether the FFmpeg DLLs were found ("Bink videos: FFmpeg ...").

## Not included (from README.txt)

- Steam integration, Bink video and the stencil shadows have been removed: shadows are traced, and `r_rayTracing 0` draws lights without them.
- These third-party pieces are under their own licenses: jpeg-6 (`neo/renderer/jpeg-6`), zlib (`third_party/zlib`, a submodule), Base64 (`neo/idlib/Base64.cpp`), the optional NRD (`third_party/NRD`, NVIDIA RTX SDKs License) with MathLib and ShaderMake (MIT, submodules), and the optional FidelityFX SDK (`third_party/FidelityFX-SDK`, a submodule: the FFX API headers MIT, AMD's DLLs binary only, no reverse engineering).
