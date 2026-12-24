// The running game, for every Fallout 4 version supported: 1.10.163 (OG), 1.10.980/984 (NG) and 1.11.x (AE).
//
// Addresses come from the Address Library for F4SE Plugins (version-<a>-<b>-<c>-0.bin next to the plugins). The ids:
// 1.10.163 and 1.10.984 from CommonLibF4 by alandtse (REL::RelocationID(OG, NG)), 1.11.x from CommonLibF4 by libxse.
// Each one was looked up in that game's file and the code there read (FalloutNV-style checks for the functions:
// PlayPipboyLoadHolotapeAnim stores the tape at +0x180 in all three; BSSpinLock::lock has the same start in all three).
// The structure fields read here are at the same offsets in both CommonLibF4 forks (1.10.163/984 and 1.11.x):
//   UI::menuMode +0x1E0, ControlMap::ignoreKeyboardMouse +0x141, TESForm::formID +0x14,
//   TESDataHandler::compiledFileCollection +0xFC0 (smallFiles BSTArray at +0x18: data +0, size +0x10),
//   TESFile::filename +0x70, TESFile::smallFileCompileIndex +0x372,
//   BSGraphics::RendererData::renderWindow[0] +0x58, RendererWindow::swapChain +0x18.

#include "Data.h"
#include "F4SE.h"

#include <ShlObj.h>

namespace
{
	enum What
	{
		kGameVM,
		kUI,
		kControlMap,
		kDataHandler,
		kSpinLockLock,
		kHolotape,
		kCompileAndRun,
		kFactories,
		kRendererData,
		kWhatCount
	};

	constexpr std::uint64_t kIds[3][kWhatCount] = {
		// GameVM*   UI*      ControlMap* DataHandler* SpinLock  Holotape  CompileAndRun Factories RendererData*
		{ 996227, 548587, 325206, 711558, 1425657, 477096, 526625, 228366, 1235449 },           // 1.10.163
		{ 2689134, 2689028, 2692014, 2688883, 2192245, 2225446, 2204287, 2689177, 2704429 },    // 1.10.980 / 984
		{ 4796420, 4796314, 4799307, 4796135, 2192245, 2225446, 2204287, 4796464, 2704429 },    // 1.11.x
	};

	Game::Runtime              g_runtime = Game::Runtime::kUnknown;
	std::uint32_t              g_version = 0;
	f4se::F4SETaskInterface*   g_tasks = nullptr;
	std::uintptr_t             g_base = 0;
	std::uintptr_t             g_addr[kWhatCount]{};
	std::atomic<std::uint32_t> g_frames{ 0 };
	std::atomic<bool>          g_inGame{ false };

	constexpr std::size_t kFormType_Script = 0x16;  // ENUM_FORM_ID::kSCPT (the same in every version)
	constexpr std::size_t kScriptText = 0x38;       // Script::text
	constexpr int         kCompiler_SystemWindow = 1;
	void*                 g_script = nullptr;
	std::string           g_text;

	class Task : public f4se::ITaskDelegate
	{
	public:
		explicit Task(std::function<void()> a_fn) : _fn(std::move(a_fn)) {}
		void Run() override
		{
			try {
				_fn();
			} catch (...) {
				logger::error("a main thread task failed");
			}
		}

	private:
		std::function<void()> _fn;
	};

