#pragma once
// Standard headers and the log, shared by every file. The game's headers (RE/F4SE) are only in Main.cpp and Game.cpp,
// and Windows.h only in the files that need Windows: the two do not mix well (Windows.h macros clash with CommonLib names).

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

// What the game side offers the Windows side (Game.cpp)
namespace Game
{
	const volatile std::uint32_t* FrameCounter();  // counts the frames the game has drawn
	bool                          Paused();        // a menu that stops the game is open (ours too)
	void                          SetWindowOpen(bool a_open);  // our window: pause the game and keep its keys and mouse from it
	void*                         SwapChain();     // the game's IDXGISwapChain, once the renderer is up
	std::filesystem::path         PluginsFolder(); // Data\F4SE\Plugins
	std::filesystem::path         DataFolder();    // Data
	bool                          InGame();        // a save is loaded (not the main menu, not a loading screen)
}

// Windows calls the game side needs (Overlay.cpp)
namespace Win
{
	std::filesystem::path Documents();
}
