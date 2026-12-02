# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.

# the engine-side half of the editor, compiled with the engine's precompiled header
set(EDITOR_BRIDGE_SOURCES
	api/EditorEngineApi.h
	bridge/EditorBare.cpp
	bridge/EditorCheck.cpp
	bridge/EditorEngine.cpp
	bridge/EditorBrush.cpp
	bridge/EditorBrush.h
	bridge/EditorEngine.h
	bridge/EditorEngineBrush.cpp
	bridge/EditorEngineBuild.cpp
	bridge/EditorEngineLocal.h
	bridge/EditorEngineView.cpp
	bridge/EditorHistory.cpp
	bridge/EditorHistory.h
	bridge/EditorMain.cpp
	bridge/EditorPreview.cpp
	bridge/EditorPreview.h
	bridge/EditorTool.cpp
	bridge/EditorTool.h
	bridge/EditorView.cpp
	bridge/EditorView.h
	bridge/EditorWorld.cpp
	bridge/EditorWorld.h
	mtr/MtrSlots.h
	mtr/MtrText.h
)

# the map compilers (dmap), ported from the Doom 3 GPL release; the engine's precompiled header
set(MAP_COMPILERS_SOURCES
	compilers/MapCompiler.cpp
	compilers/MapCompiler.h
	compilers/aas/AASBuild.cpp
	compilers/aas/AASBuild_file.cpp
	compilers/aas/AASBuild_gravity.cpp
	compilers/aas/AASBuild_ledge.cpp
	compilers/aas/AASBuild_local.h
	compilers/aas/AASBuild_merge.cpp
	compilers/aas/AASCheck.cpp
	compilers/aas/AASCluster.cpp
	compilers/aas/AASCluster.h
	compilers/aas/AASReach.cpp
	compilers/aas/AASReach.h
	compilers/aas/Brush.cpp
	compilers/aas/Brush.h
	compilers/aas/BrushBSP.cpp
	compilers/aas/BrushBSP.h
	compilers/dmap/dmap.cpp
	compilers/dmap/dmap.h
	compilers/dmap/DmapArena.cpp
	compilers/dmap/DmapArena.h
	compilers/dmap/DmapCheck.cpp
	compilers/dmap/DmapPatch.cpp
	compilers/dmap/DmapPatch.h
	compilers/dmap/DmapVert.h
	compilers/dmap/facebsp.cpp
	compilers/dmap/leakfile.cpp
	compilers/dmap/map.cpp
	compilers/dmap/optimize.cpp
	compilers/dmap/output.cpp
	compilers/dmap/portals.cpp
	compilers/dmap/tritjunction.cpp
	compilers/dmap/tritools.cpp
	compilers/dmap/ubrush.cpp
	compilers/dmap/usurface.cpp
)

# the Qt half: no engine header, no precompiled header, only api/ is shared with the bridge
set(EDITOR_UI_SOURCES
	api/EditorEngineApi.h
	ui/ContentBrowser.cpp
	ui/ContentBrowser.h
	ui/EngineClient.cpp
	ui/EngineClient.h
	ui/Inspector.cpp
	ui/Inspector.h
	mtr/MtrSlots.h
	mtr/MtrText.h
	ui/MainWindow.cpp
	ui/MainWindow.h
	ui/MaterialEditor.cpp
	ui/MaterialEditor.h
	ui/MaterialMaps.cpp
	ui/MaterialMaps.h
	ui/OutputLog.cpp
	ui/OutputLog.h
	ui/OrthoView.cpp
	ui/OrthoView.h
	ui/Outliner.cpp
	ui/Outliner.h
	ui/Palette.cpp
	ui/Palette.h
	ui/ThumbnailCache.cpp
	ui/ThumbnailCache.h
	ui/UiMain.cpp
	ui/UiScript.cpp
	ui/UiScript.h
	ui/ViewportHost.cpp
	ui/ViewportHost.h
)

# the texture generator's Qt side, shared by the editor's panel and the standalone tool: Qt and texgen/, no engine header
set(TEXGEN_UI_SOURCES
	texgenui/CompareView.cpp
	texgenui/CompareView.h
	texgenui/TexGenQueue.cpp
	texgenui/TexGenQueue.h
	texgenui/TexGenSettings.cpp
	texgenui/TexGenSettings.h
	texgenui/TexGenSettingsDialog.cpp
	texgenui/TexGenSettingsDialog.h
)

# the standalone tool TexGenGui.exe: its window and its main()
set(TEXGEN_GUI_SOURCES
	texgenui/TexGenMain.cpp
	texgenui/TexGenWindow.cpp
	texgenui/TexGenWindow.h
)
