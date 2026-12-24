#pragma once
// Script and DLL Lag Recorder for Fallout 4: one DLL for 1.10.163 (F4SE 0.6.23), 1.10.984 (F4SE 0.7.2) and 1.11.x
// (F4SE 0.7.4+). It needs no F4SE sources or CommonLib: the parts of F4SE's API it uses are in F4SE.h, and the game's
// addresses and the few structure fields it reads are in Game.cpp, for each version.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace std::literals;

namespace Log
{
	void Open();
	void Write(int a_level, const std::string& a_text);  // 0 info, 1 warning, 2 error (Main.cpp)
}

namespace logger
{
	template <class... A>
	void info(std::format_string<A...> a_fmt, A&&... a_args) { Log::Write(0, std::format(a_fmt, std::forward<A>(a_args)...)); }
	template <class... A>
	void warn(std::format_string<A...> a_fmt, A&&... a_args) { Log::Write(1, std::format(a_fmt, std::forward<A>(a_args)...)); }
	template <class... A>
	void error(std::format_string<A...> a_fmt, A&&... a_args) { Log::Write(2, std::format(a_fmt, std::forward<A>(a_args)...)); }
}

// The game (Game.cpp)
namespace Game
{
	enum class Runtime { kUnknown, kOG, kNG, kAE };  // 1.10.163, 1.10.980/984, 1.11.x

	bool                          Init(std::uint32_t a_runtimeVersion, void* a_tasks);  // false (logged): not supported
	Runtime                       GetRuntime();
	std::string                   GameVersion();
	std::uintptr_t                Address(int a_what);   // see Game::kWhat in Game.cpp
	void*                         SwapChain();           // the game's own IDXGISwapChain (renderer window 0)
	const volatile std::uint32_t* FrameCounter();        // counts the frames drawn (Overlay's Present)
	void                          CountFrame();
	bool                          Paused();              // a menu that stops the game is open (ours too)
	void                          SetWindowOpen(bool a_open);  // pause the game and keep its keys and mouse from it
	std::filesystem::path         PluginsFolder();       // Data\F4SE\Plugins
	std::filesystem::path         DataFolder();          // Data
	std::filesystem::path         MyGames();             // Documents\My Games\Fallout4
	bool                          InGame();
	void                          SetInGame(bool a_inGame);
	bool                          AddTask(std::function<void()> a_task);  // runs on the main thread
	bool                          Console(const std::string& a_line);     // main thread
	std::uint32_t                 LightPluginFormID(const char* a_plugin, std::uint32_t a_object);  // 0: not loaded
	std::uint32_t                 FormIDOf(const void* a_form);
	bool                          Hook(std::uintptr_t a_at, const std::uint8_t* a_start, std::size_t a_len, void* a_to, void** a_original);
}
