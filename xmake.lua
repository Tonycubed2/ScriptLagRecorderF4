-- Script and DLL Lag Recorder for Fallout 4 (F4SE plugin), built with CommonLibF4 (libxse) and xmake
set_xmakever("3.0.0")
set_project("ScriptLagRecorderF4")
set_version("1.0.0")
set_languages("c++23")
set_encodings("utf-8")

add_rules("mode.releasedbg")
set_defaultmode("releasedbg")

includes("lib/commonlibf4")

target("ScriptLagRecorder", function()
    add_rules("commonlibf4.plugin", {
        name = "ScriptLagRecorder",
        author = "tonycubed2",
        description = "Records which Papyrus scripts and DLLs hold the game up"
    })
    -- the built DLL stays in this project's build folder: nothing is copied into the game
    set_values("commonlib.plugin.install", false)
    set_installdir("$(projectdir)/build/install")
    add_files("src/*.cpp")
    add_headerfiles("src/*.h")
    add_includedirs("src", "lib/imgui", "lib/imgui/backends")
    -- Dear ImGui (MIT), with its Windows and Direct3D 11 parts
    add_files("lib/imgui/imgui.cpp", "lib/imgui/imgui_draw.cpp", "lib/imgui/imgui_tables.cpp", "lib/imgui/imgui_widgets.cpp",
        "lib/imgui/backends/imgui_impl_dx11.cpp", "lib/imgui/backends/imgui_impl_win32.cpp")
    add_defines("NOMINMAX")
    add_syslinks("d3d11", "dxgi", "d3dcompiler", "user32", "psapi", "shell32", "ole32")
end)
