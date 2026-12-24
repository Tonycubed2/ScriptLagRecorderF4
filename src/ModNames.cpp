// Which mod a script file belongs to.
// Mod Organizer 2 shows the game one merged Data folder. Windows still knows where a file really is once it is mapped
// into memory, so the real folder (the mod's own folder) is asked for that way. Vortex and manual installs put the file
// in Data itself: then only "Data folder" or the archive's name can be given.

#include "Data.h"

#include <Windows.h>
#include <Psapi.h>

namespace
{
	std::mutex                                                g_lock;
	std::unordered_map<std::string, std::string>              g_names;
	std::unordered_map<std::string, std::vector<std::string>> g_archives;  // script -> archives that hold it
	std::unordered_map<std::string, std::string>              g_archiveMod;
	bool                                                      g_indexed = false;

	std::string Lower(std::string a_text)
	{
		for (auto& c : a_text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return a_text;
	}

	std::string Utf8(const std::wstring& a_text)
	{
		if (a_text.empty()) return {};
		const int   n = WideCharToMultiByte(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0, nullptr, nullptr);
		std::string out(static_cast<std::size_t>(n), '\0');
		WideCharToMultiByte(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), out.data(), n, nullptr, nullptr);
		return out;
	}

	std::wstring RealPath(const std::filesystem::path& a_path)
	{
		std::wstring out;
		const HANDLE file = CreateFileW(a_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (file == INVALID_HANDLE_VALUE) return out;
		if (const HANDLE map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
			if (void* view = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 1)) {
				wchar_t     buf[2048]{};
				const DWORD n = K32GetMappedFileNameW(GetCurrentProcess(), view, buf, 2047);
				out.assign(buf, n);
				UnmapViewOfFile(view);
			}
			CloseHandle(map);
		}
		CloseHandle(file);
		return out;
	}

	// ...\<mod folder>\<a_levels more>: the mod folder's name; empty when that is the game's Data folder
	std::string FolderAbove(const std::wstring& a_real, int a_levels)
	{
		std::filesystem::path p(a_real);
		for (int i = 0; i < a_levels; ++i) p = p.parent_path();
		const std::string name = Utf8(p.filename().wstring());
		return Lower(name) == "data" ? std::string{} : name;
	}

