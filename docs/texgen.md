# The texture generator

Upscaling textures with neural models and making PBR maps (normal, roughness, metalness, occlusion, height) for a material: the core in `texgen/`, its Qt side in `editor/texgenui/`, the editor's panels in `editor/ui/MaterialMaps` and `editor/ui/UpscaleAll`. Read it before changing any of them or `texgen/models.json`.

## Parts

- `texgen/` is the static library `TexGenCore`: no Qt, no `neo/` header, the CRT of Qt (/MD), /W4 /WX. `Image` (float pixels, TGA in and out), `Ops` (resize, normals, height, occlusion, specular to roughness and metalness), `Tiler` (tiles with an overlap, blended), `Runtime` (ONNX Runtime sessions), `Job` (one input, one operation, one output file; `Runner` runs them).
- `editor/texgenui/` is Qt and `texgen/` only, no engine header (`editorModules` checks it): the job queue on a `QThread`, the settings and the model registry, the settings dialog, the before and after view. The standalone tool will link the same files.
- `editor/ui/MaterialMaps` is the dock "Material Maps": the maps of the material open in the Material Editor, one row each. It owns the queue and the settings and runs the jobs of the other panels too.
- `editor/ui/UpscaleAll` is the dock "Upscale All": the maps of every material of the game, of its models, of the open map or of one model, in one run.
- The engine side: `neo/renderer/Image_export.cpp` (`exportImage`, `reloadImage`), the new material keys in `Material.cpp`, and in the editor API (version 17) `ExportImage`, `ImageExists`, `ReloadImage`, `ProjectFolder`, `EnumMaterialTexts`, `EnumMapMaterials`, `EnumEntityMaterials`, `EnumModelMaterials`, `SetBulkImages` and `PurgeBulkImages`.

## Runtime and models

- `tools\texgen\install-texgen.ps1` downloads ONNX Runtime with the DirectML provider and DirectML itself (NuGet, pinned versions, SHA-256 and Microsoft signatures checked) into `external\texgen-x64` (gitignored; `-DD3BFG_TEXGEN_ROOT=<dir>` points elsewhere). Without the folder `TexGenCore` builds with `RuntimeNone.cpp`: the arithmetic works, a model job says what is missing. `-DD3BFG_TEXGEN=OFF` leaves the whole thing out.
- `onnxruntime.dll` is delay-loaded and loaded by full path from `<module folder>\texgen` (`LoadRuntime`), `DirectML.dll` before it, so Windows' older DirectML is not taken. Nothing of ONNX Runtime is called before that: `ORT_API_MANUAL_INIT`. The build copies both DLLs and `models.json` into `bin/<Config>/editor/texgen`; copy that folder into the game install with the editor.
- `Ort::Env` is never destroyed: its destructor joins threads and hangs under the loader lock when the module unloads. Sessions die on the queue's thread (`JobQueue::Stop`).
- `-Models default|all|<ids>` gets the models. Their authors publish PyTorch weights, so the script makes a Python 3.12 environment (`external\texgen-x64\.venv`, torch for the CPU, spandrel) and `tools/texgen/convert_models.py` downloads the weights (SHA-256 of `models.json`), converts them to ONNX (opset 17) and writes them into `external\texgen-x64\models`. The editor looks there, in `texgen\models` beside its DLL, or in the folder of its settings.
- `texgen/models.json` is the registry: `profiles` name a model for each task (`upscale-color`, `upscale-normal`, `normal`, `roughness`, `height`), `models` describe a file each. A new model is an entry, no code. `classic` as a model is the arithmetic of `Ops`.
- A model with `exportTile` is exported with a fixed input and run with `fixedTile`. Two kinds need it: transformers (DAT2) fail on DirectML with dynamic axes, and DySample (RealPLKSR) keeps the sampling grid of the size it was traced with, so a dynamic export gives stripes and no error.
- `zeroBlue` (Normal RG0 BC1): the model reads and writes x, y, 0; the blue channel is zeroed going in and z restored coming out.
- The automatic device is the hardware adapter with the most dedicated memory (`BestAdapter`), not DirectML's device 0: on a machine with an integrated GPU the first one can be it, and a tile takes seconds instead of milliseconds. The CPU is the fallback when the GPU cannot make the session.

