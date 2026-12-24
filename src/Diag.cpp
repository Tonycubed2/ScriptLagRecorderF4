// Logging that helps find a problem from one ScriptLagRecorder.log, without asking the player for anything else:
//
// - Setup: Windows, the game's exe, this DLL, the graphics DLLs in the game folder (dxgi.dll, d3d11.dll, ENB, ReShade)
//   and every F4SE plugin with its file version.
// - Steps: what the mod was doing last ("Step: ..."). Each line is written to the disk at once, so after a crash the
//   last step is the last line.
// - Faults: a crash (access violation and the like) anywhere in the game is written down with the module and offset it
//   happened at, which thread, the last step, and the places in this DLL found on that thread's stack. The mod's own
//   careful reads of game memory (which are allowed to fail) are not written down.

#include "Data.h"

#include <psapi.h>
#include <winternl.h>

#pragma comment(lib, "version.lib")

namespace
{
	thread_local int    t_probe = 0;
	char                g_step[200] = "loading";
	DWORD               g_mainThread = 0;
	std::atomic<int>    g_faults{ 0 };
	HMODULE             g_self = nullptr;
	std::uintptr_t      g_selfLo = 0, g_selfHi = 0;
	std::atomic<bool>   g_hadAFault{ false };

	std::string Narrow(const std::wstring& a_text)
	{
		if (a_text.empty()) return {};
		const int n = WideCharToMultiByte(CP_UTF8, 0, a_text.c_str(), static_cast<int>(a_text.size()), nullptr, 0, nullptr, nullptr);
		std::string out(n, '\0');
		WideCharToMultiByte(CP_UTF8, 0, a_text.c_str(), static_cast<int>(a_text.size()), out.data(), n, nullptr, nullptr);
		return out;
	}

	std::string FileVersion(const std::wstring& a_path)
	{
		DWORD      unused = 0;
		const auto size = GetFileVersionInfoSizeW(a_path.c_str(), &unused);
		if (!size) return "no version";
		std::vector<std::uint8_t> data(size);
		if (!GetFileVersionInfoW(a_path.c_str(), 0, size, data.data())) return "no version";
		VS_FIXEDFILEINFO* info = nullptr;
		UINT              len = 0;
		if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return "no version";
		return std::format("{}.{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS),
			LOWORD(info->dwFileVersionLS));
	}

	std::string FileStamp(const std::filesystem::path& a_path)
	{
		std::error_code ec;
		const auto      size = std::filesystem::file_size(a_path, ec);
		return ec ? "?" : std::format("{} bytes", size);
	}

	std::string ModuleAndOffset(std::uintptr_t a_at)
	{
		HMODULE module = nullptr;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_at), &module) || !module)
			return std::format("{:X} (in no module)", a_at);
		wchar_t name[MAX_PATH]{};
		GetModuleFileNameW(module, name, MAX_PATH - 1);
		return std::format("{}+{:X}", Narrow(std::filesystem::path(name).filename().wstring()), a_at - reinterpret_cast<std::uintptr_t>(module));
	}

	const char* CodeName(DWORD a_code)
	{
		switch (a_code) {
		case EXCEPTION_ACCESS_VIOLATION:      return "access violation";
		case EXCEPTION_ILLEGAL_INSTRUCTION:   return "illegal instruction";
		case EXCEPTION_PRIV_INSTRUCTION:      return "privileged instruction";
		case EXCEPTION_INT_DIVIDE_BY_ZERO:    return "divide by zero";
		case EXCEPTION_STACK_OVERFLOW:        return "stack overflow";
		case EXCEPTION_IN_PAGE_ERROR:         return "in-page error";
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds";
		case 0xC0000374:                      return "heap corruption";
		default:                              return nullptr;
		}
	}

	LONG CALLBACK OnFault(EXCEPTION_POINTERS* a_info)
	{
		if (!a_info || !a_info->ExceptionRecord || !a_info->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
		const auto* rec = a_info->ExceptionRecord;
		const char* what = CodeName(rec->ExceptionCode);
		if (!what || t_probe > 0) return EXCEPTION_CONTINUE_SEARCH;  // not a crash, or one of our own careful reads
		static thread_local bool inside = false;
		if (inside) return EXCEPTION_CONTINUE_SEARCH;  // a fault while writing about a fault
		inside = true;
		struct Leave { ~Leave() { inside = false; } } leave;
		if (g_faults.fetch_add(1) >= 8) return EXCEPTION_CONTINUE_SEARCH;
		g_hadAFault = true;

		const auto  rip = static_cast<std::uintptr_t>(a_info->ContextRecord->Rip);
		std::string text = std::format("FAULT: {} at {} on {} (thread {}); last step: {}", what, ModuleAndOffset(rip),
			GetCurrentThreadId() == g_mainThread ? "the main thread" : "another thread", GetCurrentThreadId(), g_step);
		if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
			text += std::format("; it tried to {} {:X}", rec->ExceptionInformation[0] == 0 ? "read" : rec->ExceptionInformation[0] == 1 ? "write" : "run",
				rec->ExceptionInformation[1]);

		// places in this DLL on that thread's stack (return addresses), newest first
		std::string ours;
		if (rec->ExceptionCode != EXCEPTION_STACK_OVERFLOW) {
			const auto* sp = reinterpret_cast<const std::uintptr_t*>(a_info->ContextRecord->Rsp);
			NT_TIB*     tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
			const std::uintptr_t* end = reinterpret_cast<const std::uintptr_t*>(tib->StackBase);
			int         found = 0;
			if (reinterpret_cast<std::uintptr_t>(sp) < reinterpret_cast<std::uintptr_t>(tib->StackLimit) || sp >= end) end = sp;  // bad stack pointer: no scan
			if (rip >= g_selfLo && rip < g_selfHi) ours = std::format(" +{:X}", rip - g_selfLo), ++found;
			for (int i = 0; i < 2048 && sp + i < end && found < 8; ++i) {
				const auto v = sp[i];
				if (v >= g_selfLo && v < g_selfHi) {
					ours += std::format(" +{:X}", v - g_selfLo);
					++found;
				}
			}
		}
		text += ours.empty() ? "; ScriptLagRecorder.dll is not on that thread's stack" : "; ScriptLagRecorder.dll on the stack:" + ours;
		text += " (if the game closed right after this line, this is the crash; if it kept going, the game caught it)";
		Log::TryWrite(2, text);
		return EXCEPTION_CONTINUE_SEARCH;
	}

	void ListDlls(const std::filesystem::path& a_folder, const char* a_what, bool a_onlyGraphics)
	{
		static const std::set<std::wstring> kGraphics = { L"dxgi.dll", L"d3d11.dll", L"d3d12.dll", L"d3d9.dll", L"dinput8.dll", L"d3dcompiler_46e.dll",
			L"enbhost.exe", L"d3d11_enb.dll", L"winmm.dll", L"version.dll", L"x3daudio1_7.dll", L"xinput1_3.dll" };
		std::error_code ec;
		int             n = 0;
		for (const auto& e : std::filesystem::directory_iterator(a_folder, ec)) {
			if (!e.is_regular_file(ec)) continue;
			auto name = e.path().filename().wstring();
			std::wstring lower = name;
			for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
			const bool dll = lower.ends_with(L".dll") || lower == L"enbhost.exe";
			if (!dll || (a_onlyGraphics && !kGraphics.contains(lower) && !lower.starts_with(L"reshade") && !lower.starts_with(L"enb"))) continue;
			logger::info("  {} {}: {} ({})", a_what, Narrow(name), FileVersion(e.path().wstring()), FileStamp(e.path()));
			++n;
		}
		if (!n) logger::info("  {}: none", a_what);
	}
}