	// Fallout 4 archives (.ba2, "BTDX"): the general kind holds the scripts; its name table sits at the offset in the header
	void ReadArchive(const std::filesystem::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary);
		char          head[24]{};
		if (!in.read(head, 24) || std::memcmp(head, "BTDX", 4) != 0 || std::memcmp(head + 8, "GNRL", 4) != 0) return;
		std::uint32_t files = 0;
		std::uint64_t names = 0;
		std::memcpy(&files, head + 12, 4);
		std::memcpy(&names, head + 16, 8);
		if (!names || files > 2000000 || !in.seekg(static_cast<std::streamoff>(names))) return;
		const std::string archive = Utf8(a_path.filename().wstring());
		std::string       name;
		for (std::uint32_t i = 0; i < files; ++i) {
			std::uint16_t len = 0;
			if (!in.read(reinterpret_cast<char*>(&len), 2)) return;
			name.resize(len);
			if (len && !in.read(name.data(), len)) return;
			auto low = Lower(name);
			for (auto& c : low) if (c == '/') c = '\\';
			if (low.size() > 12 && low.starts_with("scripts\\") && low.ends_with(".pex")) g_archives[low.substr(8, low.size() - 12)].push_back(archive);
		}
	}

	void Index()
	{
		g_indexed = true;
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(Game::DataFolder(), ec)) {
			if (Lower(entry.path().extension().string()) != ".ba2") continue;
			try {
				ReadArchive(entry.path());
			} catch (const std::exception& e) {
				logger::warn("archive not read: {}", e.what());
			}
		}
		logger::info("{} scripts found inside archives", g_archives.size());
	}

		// the game and its six add-ons (Automatron, Wasteland Workshop, Far Harbor, Contraptions, Vault-Tec, Nuka-World)
	bool BaseArchive(const std::string& a_lower)
	{
		for (const char* base : { "fallout4 - ", "dlcrobot - ", "dlcworkshop01 - ", "dlccoast - ", "dlcworkshop02 - ", "dlcworkshop03 - ", "dlcnukaworld - ", "dlcultrahighresolution - " }) {
			if (a_lower.starts_with(base)) return true;
		}
		return false;
	}

	// a_lower: the script's name in lower case; a script in a namespace (DLC01:Lightning) sits in a folder (Scripts\DLC01\Lightning.pex)
	std::string Find(std::string a_lower)
	{
		for (auto& c : a_lower) if (c == ':') c = '\\';
		const auto                  levels = 2 + static_cast<int>(std::ranges::count(a_lower, '\\'));
		const std::filesystem::path loose = Game::DataFolder() / "Scripts" / (a_lower + ".pex");
		if (const auto real = RealPath(loose); !real.empty()) {
			const auto mod = FolderAbove(real, levels);
			if (!mod.empty()) return mod;
		}
		std::error_code ec;
		const bool      inData = std::filesystem::exists(loose, ec);
		if (!g_indexed) Index();
		const auto it = g_archives.find(a_lower);
		if (it == g_archives.end()) return inData ? tr("Data folder (loose file)") : tr("not found");
		std::string out;
		for (const auto& archive : it->second) {
			const auto low = Lower(archive);
			if (BaseArchive(low)) continue;
			auto& mod = g_archiveMod[low];
			if (mod.empty()) {
				const auto folder = FolderAbove(RealPath(Game::DataFolder() / archive), 1);
				mod = folder.empty() ? archive : folder;
			}
			if (out.find(mod) == std::string::npos) out += (out.empty() ? "" : " / ") + mod;
		}
		if (!out.empty()) return out;
		return inData ? tr("Fallout 4 (a loose copy in the Data folder)") : tr("Fallout 4 (base game)");
	}
}

namespace ModNames
{
	std::string OfDll(void* a_module, const std::string& a_name)
	{
		const std::string key = "*" + Lower(a_name);
		std::scoped_lock  l(g_lock);
		if (const auto it = g_names.find(key); it != g_names.end()) return it->second;
		std::string name = tr("not found");
		try {
			wchar_t     buf[2048]{};
			const DWORD n = K32GetMappedFileNameW(GetCurrentProcess(), a_module, buf, 2047);
			// ...\<mod folder>\F4SE\Plugins\x.dll
			const std::filesystem::path path(std::wstring(buf, n));
			const auto                  parent = Lower(Utf8(path.parent_path().filename().wstring()));
			const auto                  above = Lower(Utf8(path.parent_path().parent_path().filename().wstring()));
			if (parent == "plugins" && above == "f4se") {
				const auto mod = FolderAbove(path.wstring(), 3);
				name = mod.empty() ? tr("Data folder") : mod;
			} else {
				std::string up;
				for (auto p = path; p.has_parent_path() && p != p.parent_path(); p = p.parent_path()) {
					if (Lower(Utf8(p.filename().wstring())) == "f4se") {
						up = FolderAbove(p.wstring(), 1);
						if (up.empty()) up = tr("Data folder");
						break;
					}
				}
				name = !up.empty() ? up : n ? tf("in the folder {}", Utf8(path.parent_path().filename().wstring())) : std::string(tr("not found"));
			}
		} catch (const std::exception& e) {
			logger::warn("mod of {} not found: {}", a_name, e.what());
		}
		return g_names[key] = name;
	}
}

namespace ModNames
{
	std::string Of(const std::string& a_script)
	{
		const std::string low = Lower(a_script);
		std::scoped_lock  l(g_lock);
		if (const auto it = g_names.find(low); it != g_names.end()) return it->second;
		std::string name;
		try {
			name = Find(low);
		} catch (const std::exception& e) {
			logger::warn("mod of {} not found: {}", low, e.what());
			name = tr("not found");
		}
		return g_names[low] = name;
	}
}
