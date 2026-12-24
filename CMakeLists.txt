cmake_minimum_required(VERSION 3.21)

# Script and DLL Lag Recorder for Fallout 4: one 64-bit DLL for 1.10.163 (F4SE 0.6.23), 1.10.984 (F4SE 0.7.2) and
# 1.11.x (F4SE 0.7.4+). It needs no F4SE sources, CommonLib or vcpkg packages: build with Visual Studio 2022 (x64).
project(ScriptLagRecorderF4 VERSION 2.0.0 LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(FATAL_ERROR "Fallout 4 is 64-bit: configure with -A x64 (cmake --preset vs2022-x64)")
endif()
if("${PROJECT_SOURCE_DIR}" STREQUAL "${PROJECT_BINARY_DIR}")
	message(FATAL_ERROR "in-source builds are not allowed")
endif()

# static C runtime (players need no Visual C++ redistributable)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(IMGUI lib/imgui)
add_library(ScriptLagRecorder SHARED
	src/Common.h src/Data.h src/F4SE.h src/DllTime.h src/Lang.h src/StackSampler.h
	src/Main.cpp src/Game.cpp src/DllTime.cpp src/StackSampler.cpp src/ModNames.cpp src/Report.cpp src/Lang.cpp src/Page.cpp src/Overlay.cpp src/Diag.cpp
	${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
	${IMGUI}/backends/imgui_impl_dx11.cpp ${IMGUI}/backends/imgui_impl_win32.cpp)
target_include_directories(ScriptLagRecorder PRIVATE src ${IMGUI} ${IMGUI}/backends)
target_compile_features(ScriptLagRecorder PRIVATE cxx_std_23)
target_compile_options(ScriptLagRecorder PRIVATE /EHsc /MP /utf-8 /permissive- /Zc:preprocessor $<$<CONFIG:Release>:/Zi>)
target_compile_definitions(ScriptLagRecorder PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_link_options(ScriptLagRecorder PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
target_link_libraries(ScriptLagRecorder PRIVATE d3d11 dxgi d3dcompiler psapi shell32 ole32 user32 imm32 dwmapi)
set_target_properties(ScriptLagRecorder PROPERTIES OUTPUT_NAME "ScriptLagRecorder")