namespace Diag
{
	Probe::Probe() { ++t_probe; }
	Probe::~Probe() { --t_probe; }

	void Step(const std::string& a_what)
	{
		const auto n = (std::min)(a_what.size(), sizeof(g_step) - 1);
		std::memcpy(g_step, a_what.data(), n);
		g_step[n] = 0;
		logger::info("Step: {}", a_what);
	}

	void Start()
	{
		g_mainThread = GetCurrentThreadId();
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Start), &g_self);
		MODULEINFO mi{};
		if (g_self && GetModuleInformation(GetCurrentProcess(), g_self, &mi, sizeof(mi))) {
			g_selfLo = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
			g_selfHi = g_selfLo + mi.SizeOfImage;
		}
		AddVectoredExceptionHandler(1, &OnFault);

		using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
		OSVERSIONINFOW os{ sizeof(os) };
		if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))) fn(&os);
		wchar_t exe[MAX_PATH]{}, self[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH - 1);
		GetModuleFileNameW(g_self, self, MAX_PATH - 1);
		logger::info("Windows {}.{} build {}; main thread {}", os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber, g_mainThread);
		logger::info("Game: {} ({}, {})", Narrow(exe), FileVersion(exe), FileStamp(exe));
		logger::info("This DLL: {} ({}) loaded at {:X}", Narrow(self), FileStamp(self), g_selfLo);
		logger::info("Graphics and loader DLLs in the game folder:");
		ListDlls(std::filesystem::path(exe).parent_path(), "game folder", true);
		logger::info("F4SE plugins:");
		ListDlls(Game::PluginsFolder(), "plugin", false);
	}

	// every DLL in the game that is not part of Windows (other mods, overlays, graphics tools)
	void LoadedDlls()
	{
		HMODULE mods[1024]{};
		DWORD   bytes = 0;
		if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes)) return;
		wchar_t winDir[MAX_PATH]{};
		GetWindowsDirectoryW(winDir, MAX_PATH - 1);
		std::wstring win = winDir;
		for (auto& c : win) c = static_cast<wchar_t>(towlower(c));
		std::string list;
		int         n = 0;
		for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i) {
			wchar_t path[MAX_PATH]{};
			if (!GetModuleFileNameW(mods[i], path, MAX_PATH - 1)) continue;
			std::wstring lower = path;
			for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
			if (lower.starts_with(win)) continue;
			list += std::format("{}{} {}", n ? ", " : "", Narrow(std::filesystem::path(path).filename().wstring()), FileVersion(path));
			++n;
		}
		logger::info("{} DLLs loaded that are not part of Windows: {}", n, list);
	}

	std::string Where(const void* a_at) { return ModuleAndOffset(reinterpret_cast<std::uintptr_t>(a_at)); }
	bool        HadAFault() { return g_hadAFault; }
}
