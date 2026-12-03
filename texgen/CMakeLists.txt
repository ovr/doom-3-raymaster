# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.

# TexGenCore: the texture generator without a user interface: pictures, tiles, the maps that are
# arithmetic, and the models through ONNX Runtime. No Qt and no engine header; the CRT DLL, as
# the Qt modules that link it.

# tools/texgen/install-texgen.ps1 puts ONNX Runtime and DirectML here. They are Microsoft's, under
# the MIT licence and DirectML's own, and no part of the repository: without them the generator
# is built with its arithmetic only.
set(D3BFG_TEXGEN_ROOT "${CMAKE_SOURCE_DIR}/external/texgen-x64" CACHE PATH
	"ONNX Runtime and DirectML for the texture generator (tools/texgen/install-texgen.ps1)")
set(_texgen_files
	onnxruntime/include/onnxruntime_cxx_api.h
	onnxruntime/lib/x64/onnxruntime.lib
	onnxruntime/bin/x64/onnxruntime.dll
	directml/bin/x64/DirectML.dll
)
set(_texgen_default ON)
foreach(_file ${_texgen_files})
	if(NOT EXISTS "${D3BFG_TEXGEN_ROOT}/${_file}")
		set(_texgen_default OFF)
	endif()
endforeach()
option(D3BFG_TEXGEN "Run the texture generator's models with ONNX Runtime and DirectML (external/texgen-x64)" ${_texgen_default})
if(D3BFG_TEXGEN)
	foreach(_file ${_texgen_files})
		if(NOT EXISTS "${D3BFG_TEXGEN_ROOT}/${_file}")
			message(FATAL_ERROR "${D3BFG_TEXGEN_ROOT}/${_file} is missing: run tools/texgen/install-texgen.ps1 (or configure with -DD3BFG_TEXGEN=OFF)")
		endif()
	endforeach()
	message(STATUS "Texture generator: models on (${D3BFG_TEXGEN_ROOT})")
else()
	message(STATUS "Texture generator: models off (run tools/texgen/install-texgen.ps1 and configure again)")
endif()

set(TEXGEN_SOURCES
	Adapters.cpp
	Image.cpp
	Image.h
	Job.cpp
	Job.h
	Ops.cpp
	Ops.h
	Runtime.h
	Tiler.cpp
	Tiler.h
)
if(D3BFG_TEXGEN)
	list(APPEND TEXGEN_SOURCES Runtime.cpp)
else()
	list(APPEND TEXGEN_SOURCES RuntimeNone.cpp)
endif()

set(TEXGEN_CRT "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

add_library(TexGenCore STATIC ${TEXGEN_SOURCES})
d3bfg_configure_target(TexGenCore WARNING_LEVEL 4)
target_compile_options(TexGenCore PRIVATE /WX)
# its users write #include "texgen/Job.h"
target_include_directories(TexGenCore INTERFACE "${CMAKE_SOURCE_DIR}")
target_link_libraries(TexGenCore INTERFACE dxgi pdh)
set_target_properties(TexGenCore PROPERTIES MSVC_RUNTIME_LIBRARY "${TEXGEN_CRT}" FOLDER "texgen")
if(D3BFG_TEXGEN)
	target_compile_definitions(TexGenCore INTERFACE TEXGEN_MODELS)
	target_include_directories(TexGenCore SYSTEM PRIVATE "${D3BFG_TEXGEN_ROOT}/onnxruntime/include")
	# delay-loaded: a module that links the generator starts without the two DLLs, LoadRuntime loads them by path
	target_link_libraries(TexGenCore INTERFACE "${D3BFG_TEXGEN_ROOT}/onnxruntime/lib/x64/onnxruntime.lib" delayimp)
	target_link_options(TexGenCore INTERFACE "/DELAYLOAD:onnxruntime.dll")
endif()

# the runtime's DLLs into <the module's folder>/texgen, the folder LoadRuntime is given
function(d3bfg_copy_texgen_runtime tgt)
	if(D3BFG_TEXGEN)
		add_custom_command(TARGET ${tgt} POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${tgt}>/texgen"
			COMMAND ${CMAKE_COMMAND} -E copy_if_different
				"${D3BFG_TEXGEN_ROOT}/onnxruntime/bin/x64/onnxruntime.dll"
				"${D3BFG_TEXGEN_ROOT}/directml/bin/x64/DirectML.dll"
				"$<TARGET_FILE_DIR:${tgt}>/texgen"
			VERBATIM
		)
	endif()
endfunction()

# texgenTests: the pictures, the tiles against a model that doubles every pixel, the arithmetic maps; on the CPU
#   bin/<config>/texgenTests.exe [filter]
add_executable(texgenTests tests/texgen_tests.cpp)
d3bfg_configure_target(texgenTests WARNING_LEVEL 4)
target_compile_options(texgenTests PRIVATE /WX)
target_compile_definitions(texgenTests PRIVATE TEXGEN_TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(texgenTests PRIVATE TexGenCore)
target_link_options(texgenTests PRIVATE /DEBUG)
set_target_properties(texgenTests PROPERTIES MSVC_RUNTIME_LIBRARY "${TEXGEN_CRT}" FOLDER "tests")
d3bfg_copy_texgen_runtime(texgenTests)
add_test(NAME texgenTests COMMAND texgenTests)