	std::filesystem::path PluginDir()
	{
		HMODULE self = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&PluginDir), &self);
		wchar_t buf[MAX_PATH * 2]{};
		GetModuleFileNameW(self, buf, static_cast<DWORD>(std::size(buf)));
		return std::filesystem::path(buf).parent_path();
	}

	// the Address Library: a u64 count, then { u64 id, u64 offset } pairs sorted by id
	bool LoadOffsets(const std::uint64_t (&a_ids)[kWhatCount])
	{
		const auto name = std::format("version-{}-{}-{}-0.bin", (g_version >> 24) & 0xFF, (g_version >> 16) & 0xFF, (g_version >> 4) & 0xFFF);
		const auto path = PluginDir() / name;
		std::ifstream f(path, std::ios::binary);
		if (!f) {
			logger::error("Address Library file {} not found: install Address Library for F4SE Plugins for this game version", path.string());
			return false;
		}
		std::uint64_t count = 0;
		f.read(reinterpret_cast<char*>(&count), 8);
		if (!f || count == 0 || count > 10'000'000) {
			logger::error("{} is not an Address Library file this mod can read", path.string());
			return false;
		}
		std::vector<std::pair<std::uint64_t, std::uint64_t>> pairs(static_cast<std::size_t>(count));
		f.read(reinterpret_cast<char*>(pairs.data()), static_cast<std::streamsize>(count * 16));
		if (!f) {
			logger::error("{} is cut short", path.string());
			return false;
		}
		static const char* kNames[] = { "GameVM", "UI", "ControlMap", "TESDataHandler", "BSSpinLock::lock", "PlayPipboyLoadHolotapeAnim", "Script::CompileAndRun", "form factories", "BSGraphics::RendererData" };
		bool ok = true;
		for (int i = 0; i < kWhatCount; ++i) {
			const auto it = std::lower_bound(pairs.begin(), pairs.end(), a_ids[i], [](const auto& p, std::uint64_t id) { return p.first < id; });
			const auto offset = it != pairs.end() && it->first == a_ids[i] ? it->second : 0;
			if (!offset) {
				logger::error("{}: id {} is not in {}", kNames[i], a_ids[i], name);
				ok = false;
				continue;
			}
			g_addr[i] = g_base + offset;
		}
		logger::info("Address Library {}: {} entries, all {} addresses found: {}", name, count, static_cast<int>(kWhatCount), ok);
		return ok;
	}

	std::uintptr_t ReadRaw(std::uintptr_t a_at)
	{
		__try {
			return *reinterpret_cast<const std::uintptr_t*>(a_at);
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return 0;
		}
	}

	std::uintptr_t Read(std::uintptr_t a_at)
	{
		Diag::Probe p;
		return ReadRaw(a_at);
	}

	bool CopyNameRaw(std::uintptr_t a_at, char* a_out, std::size_t a_size)
	{
		__try {
			std::size_t n = 0;
			const auto* p = reinterpret_cast<const char*>(a_at);
			for (; p[n] && n + 1 < a_size; ++n) a_out[n] = p[n];
			a_out[n] = 0;
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			a_out[0] = 0;
			return false;
		}
	}

	bool CopyName(std::uintptr_t a_at, char* a_out, std::size_t a_size)
	{
		Diag::Probe p;
		return CopyNameRaw(a_at, a_out, a_size);
	}

	std::uint16_t ReadU16Raw(std::uintptr_t a_at)
	{
		__try {
			return *reinterpret_cast<const std::uint16_t*>(a_at);
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return 0xFFFF;
		}
	}

	std::uint16_t ReadU16(std::uintptr_t a_at)
	{
		Diag::Probe p;
		return ReadU16Raw(a_at);
	}
}

namespace Game
{
	bool Init(std::uint32_t a_runtimeVersion, void* a_tasks)
	{
		g_version = a_runtimeVersion;
		g_tasks = static_cast<f4se::F4SETaskInterface*>(a_tasks);
		g_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		int index = -1;
		if (a_runtimeVersion == f4se::kRuntime_1_10_163) {
			g_runtime = Runtime::kOG;
			index = 0;
		} else if (a_runtimeVersion >= f4se::kRuntime_1_10_980 && a_runtimeVersion < f4se::kRuntime_1_11_137) {
			g_runtime = Runtime::kNG;
			index = 1;
		} else if (a_runtimeVersion >= f4se::kRuntime_1_11_137) {
			g_runtime = Runtime::kAE;
			index = 2;
		} else {
			logger::error("Fallout 4 {} is not supported: this mod works with 1.10.163, 1.10.984 and 1.11.x", GameVersion());
			return false;
		}
		if (!g_tasks || !g_tasks->AddTask) {
			logger::error("F4SE's task interface is not available");
			return false;
		}
		return LoadOffsets(kIds[index]);
	}

	Runtime GetRuntime() { return g_runtime; }

	std::string GameVersion()
	{
		return std::format("{}.{}.{}", (g_version >> 24) & 0xFF, (g_version >> 16) & 0xFF, (g_version >> 4) & 0xFFF);
	}

	std::uintptr_t Address(int a_what) { return a_what >= 0 && a_what < kWhatCount ? g_addr[a_what] : 0; }

	// the game's own swap chain (renderer window 0), once the renderer is up
	void* SwapChain()
	{
		const auto data = g_addr[kRendererData] ? Read(g_addr[kRendererData]) : 0;
		return data ? reinterpret_cast<void*>(Read(data + 0x58 + 0x18)) : nullptr;
	}

	const volatile std::uint32_t* FrameCounter() { return reinterpret_cast<const volatile std::uint32_t*>(&g_frames); }
	void                          CountFrame() { ++g_frames; }

	bool Paused()
	{
		if (Overlay::IsOpen()) return true;
		const auto ui = g_addr[kUI] ? Read(g_addr[kUI]) : 0;
		return ui && (Read(ui + 0x1E0) & 0xFFFFFFFF) != 0;  // UI::menuMode
	}

	void SetWindowOpen(bool a_open)
	{
		AddTask([a_open]() {
			static bool paused = false;
			if (const auto controls = g_addr[kControlMap] ? Read(g_addr[kControlMap]) : 0) {
				*reinterpret_cast<bool*>(controls + 0x141) = a_open;  // ControlMap::ignoreKeyboardMouse
			}
			if (const auto ui = g_addr[kUI] ? Read(g_addr[kUI]) : 0) {
				auto& menuMode = *reinterpret_cast<std::uint32_t*>(ui + 0x1E0);  // the game's pause counter
				if (a_open && !paused) {
					++menuMode;
					paused = true;
				} else if (!a_open && paused) {
					if (menuMode > 0) --menuMode;
					paused = false;
				}
			}
		});
	}