| Model | Task | Licence | A 256 tile on an RX 7900 XTX |
|---|---|---|---|
| PBRify Upscaler SPAN V4 | colour x4, profile fast | CC0-1.0 | 5 ms |
| PBRify RealPLKSR V3 | colour x4, profile quality | CC0-1.0 | 45 ms |
| PBRify Upscaler V4 (DAT2) | colour x4, profile maximum | CC0-1.0 | 0.14 s a 128 tile |
| Nomos2 RealPLKSR, Nomos2 HQ DAT2, TextureDAT2 | colour x4 | CC-BY-4.0 | as their architecture |
| Real-ESRGAN x4plus | colour x4, baseline | BSD-3-Clause | 60 ms |
| Normal RG0 BC1 | normal x4 | CC-BY-4.0 (OpenModelDB says CC0-1.0) | 60 ms |
| PBRify Normal V3, Roughness V2, Height | from the colour map, x1 | CC0-1.0 | 2 ms |

Neither the models nor the DLLs are in the repository. ONNX Runtime is MIT, DirectML has its own redistribution license (`LICENSE.txt` in its folder).

## What a job does to a material

```
the engine exports the input (the .bimage decoded) ──► <project>/texgen/cache/job<N>_<role>.tga
the queue's thread runs the model or the arithmetic ──► <project>/<image>.tga and <image>.texgen.json
the material's line is rewritten to the new image, applied and saved into <project>/materials
```

- The project is `fs_savepath`. Nothing of the game install changes.
- A retail texture has no source, only a compressed `.bimage` in the resources, so a result gets a new name: `<image>_up<N>` for an upscale, `<material>_gen_local`, `_gen_r`, `_gen_m`, `_gen_h`, `_gen_ao` for a created map. The game needs `fs_resourceLoadPriority 0` to take the rewritten `.mtr`.
- The export reads an image's source file when it has one (a user's TGA, a generated map) and decodes the `.bimage` only for an image without a source: the `.bimage` of a source is a lossy copy of it.
- The paths of a job are UTF-8 (`Job.h`); `Image.cpp` opens and renames files by their wide names, so a project folder outside the ANSI code page works.
- `<image>.texgen.json` remembers the material, the slot, the model, the line before (`source`, `hadLine`), the image the model read (`madeFrom`) and the size. Revert writes the line before back (or takes the line away); the files stay. An upscale of an upscaled map reads `madeFrom` again: after a change of the scale `source` is itself an upscale.
- A `.bimage` made of a loose source is stale when the source's time differs, also with the retail resources loaded (`BinaryImage.cpp`): a map generated a second time under the same name is taken. `WriteGeneratedFile` writes into `fs_savepath`.
- An image with a source and a base of whole 4x4 blocks is baked as BC7 (a diffuse, specular or other colour map, in RGB), BC5 (a normal map) or BC4 (a mask of the material's own maps, an alpha test's coverage) with bc7enc_rdo (`BlockEncoder.cpp`), `image_modernFormats 1` by default; `0` bakes id's DXT. A retail image without a source keeps its DXT `.bimage`. A 4096 BC7 map takes about 0.6 s on 15 threads, at its first load; with `r_texStreaming 1` (the default) the bake runs on the streamer's thread and the texture shows its source's average colour until it is done (not under `r_texStreamingSync 1`). Then its levels stream as any material map's (`d3d12.md`, Textures): a frame reads only those its surfaces can show, and a set upscaled x4 is held to the pool.
- `editor/mtr/MtrSlots.h` finds a slot in the text: the body line of its key (`diffusemap`, `bumpmap`, `specularmap`, `roughnessmap`, `metalnessmap`, `aomap`, `parallaxmap`) or the `map` line of a stage with that `blend`. A new line goes first in the body. `editorCheckMaterials` runs every slot of every retail material through it.
- `roughnessmap`, `metalnessmap`, `aomap` and `parallaxmap <image> [scale]` are parsed and kept by the material (`GetExtraMap`, `GetExtraImage`) and drawn by the renderer: "Material maps" in `ray-tracing.md`.
- The engine takes a new material text between two frames only. A job's end can arrive inside one (the engine pumps the Qt events), and the console runs `editorTexGen` inside one: both wait and try again.

## The panel and the console

