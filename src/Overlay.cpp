// The in-game window: Dear ImGui drawn over the game's frame (the swap chain's Present), with the game's keys and mouse
// held back while it is open. Opened by the Lag Recorder holotape or the hotkey; closed with its X, Esc or the hotkey.
//
// - Present: the table of DXGI swap chain functions (shared by every swap chain) has its Present entry pointed here.
// - Keys and mouse reach the window through the game window's message handler (subclassed). While the window is open the
//   game itself is told to ignore keyboard and mouse, and it is paused (Game::SetWindowOpen).
// - The game keeps the Windows mouse pointer inside its window and in the middle (ClipCursor). While our window is open
//   that call is made to allow the whole game window, so the pointer can move; ImGui draws the pointer.

#include "Data.h"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shlobj.h>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace
{
	using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
	using ClipFn = BOOL(WINAPI*)(const RECT*);

	PresentFn            g_present = nullptr;
	ClipFn               g_clip = nullptr;
	WNDPROC              g_wndProc = nullptr;
	HWND                 g_window = nullptr;
	ID3D11Device*        g_device = nullptr;
	ID3D11DeviceContext* g_context = nullptr;
	bool                 g_ready = false, g_failed = false, g_shown = false;
	std::atomic<bool>    g_open{ false }, g_listen{ false };

	void* ModuleOf(const void* a_address)
	{
		HMODULE module = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module);
		return module;
	}

	bool WritePointer(void** a_where, void* a_value)
	{
		DWORD old = 0;
		if (!VirtualProtect(a_where, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
		*a_where = a_value;
		VirtualProtect(a_where, sizeof(void*), old, &old);
		return true;
	}

	// the game module's import slot for a_dll!a_name
	void** ImportSlot(const char* a_dll, const char* a_name)
	{
		auto*       base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
		const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
		const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!dir.VirtualAddress) return nullptr;
		for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
			if (_stricmp(reinterpret_cast<const char*>(base + d->Name), a_dll) != 0 || !d->OriginalFirstThunk) continue;
			auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
			auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
			for (; names->u1.AddressOfData; ++names, ++slots) {
				if (names->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
				const auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
				if (std::strcmp(reinterpret_cast<const char*>(import->Name), a_name) == 0) return reinterpret_cast<void**>(&slots->u1.Function);
			}
		}
		return nullptr;
	}

	BOOL WINAPI ClipHook(const RECT* a_rect)
	{
		if (g_open && a_rect && g_window) {
			RECT whole{};
			GetClientRect(g_window, &whole);
			MapWindowPoints(g_window, nullptr, reinterpret_cast<POINT*>(&whole), 2);
			return g_clip(&whole);
		}
		return g_clip(a_rect);
	}

	bool IsInput(UINT a_msg)
	{
		return (a_msg >= WM_KEYFIRST && a_msg <= WM_KEYLAST) || (a_msg >= WM_MOUSEFIRST && a_msg <= WM_MOUSELAST) || a_msg == WM_INPUT;
	}

	LRESULT CALLBACK WndProcHook(HWND a_window, UINT a_msg, WPARAM a_w, LPARAM a_l)
	{
		const bool press = (a_msg == WM_KEYDOWN || a_msg == WM_SYSKEYDOWN) && (a_l & 0x40000000) == 0;  // not a key repeat
		if (press) {
			const int vk = static_cast<int>(a_w);
			if (g_open && g_listen) {
				g_listen = false;
				if (vk != VK_ESCAPE) Recorder::SetHotkey(vk);
				return 0;
			}
			if (g_open && (vk == VK_ESCAPE || vk == Recorder::Hotkey())) {
				g_open = false;
				return 0;
			}
			if (!g_open && vk != 0 && vk == Recorder::Hotkey() && Game::InGame() && !Game::Paused() && GetForegroundWindow() == a_window) {
				g_open = true;
				return 0;
			}
		}
		if (g_shown && g_ready) {
			ImGui_ImplWin32_WndProcHandler(a_window, a_msg, a_w, a_l);
			if (IsInput(a_msg)) return a_msg == WM_INPUT ? DefWindowProcW(a_window, a_msg, a_w, a_l) : 0;
		}
		return CallWindowProcW(g_wndProc, a_window, a_msg, a_w, a_l);
	}

	void LoadFont(float a_size)
	{
		auto&          io = ImGui::GetIO();
		wchar_t        fonts[MAX_PATH]{};
		std::error_code ec;
		if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_FONTS, nullptr, 0, fonts))) {
			for (const wchar_t* name : { L"segoeui.ttf", L"arial.ttf", L"tahoma.ttf" }) {
				const auto path = std::filesystem::path(fonts) / name;
				if (!std::filesystem::exists(path, ec)) continue;
				static const ImWchar ranges[] = { 0x0020, 0x00FF, 0x0100, 0x024F, 0x0370, 0x03FF, 0x0400, 0x052F, 0x2000, 0x206F, 0x2190, 0x21FF, 0 };
				if (io.Fonts->AddFontFromFileTTF(path.string().c_str(), a_size, nullptr, ranges)) return;
			}
		}
		ImFontConfig config;
		config.SizePixels = a_size;
		io.Fonts->AddFontDefault(&config);
	}

	bool Setup(IDXGISwapChain* a_chain)
	{
		DXGI_SWAP_CHAIN_DESC desc{};
		if (FAILED(a_chain->GetDesc(&desc)) || !desc.OutputWindow) return false;
		if (FAILED(a_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device))) || !g_device) return false;
		g_device->GetImmediateContext(&g_context);
		g_window = desc.OutputWindow;

		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		auto& io = ImGui::GetIO();
		io.IniFilename = nullptr;  // the window's place is not saved to a file
		io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
		ImGui::StyleColorsDark();
		RECT client{};
		GetClientRect(g_window, &client);
		const float scale = (std::max)(1.0f, static_cast<float>(client.bottom - client.top) / 1080.0f);
		LoadFont(18.0f * scale);
		ImGui::GetStyle().ScaleAllSizes(scale);
		if (!ImGui_ImplWin32_Init(g_window) || !ImGui_ImplDX11_Init(g_device, g_context)) return false;
		g_wndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WndProcHook)));
		if (!g_wndProc) return false;
		if (auto** slot = ImportSlot("user32.dll", "ClipCursor")) {
			g_clip = reinterpret_cast<ClipFn>(*slot);
			WritePointer(slot, reinterpret_cast<void*>(&ClipHook));
		} else {
			g_clip = &ClipCursor;
			logger::warn("ClipCursor is not imported by the game: the mouse pointer may stay in the middle while the window is open");
		}
		logger::info("Window ready ({} x {}, text {:.0f} px)", client.right - client.left, client.bottom - client.top, 18.0f * scale);
		return true;
	}

	bool Init(IDXGISwapChain* a_chain)
	{
		const bool ok = Setup(a_chain);
		if (!ok) logger::error("The window could not be set up on the game's frame: it cannot be shown");
		return ok;
	}

	void Draw(IDXGISwapChain* a_chain)
	{
		if (g_open != g_shown) {
			g_shown = g_open;
			Game::SetWindowOpen(g_shown);
			if (!g_shown) g_listen = false;
			ImGui::GetIO().ClearInputKeys();
		}
		if (!g_shown) return;

		ID3D11Texture2D* back = nullptr;
		if (FAILED(a_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) || !back) return;
		ID3D11RenderTargetView* target = nullptr;
		g_device->CreateRenderTargetView(back, nullptr, &target);
		back->Release();
		if (!target) return;

		ImGui_ImplDX11_NewFrame();
		ImGui_ImplWin32_NewFrame();
		auto& io = ImGui::GetIO();
		io.MouseDrawCursor = true;
		SetCursor(nullptr);
		ImGui::NewFrame();

		const auto& view = io.DisplaySize;
		ImGui::SetNextWindowSize(ImVec2(view.x * 0.62f, view.y * 0.72f), ImGuiCond_Appearing);
		ImGui::SetNextWindowPos(ImVec2(view.x * 0.5f, view.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		bool open = true;
		if (ImGui::Begin(std::format("{}###slr", kName).c_str(), &open, ImGuiWindowFlags_NoCollapse)) Page::Render(open);
		ImGui::End();
		if (!open) g_open = false;

		ImGui::Render();
		g_context->OMSetRenderTargets(1, &target, nullptr);
		ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
		target->Release();
	}

	__declspec(noinline) void DrawFailed() { logger::error("The window failed while drawing and is turned off for this session"); }

	HRESULT STDMETHODCALLTYPE PresentHook(IDXGISwapChain* a_chain, UINT a_sync, UINT a_flags)
	{
		Game::CountFrame();
		if (!g_ready && !g_failed) {
			g_ready = Init(a_chain);
			g_failed = !g_ready;
		}
		if (g_ready) {
			__try {
				Draw(a_chain);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				g_failed = true;
				g_ready = false;
				DrawFailed();
			}
		}
		return g_present(a_chain, a_sync, a_flags);
	}

	// The table of the swap chain's functions (every DXGI swap chain shares it) is found on a small swap chain of our own,
	// made on a hidden window; its Present entry is pointed here. Nothing of the game's own layout is needed for that,
	// so it is the same in every game version.
	void Hook()
	{
		WNDCLASSEXW wc{ sizeof(wc) };
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"ScriptLagRecorderProbe";
		RegisterClassExW(&wc);
		HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
		DXGI_SWAP_CHAIN_DESC desc{};
		desc.BufferCount = 1;
		desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.OutputWindow = window;
		desc.SampleDesc.Count = 1;
		desc.Windowed = TRUE;
		desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		IDXGISwapChain*      chain = nullptr;
		ID3D11Device*        device = nullptr;
		ID3D11DeviceContext* context = nullptr;
		const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
		HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &desc, &chain, &device, nullptr, &context);
		if (FAILED(hr) || !chain) {
			hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &desc, &chain, &device, nullptr, &context);
		}
		if (FAILED(hr) || !chain) {
			logger::error("The probe swap chain could not be made ({:08X}): no window", static_cast<std::uint32_t>(hr));
			if (window) DestroyWindow(window);
			return;
		}
		void** table = *reinterpret_cast<void***>(chain);
		g_present = reinterpret_cast<PresentFn>(table[8]);
		const bool ok = WritePointer(&table[8], reinterpret_cast<void*>(&PresentHook));
		wchar_t name[MAX_PATH]{};
		GetModuleFileNameW(static_cast<HMODULE>(ModuleOf(reinterpret_cast<const void*>(g_present))), name, MAX_PATH - 1);
		logger::info("Present hooked{} (it was in {})", ok ? "" : " - FAILED", std::filesystem::path(name).filename().string());
		context->Release();
		device->Release();
		chain->Release();
		DestroyWindow(window);
	}
}

namespace Overlay
{
	void Start() { Hook(); }
	void Open() { g_open = true; }
	bool IsOpen() { return g_open; }
	void Close() { g_open = false; }
	void ListenForKey() { g_listen = true; }
	bool Listening() { return g_listen; }
}