	std::filesystem::path DataFolder() { return std::filesystem::current_path() / "Data"; }
	std::filesystem::path PluginsFolder() { return DataFolder() / "F4SE" / "Plugins"; }

	std::filesystem::path MyGames()
	{
		wchar_t docs[MAX_PATH]{};
		if (FAILED(SHGetFolderPathW(nullptr, CSIDL_MYDOCUMENTS | CSIDL_FLAG_CREATE, nullptr, SHGFP_TYPE_CURRENT, docs))) return {};
		return std::filesystem::path(docs) / L"My Games" / L"Fallout4";
	}

	bool InGame() { return g_inGame; }
	void SetInGame(bool a_inGame) { g_inGame = a_inGame; }

	bool AddTask(std::function<void()> a_task)
	{
		if (!g_tasks || !g_tasks->AddTask) return false;
		g_tasks->AddTask(new Task(std::move(a_task)));
		return true;
	}

	// as the console runs a line: a script form, compiled and run on the main thread (from ReSaverHelper for Fallout 4)
	bool Console(const std::string& a_line)
	{
		if (!g_addr[kCompileAndRun] || !g_addr[kFactories]) return false;
		try {
			if (!g_script) {
				auto* factory = reinterpret_cast<void**>(g_addr[kFactories])[kFormType_Script];
				if (!factory) return false;
				using DoCreate_t = void* (*)(void*);
				const auto doCreate = reinterpret_cast<DoCreate_t*>(*reinterpret_cast<void***>(factory))[1];
				g_script = doCreate(factory);
				if (!g_script) return false;
			}
			g_text = a_line;
			*reinterpret_cast<char**>(static_cast<std::uint8_t*>(g_script) + kScriptText) = g_text.data();
			using CompileAndRun_t = void (*)(void*, void*, int, void*);
			std::uint8_t compiler = 0;
			reinterpret_cast<CompileAndRun_t>(g_addr[kCompileAndRun])(g_script, &compiler, kCompiler_SystemWindow, nullptr);
			*reinterpret_cast<char**>(static_cast<std::uint8_t*>(g_script) + kScriptText) = nullptr;
			logger::info("console: {}", a_line);
			return true;
		} catch (...) {
			logger::error("console: '{}' failed", a_line);
			return false;
		}
	}

	std::uint32_t LightPluginFormID(const char* a_plugin, std::uint32_t a_object)
	{
		const auto dh = g_addr[kDataHandler] ? Read(g_addr[kDataHandler]) : 0;
		if (!dh) return 0;
		const auto files = Read(dh + 0xFC0 + 0x18);
		const auto count = static_cast<std::uint32_t>(Read(dh + 0xFC0 + 0x18 + 0x10) & 0xFFFFFFFF);
		for (std::uint32_t i = 0; files && i < count && i < 4096; ++i) {
			const auto file = Read(files + 8u * i);
			if (!file) continue;
			char name[MAX_PATH]{};
			CopyName(file + 0x70, name, sizeof(name));
			if (_stricmp(name, a_plugin) == 0) {
				const auto index = ReadU16(file + 0x372);
				if (index > 0xFFF) return 0;
				return 0xFE000000u | (static_cast<std::uint32_t>(index) << 12) | (a_object & 0xFFF);
			}
		}
		return 0;
	}

	std::uint32_t FormIDOf(const void* a_form)
	{
		return a_form ? static_cast<std::uint32_t>(Read(reinterpret_cast<std::uintptr_t>(a_form) + 0x14) & 0xFFFFFFFF) : 0;
	}

	// Detour: the first a_len bytes (a_start, checked) are copied into new code that jumps back after them; the
	// function's start becomes jmp [rip+0] a_to (14 bytes, so a_len must be 14 or more and hold whole instructions).
	bool Hook(std::uintptr_t a_at, const std::uint8_t* a_start, std::size_t a_len, void* a_to, void** a_original)
	{
		auto* code = reinterpret_cast<std::uint8_t*>(a_at);
		if (!a_at || a_len < 14 || std::memcmp(code, a_start, a_len) != 0) return false;
		auto* back = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
		if (!back) return false;
		std::memcpy(back, a_start, a_len);
		const std::uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
		std::memcpy(back + a_len, jmp, 6);
		const std::uintptr_t rest = a_at + a_len;
		std::memcpy(back + a_len + 6, &rest, 8);
		*a_original = back;
		DWORD old = 0;
		if (!VirtualProtect(code, a_len, PAGE_EXECUTE_READWRITE, &old)) return false;
		std::memcpy(code, jmp, 6);
		const auto to = reinterpret_cast<std::uintptr_t>(a_to);
		std::memcpy(code + 6, &to, 8);
		for (std::size_t i = 14; i < a_len; ++i) code[i] = 0xCC;
		VirtualProtect(code, a_len, old, &old);
		FlushInstructionCache(GetCurrentProcess(), code, a_len);
		return true;
	}
}