- A row: the picture, the image, its size and origin, and Upscale, Create, Revert, Show. Upscale Checked and Create Missing do the checked rows; the Content Browser's "Texture AI" menu does the same for the selected materials.
- Create: a normal map from the colour map (laid over the old one as detail with the setting on) or from the height map (`classic`, the fast profile: a material without a height map gets none), roughness from the colour map or from the specular map (`classic`: the G-buffer's formula), metalness from the diffuse and the specular map (arithmetic only), height from the colour map or from the normal map (`classic`), occlusion from the height map; a material without one gets a height made for the occlusion alone. In a batch the occlusion waits until the same material's height job has ended, so the height is made once.
- A job's end applies what was typed in the Material Editor before it rewrites the line, as its start does: the editor then reads the new text.
- A start that fails removes the inputs it had exported; an exception in a job (out of memory for a large picture) is the job's error, not the editor's end.
- Occlusion's radius and strength are in pixels of a 1024 and a 64 wide map and scale with the map, so the picture is the same at any size.
- `editorTexGen <material> <diffuse|normal|specular|roughness|metalness|ao|height> <upscale|generate|revert>` and `editorTexGen cancel` do what the buttons do. The panel has `pending` and `lastResult` properties for the UI script; the widgets are named `texGen_<slot>_<part>`.
- The settings ("Texture AI...", `QSettings` Doom3Raymaster/TexGen): the device, the profile, a model for each task, the scale, the largest result, keeping the model loaded. A model unloads after a minute without jobs.
- A job runs inside the editor's process: a driver that falls with a model takes the editor with it. The viewport and the model share the GPU while it runs.

## Upscale All

- The dock chooses the materials (all of them; the ones of the game's models, which it keeps under `models/`; the open map's: its brushes, patches and its entities' models through their skins; or the ones of a chosen model, put there by Upscale Textures in the menu of an entity, of a brush or of a model in the Content Browser, `UpscaleAll::Choose`; a part of the name narrows each) and the maps (diffuse, normal and specular by default), and with "Create the missing" the maps a material lacks (roughness, metalness, occlusion, height: the same jobs as Create in Material Maps, made before the material's upscales, only for a material that has the maps one is made from), counts them (Scan) and runs them one after another (Start, Pause, Cancel). A map is one `MaterialMaps::RunBulk`, so its result is the same files, sidecar and Revert as a row of Material Maps; Revert All reverts the upscaled maps of the choice, and the created ones of the checked "Create the missing" maps.
- The game's materials name many textures its data does not have: 5002 of the 14777 diffuse, normal and specular maps of the retail game. The scan leaves them out and tells their number (`idEditorEngine::ImageExists`, `R_ImageHasPixels`: a dated source or a `.bimage` of the usage, else the read itself), and makes no map from one.
- The scan reads the materials' texts unparsed (`EnumMaterialTexts`): `GetMaterial` parses a material, and outside a level load that loads its images, all of the game's for a scan of all materials.
- The run does parse and apply every material. `SetBulkImages` marks the images loaded for it and `PurgeBulkImages` frees them every 16 maps, so memory stays flat; one that is drawn loads again.
- Materials share images. A result that is there with the same model and source is named without a job ("taken from another material"); one a running job makes is waited for (`Bulk::LATER`). A map as large as the largest result is skipped. With "Keep the upscaled ones" off, a map upscaled with another model or scale is made again.
- The maps of a material change the model: colour, normal, colour again. `texgen::Runner` keeps the models it loaded (four at most, the last used longest) while 3 GB of the video memory Windows grants the process are free beside them (`VideoMemory`, DXGI's budget; on the CPU 4 GB of RAM), and drops the oldest before it loads another; a load that fails is tried once more without the others. With "Keep the models in memory" off every job loads its own.
- The line under the panel's status tells the adapter the models run on: its load and its video memory as the Task Manager counts them (`texgen::GpuMonitor`, Windows' GPU performance counters, once a second while the panel is seen, on a thread of its own, `GpuSampler`), the editor's own share, and the models in memory.
- The run feeds the queue two jobs ahead, only between two frames, waits while the game plays or a build runs, and pauses when less than 2 GB are free on the project's disk: a 2048 x 2048 result is 16 MB as a TGA, and the whole game is thousands of them.
- `editorUpscaleAll <scan|start|pause|cancel|revert> [all|models|map] [part of the names]`, or `... model <entity | model file>` for one model, does what the buttons do (the console's revert asks nothing). The panel has `state`, `materials`, `maps`, `upscaled` and `lastResult` properties for the UI script; the widgets are named `upscaleAll...`.

## Checks

- `texgenTests` (ctest): TGA round trip, resize, tiles against a model that doubles every pixel (`texgen/tests/double.onnx`, written by `tools/texgen/make_test_model.py`, the same bytes every run), normals, occlusion, specular, jobs. On the CPU; without the runtime the model test says so.
- `Doom3Editor.exe +editorCheckMaterials +quit`: 0 failed. A body that starts on its brace's row (`{ renderbump ...`) moves a row down when a line is added; the check accepts that and nothing else.
- `tools\editor\run-ui-smoke.ps1`: a metalness map made and reverted, and the scans of Upscale All, without a model.
