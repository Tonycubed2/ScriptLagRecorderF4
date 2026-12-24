// Script and DLL Lag Recorder for Fallout 4 (F4SE), version 2: one DLL for 1.10.163, 1.10.984 and 1.11.x. Version 1
// (built on CommonLibF4) ran on 1.11.x only; this one reads the few game structures it needs itself (Game.cpp).
// Records which Papyrus scripts are held up, and why, and which DLL the game's main thread is busy in. It only reads;
// it changes nothing in the script engine.
//
// How: the script engine sends a StatsEvent once at the end of each of its updates, after it has let go of its locks and
// before the frame's script slices run. This plugin listens to that event, so it looks at the stacks while no script runs.
// The list of stacks is read under the engine's own lock, because other threads can add stacks at any time.
//
// For every running script (stack) each update is counted as one of:
//   start  - created, has not begun yet
//   turn   - ready or waiting for a game call to be served (about one call per frame in the normal engine)
//   locked - waiting for another script to let go of an object
//   other  - out of script memory or told to retry
//   sleep  - a latent call such as Utility.Wait. That is on purpose and is not lag
//
// The window: the "Lag Recorder" holotape (ScriptLagRecorder.esl, given to the player once a save is loaded) opens it from
// Pip-Boy > Inventory > Holotapes, or a hotkey set in the window itself.
//
// Files: Documents\My Games\Fallout4\F4SE\ScriptLagRecorder

#include "Data.h"
#include "F4SE.h"

namespace
{
	using Clock = std::chrono::steady_clock;
	// BSScript::Stack::State (the same in every version)
	enum class State : std::uint32_t
	{
		kRunning,
		kFinished,
		kWaitingOnMemory,
		kWaitingOnLatentFunction,
		kWaitingInOtherStackForCall,
		kWaitingInOtherStackForReturn,
		kWaitingInOtherStackForReturnNoPop,
		kRetryReturnNoPop,
		kRetryCall
	};

	// BSScript::StatsEvent (the same in every version)
	struct StatsEvent
	{
		std::uint32_t runningStacksCount, suspendedStacksCount, functionMsgCount, detachedObjectCount;
	};

	// Script engine layout, the same in 1.10.163/984 and 1.11.x (both CommonLibF4 forks):
	//   GameVM::impl +0xB0 (the VirtualMachine); VirtualMachine: overstressed +0x82BC, runningStacksLock +0xBD58
	//   (BSSpinLock: owning thread +0, count +4), allRunningStacks +0xBD60 (BSTHashMap<u32, BSTSmartPointer<Stack>>:
	//   capacity +0x0C, entries +0x28; an entry is 0x18: key +0, Stack* +8, next +0x10, empty when next is null);
	//   Stack: top +0x60, state +0x68; StackFrame: previousFrame +0x08, owningFunction +0x10, self +0x28;
	//   Object: type +0x08; ObjectTypeInfo: name +0x10; IFunction: GetName virtual 1, GetObjectTypeName virtual 2;
	//   IVirtualMachine::RegisterForStatsEvent virtual 0x3A.
	//   BSFixedString: a BSStringPool::Entry* (flags u16 +8, 0x4000 = shallow: the real entry is at +0x10; text at +0x18).
	constexpr std::size_t kVMOverstressed = 0x82BC, kVMLock = 0xBD58, kVMStacks = 0xBD60;

	std::uintptr_t VMNow()
	{
		const auto at = Game::Address(0);  // GameVM**
		if (!at) return 0;
		const auto gvm = *reinterpret_cast<const std::uintptr_t*>(at);
		return gvm ? *reinterpret_cast<const std::uintptr_t*>(gvm + 0xB0) : 0;
	}

	const char* FsText(const void* a_entry)
	{
		auto* e = static_cast<const std::uint8_t*>(a_entry);
		for (int i = 0; e && i < 8 && (*reinterpret_cast<const std::uint16_t*>(e + 8) & 0x4000); ++i) e = *reinterpret_cast<const std::uint8_t* const*>(e + 0x10);
		return e ? reinterpret_cast<const char*>(e + 0x18) : nullptr;
	}

	void LockStacks(std::uintptr_t a_vm)
	{
		using Lock = void (*)(void*, const char*);
		reinterpret_cast<Lock>(Game::Address(4))(reinterpret_cast<void*>(a_vm + kVMLock), nullptr);
	}

	void UnlockStacks(std::uintptr_t a_vm)
	{
		auto* owner = reinterpret_cast<volatile std::uint32_t*>(a_vm + kVMLock);
		auto* count = reinterpret_cast<volatile long*>(a_vm + kVMLock + 4);
		if (*count == 1) {
			*owner = 0;
			InterlockedCompareExchange(count, 0, 1);
		} else {
			InterlockedDecrement(count);
		}
	}

	constexpr std::size_t   kNameLen = 128;
	constexpr std::size_t   kManyStacks = 2000;   // above this only every 30th update is read in detail
	constexpr std::uint32_t kMaxDepth = 256;
	constexpr double        kSlowMs = 1000.0;
	constexpr double        kLongLine = 40.0;     // scripts waiting at once
	constexpr auto          kAfterLoad = std::chrono::seconds(45);
	constexpr auto          kPluginFile = "ScriptLagRecorder.esl"sv;
	constexpr std::uint32_t kHolotapeID = 0x800;  // in ScriptLagRecorder.esl

	struct Raw
	{
		const void*   ptr;
		std::uint32_t id;
		std::uint32_t state;
		bool          ok;
		bool          started;
		char          root[kNameLen];  // the function the stack began with (the event)
		char          top[kNameLen];   // the function it is in now
		char          self[kNameLen];  // the script of the object it runs on (differs from root when inherited)
	};

	struct Track
	{
		const void*                 ptr = nullptr;
		std::string                 root;
		std::string                 self;
		Phase                       phase = kPlay;
		std::array<double, kKinds>  ms{};
		std::uint32_t               turns = 0;
		std::uint64_t               seen = 0;
	};

	struct Interval
	{
		std::uint32_t                           samples = 0, over = 0, maxStacks = 0, maxQueued = 0, maxWaiting = 0;
		std::uint64_t                           stacks = 0, queued = 0;
		double                                  ms = 0.0;
		std::array<std::uint64_t, kKinds>       kinds{};
		std::unordered_map<std::string, double> held;
	};

	std::mutex                               g_lock;  // guards g_data, g_inside, g_timeline, g_slow
	Snapshot                                 g_data;
	std::atomic<bool>                        g_on{ true }, g_loading{ false }, g_wantReport{ false }, g_wantRestart{ false }, g_working{ false }, g_inGame{ false };
	std::atomic<std::int64_t>                g_loadEnded{ 0 };  // Clock ticks; 0: no loading screen yet
	std::atomic<Recorder::Status>            g_status{ Recorder::Status::kFailed };
	std::atomic<int>                         g_hotkey{ 0 };
	std::unordered_map<std::string, double>  g_inside;
	std::string                              g_timeline, g_slow;

	// used only by the event handler (never by two threads at once, see the try_lock there)
	std::mutex                               g_sampleLock;
	std::unordered_map<std::uint32_t, Track> g_tracks;
	std::vector<Raw>                         g_raw;
	std::uint64_t                            g_tick = 0;
	Clock::time_point                        g_last{};
	Clock::time_point                        g_intervalStart{};
	Interval                                 g_interval;
	std::atomic<std::uint64_t>               g_samples{ 0 }, g_readErrors{ 0 };

	void PutText(char*& a_out, std::size_t& a_n, std::size_t a_max, const char* a_text)
	{
		for (const char* p = a_text ? a_text : "?"; *p && a_n < a_max; ++p) a_out[a_n++] = *p;
	}

	// IFunction: GetName (virtual 1) and GetObjectTypeName (virtual 2) return a BSFixedString&
	void PutName(char* a_out, const void* a_func)
	{
		using Get = const void* const* (*)(const void*);
		auto* table = *reinterpret_cast<void* const* const*>(a_func);
		const auto* name = reinterpret_cast<Get>(table[1])(a_func);
		const auto* type = reinterpret_cast<Get>(table[2])(a_func);
		std::size_t n = 0;
		PutText(a_out, n, kNameLen - 2, type && *type ? FsText(*type) : "?");
		a_out[n++] = '.';
		PutText(a_out, n, kNameLen - 1, name && *name ? FsText(*name) : "?");
		a_out[n] = 0;
	}

	// The type of the object a frame runs on, read as plain memory (taking a reference must not happen from here).
	// Variable: type word at 0 (an even pointer for objects), object at 8.
	void PutSelf(char* a_out, std::uintptr_t a_frame)
	{
		const auto* words = reinterpret_cast<const std::uintptr_t*>(a_frame + 0x28);
		if (words[0] <= 15 || (words[0] & 1) != 0 || words[1] == 0) return;
		const auto type = *reinterpret_cast<const std::uintptr_t*>(words[1] + 0x08);
		if (!type) return;
		const auto* entry = *reinterpret_cast<const void* const*>(type + 0x10);
		std::size_t n = 0;
		PutText(a_out, n, kNameLen - 1, entry ? FsText(entry) : "");
		a_out[n] = 0;
	}

	// No C++ objects with destructors in here: structured exception handling needs that
	void ReadStackRaw(std::uintptr_t a_stack, bool a_names, Raw& a_out)
	{
		__try {
			a_out.state = *reinterpret_cast<const std::uint32_t*>(a_stack + 0x68);
			const auto top = *reinterpret_cast<const std::uintptr_t*>(a_stack + 0x60);
			a_out.started = top != 0;
			if (top && a_names) {
				if (const auto f = *reinterpret_cast<const void* const*>(top + 0x10)) PutName(a_out.top, f);
				auto bottom = top;
				for (std::uint32_t i = 0; i < kMaxDepth; ++i) {
					const auto prev = *reinterpret_cast<const std::uintptr_t*>(bottom + 0x08);
					if (!prev) break;
					bottom = prev;
				}
				if (const auto f = *reinterpret_cast<const void* const*>(bottom + 0x10)) PutName(a_out.root, f);
				PutSelf(a_out.self, bottom);
			}
			a_out.ok = true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			a_out.ok = false;
		}
	}

	void ReadStack(std::uintptr_t a_stack, bool a_names, Raw& a_out)
	{
		Diag::Probe p;
		ReadStackRaw(a_stack, a_names, a_out);
	}

	// The list of running stacks, copied under the engine's own lock. False: the table does not look right.
	bool ReadStacksRaw(std::uintptr_t a_vm, std::vector<std::pair<std::uint32_t, std::uintptr_t>>& a_out)
	{
		__try {
			const auto map = a_vm + kVMStacks;
			const auto capacity = *reinterpret_cast<const std::uint32_t*>(map + 0x0C);
			const auto entries = *reinterpret_cast<const std::uintptr_t*>(map + 0x28);
			if (capacity == 0) return true;
			if ((capacity & (capacity - 1)) != 0 || capacity > (1u << 20) || !entries) return false;
			for (std::uint32_t i = 0; i < capacity; ++i) {
				const auto e = entries + 0x18ull * i;
				if (!*reinterpret_cast<const std::uintptr_t*>(e + 0x10)) continue;  // empty slot
				const auto stack = *reinterpret_cast<const std::uintptr_t*>(e + 0x08);
				if (stack) a_out.emplace_back(*reinterpret_cast<const std::uint32_t*>(e), stack);
			}
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	bool ReadStacks(std::uintptr_t a_vm, std::vector<std::pair<std::uint32_t, std::uintptr_t>>& a_out)
	{
		Diag::Probe p;
		return ReadStacksRaw(a_vm, a_out);
	}

	Kind KindOf(const Raw& a_raw)
	{
		switch (static_cast<State>(a_raw.state)) {
		case State::kWaitingOnLatentFunction:
			return kSleep;
		case State::kWaitingInOtherStackForCall:
		case State::kWaitingInOtherStackForReturn:
		case State::kWaitingInOtherStackForReturnNoPop:
			return kLocked;
		case State::kRunning:
			return a_raw.started ? kTurn : kStart;
		default:
			return kOther;
		}
	}

	std::string Stamp(const char* a_format)
	{
		const auto now = std::chrono::current_zone()->to_local(std::chrono::system_clock::now());
		const auto day = std::chrono::floor<std::chrono::days>(now);
		const std::chrono::year_month_day ymd{ day };
		const std::chrono::hh_mm_ss       hms{ std::chrono::floor<std::chrono::seconds>(now - day) };
		char buf[64]{};
		std::snprintf(buf, sizeof(buf), a_format, static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()),
			static_cast<int>(hms.hours().count()), static_cast<int>(hms.minutes().count()), static_cast<int>(hms.seconds().count()));
		return buf;
	}

	Phase PhaseNow(Clock::time_point a_now)
	{
		if (g_loading) return kLoad;
		const auto ended = g_loadEnded.load();
		return ended != 0 && a_now - Clock::time_point(Clock::duration(ended)) < kAfterLoad ? kLoad : kPlay;
	}

	bool SameScript(const std::string& a_root, const std::string& a_self)
	{
		return a_root.size() > a_self.size() && a_root[a_self.size()] == '.' && _strnicmp(a_root.c_str(), a_self.c_str(), a_self.size()) == 0;
	}

	// a stack is gone: add it to the totals (g_lock held)
	void Finish(const Track& a_track)
	{
		const std::string name = a_track.root.empty() ? "(never started)" : a_track.root;
		auto&             total = g_data.totals[a_track.phase][name];
		++total.runs;
		total.turns += a_track.turns;
		for (std::size_t i = 0; i < kKinds; ++i) total.ms[i] += a_track.ms[i];
		if (!a_track.self.empty() && total.selves.size() < kMaxSelves && !SameScript(name, a_track.self)) total.selves.insert(a_track.self);
		const double held = Held(a_track.ms);
		total.worstMs = (std::max)(total.worstMs, held);
		if (held >= kSlowMs) {
			++total.slowRuns;
			g_slow += std::format("{},{},{:.0f},{:.0f},{:.0f},{:.0f},{:.0f},{:.0f},{}\n", Stamp("%04d-%02d-%02d %02d:%02d:%02d"), name, held,
				a_track.ms[kStart], a_track.ms[kTurn], a_track.ms[kLocked], a_track.ms[kOther], a_track.ms[kSleep], a_track.turns);
			auto& list = g_data.slowest;
			if (list.size() < 40 || held > list.back().ms) {
				const auto at = std::ranges::upper_bound(list, held, std::greater<>{}, &Slow::ms);
				list.insert(at, Slow{ Stamp("%04d-%02d-%02d %02d:%02d:%02d").substr(11), name, held, a_track.phase });
				if (list.size() > 40) list.pop_back();
			}
		}
	}

	void CloseInterval(Clock::time_point a_now)
	{
		const double secs = std::chrono::duration<double>(a_now - g_intervalStart).count();
		const auto   n = static_cast<double>((std::max)(1u, g_interval.samples));

		std::vector<std::pair<std::string, double>> held(g_interval.held.begin(), g_interval.held.end());
		std::ranges::sort(held, [](const auto& a, const auto& b) { return a.second > b.second; });
		std::string top;
		for (std::size_t i = 0; i < held.size() && i < 5; ++i) top += std::format("{}{}={:.0f}ms", i ? " | " : "", held[i].first, held[i].second);

		const auto line = std::format("{},{:.1f},{},{:.1f},{},{:.1f},{},{:.1f},{:.1f},{:.1f},{:.1f},{:.1f},{:.0f},\"{}\"\n",
			Stamp("%04d-%02d-%02d %02d:%02d:%02d"), secs, g_interval.samples, g_interval.stacks / n, g_interval.maxStacks, g_interval.queued / n,
			g_interval.maxQueued, g_interval.kinds[kStart] / n, g_interval.kinds[kTurn] / n, g_interval.kinds[kLocked] / n, g_interval.kinds[kOther] / n,
			g_interval.kinds[kSleep] / n, 100.0 * g_interval.over / n, top);
		{
			std::scoped_lock l(g_lock);
			g_timeline += line;
			const auto   phase = PhaseNow(a_now);
			const double line40 = (g_interval.kinds[kStart] + g_interval.kinds[kTurn] + g_interval.kinds[kLocked] + g_interval.kinds[kOther]) / n;
			const double real = (std::min)(secs, g_interval.ms / 1000.0);
			g_data.secs[phase] += real;
			g_data.waiting[phase] += line40 * real;
			if (line40 > kLongLine) g_data.longLine[phase] += real;
			g_data.most[phase] = (std::max)(g_data.most[phase], g_interval.maxWaiting);
			for (const auto& [name, ms] : g_interval.held) {
				if (ms >= g_interval.ms * 0.9) g_data.totals[phase][name].busySecs += real;
			}
		}
		g_interval = {};
		g_intervalStart = a_now;
	}

	std::vector<std::pair<std::uint32_t, std::uintptr_t>> g_stacks;
	std::atomic<bool>                                     g_badTable{ false };

	void Sample(const StatsEvent& a_event, std::uintptr_t a_vm)
	{
		const auto now = Clock::now();
		++g_tick;
		if (g_last == Clock::time_point{}) {
			g_last = g_intervalStart = now;
		}
		if (a_event.runningStacksCount > kManyStacks && g_tick % 30 != 0) return;

		// time since the last reading; a loading screen or a pause counts as a quarter second at most
		const double dt = (std::min)(std::chrono::duration<double, std::milli>(now - g_last).count(), 250.0);
		g_last = now;

		g_raw.clear();
		g_stacks.clear();
		LockStacks(a_vm);
		const bool good = ReadStacks(a_vm, g_stacks);
		if (good && g_stacks.size() <= kManyStacks) {
			g_raw.reserve(g_stacks.size());
			for (const auto& [id, stack] : g_stacks) {
				Raw& raw = g_raw.emplace_back();
				raw = {};
				raw.ptr = reinterpret_cast<const void*>(stack);
				raw.id = id;
				// names are read for a new stack, until it has one, and every 8th update (where it is now)
				const auto it = g_tracks.find(id);
				const bool known = it != g_tracks.end() && it->second.ptr == raw.ptr && !it->second.root.empty();
				ReadStack(stack, !known || (g_tick + id) % 8 == 0, raw);
			}
		}
		UnlockStacks(a_vm);
		if (!good) {
			if (!g_badTable.exchange(true)) logger::error("The script engine's list of running stacks does not look as expected for this game version: scripts are not recorded");
			return;
		}
		if (g_stacks.size() > kManyStacks) g_interval.maxStacks = (std::max)(g_interval.maxStacks, static_cast<std::uint32_t>(g_stacks.size()));

		++g_interval.samples;
		g_interval.ms += dt;
		g_interval.stacks += a_event.runningStacksCount;
		g_interval.maxStacks = (std::max)(g_interval.maxStacks, a_event.runningStacksCount);
		g_interval.queued += a_event.functionMsgCount;
		g_interval.maxQueued = (std::max)(g_interval.maxQueued, a_event.functionMsgCount);
		g_interval.over += *reinterpret_cast<const bool*>(a_vm + kVMOverstressed) ? 1 : 0;

		{
			std::scoped_lock l(g_lock);
			const Phase   phase = PhaseNow(now);
			std::uint32_t waitingNow = 0;
			for (const auto& raw : g_raw) {
				if (!raw.ok) {
					++g_readErrors;
					continue;
				}
				Track& track = g_tracks[raw.id];
				if (track.ptr && track.ptr != raw.ptr) {  // the number was reused by a new stack
					Finish(track);
					track = {};
				}
				const Kind kind = KindOf(raw);
				const bool fresh = track.ptr == nullptr;
				track.ptr = raw.ptr;
				track.seen = g_tick;
				if (track.root.empty() && raw.root[0]) track.root = raw.root;
				if (track.self.empty() && raw.self[0]) track.self = raw.self;
				if (fresh) track.phase = phase;

				track.ms[kind] += dt;
				++g_interval.kinds[kind];
				if (kind != kSleep) ++waitingNow;
				if (kind == kTurn) ++track.turns;
				if (kind != kSleep) {
					g_interval.held[track.root.empty() ? "(not started)" : track.root] += dt;
					if (raw.top[0] && (g_tick + raw.id) % 8 == 0) g_inside[raw.top] += dt * 8.0;
				}
			}
			g_interval.maxWaiting = (std::max)(g_interval.maxWaiting, waitingNow);
			if (!g_raw.empty() || a_event.runningStacksCount == 0) {
				std::erase_if(g_tracks, [](const auto& a_entry) {
					if (a_entry.second.seen == g_tick) return false;
					Finish(a_entry.second);
					return true;
				});
			}
		}
		++g_samples;
		if (now - g_intervalStart >= std::chrono::seconds(2)) CloseInterval(now);
	}

	// BSTEventSink<StatsEvent>: virtual destructor, then ProcessEvent(const StatsEvent&, BSTEventSource*) -> 0 (continue)
	class Sink
	{
	public:
		virtual ~Sink() = default;
		virtual std::int32_t ProcessEvent(const StatsEvent& a_event, void*)
		{
			std::unique_lock l(g_sampleLock, std::try_to_lock);
			if (l && g_on && !g_badTable) {
				if (const auto vm = VMNow()) Sample(a_event, vm);
			}
			return 0;
		}
	};

	std::string Csv(const std::unordered_map<std::string, Total>& a_totals)
	{
		std::vector<std::pair<std::string, Total>> rows(a_totals.begin(), a_totals.end());
		std::ranges::sort(rows, [](const auto& a, const auto& b) { return Held(a.second.ms) > Held(b.second.ms); });
		std::string out = "script,runs,held_s,wait_start_s,wait_turn_s,locked_s,other_s,sleep_s,turns,worst_run_ms,runs_over_1s\n";
		for (const auto& [name, t] : rows) {
			out += std::format("{},{},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{},{:.0f},{}\n", name, t.runs, Held(t.ms) / 1000, t.ms[kStart] / 1000,
				t.ms[kTurn] / 1000, t.ms[kLocked] / 1000, t.ms[kOther] / 1000, t.ms[kSleep] / 1000, t.turns, t.worstMs, t.slowRuns);
		}
		return out;
	}

	std::filesystem::path g_folder;
	std::string           g_session, g_game;

	// for the window (g_pageLock)
	std::mutex                g_pageLock;
	std::vector<Row>          g_rows;
	std::vector<DllRow>       g_dllRows;
	DllTime::Data             g_dllSums;
	double                    g_rowMinutes = 0.0, g_rowLong = 0.0;
	std::string               g_report, g_reportPath;
	std::atomic<std::int64_t> g_pageSeen{ 0 };

	std::filesystem::path IniPath() { return Game::PluginsFolder() / "ScriptLagRecorder.ini"; }

	void LoadIni()
	{
		std::ifstream in(IniPath());
		for (std::string line; std::getline(in, line);) {
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
			if (line.starts_with("Record=")) g_on = line.substr(7, 1) != "0";
			if (line.starts_with("DllTime=")) DllTime::SetOn(line.substr(8, 1) != "0");
			if (line.starts_with("Hotkey=")) g_hotkey = std::atoi(line.c_str() + 7);
			if (line.starts_with("Language=")) Lang::Set(line.substr(9));
		}
	}

	void SaveIni()
	{
		std::ofstream out(IniPath(), std::ios::trunc);
		out << "; Script and DLL Lag Recorder. 1: record while playing, 0: off (also in the window)\nRecord=" << (g_on ? 1 : 0) << "\nDllTime=" << (DllTime::IsOn() ? 1 : 0)
		    << "\n; The key that opens the window, as a Windows key code (0: none, the holotape only). Set it in the window.\nHotkey=" << g_hotkey.load()
		    << "\n; Language: en, or the name of a file in Data\\F4SE\\Plugins\\ScriptLagRecorder\\lang without .txt (ru for ru.txt). Also in the window.\nLanguage="
		    << Lang::Current() << "\n";
	}

	Snapshot Copy()
	{
		std::scoped_lock l(g_lock);
		return g_data;
	}

	std::string MakeReport(const std::filesystem::path& a_file)
	{
		const auto text = Report::Text(Copy(), DllTime::Get(), Stamp("%04d-%02d-%02d %02d:%02d:%02d"), g_game, g_status != Recorder::Status::kOpenPapyrus);
		std::ofstream(a_file, std::ios::trunc | std::ios::binary) << text;
		return text;
	}

	// keeps the newest 20 recordings: the files are small, but nobody empties this folder
	void DropOld()
	{
		std::set<std::string> sessions;
		std::error_code       ec;
		for (const auto& e : std::filesystem::directory_iterator(g_folder, ec)) {
			const auto name = e.path().filename().string();
			if (name.size() > 16 && name[8] == '_' && name[15] == '_' && name.find_first_not_of("0123456789_") >= 16) sessions.insert(name.substr(0, 15));
		}
		while (sessions.size() > 20) {
			for (const char* what : { "_scripts.csv", "_inside.csv", "_timeline.csv", "_slow.csv", "_dlls.csv", "_report.txt" }) {
				std::filesystem::remove(g_folder / (*sessions.begin() + what), ec);
			}
			sessions.erase(sessions.begin());
		}
	}

	void SaveTables()
	{
		const auto path = [&](const char* a_what) { return g_folder / (g_session + "_" + a_what + ".csv"); };
		static bool begun = false;
		if (!begun) {
			begun = true;
			DropOld();
			std::ofstream(path("timeline")) << "time,seconds,updates,stacks_avg,stacks_max,queued_avg,queued_max,wait_start_avg,wait_turn_avg,locked_avg,other_avg,"
			                                   "sleep_avg,overstressed_pct,most_held\n";
			std::ofstream(path("slow")) << "time,script,held_ms,wait_start_ms,wait_turn_ms,locked_ms,other_ms,sleep_ms,turns\n";
		}
		Totals                                  totals;
		std::unordered_map<std::string, double> inside;
		std::string                             timeline, slow;
		{
			std::scoped_lock l(g_lock);
			for (const auto& phase : g_data.totals) {
				for (const auto& [name, total] : phase) totals[name].Add(total);
			}
			inside = g_inside;
			timeline.swap(g_timeline);
			slow.swap(g_slow);
		}
		std::ofstream(path("scripts"), std::ios::trunc) << Csv(totals);
		std::vector<std::pair<std::string, double>> rows(inside.begin(), inside.end());
		std::ranges::sort(rows, [](const auto& a, const auto& b) { return a.second > b.second; });
		std::string text = "function_it_was_in,held_s\n";
		for (const auto& [name, ms] : rows) text += std::format("{},{:.2f}\n", name, ms / 1000);
		std::ofstream(path("inside"), std::ios::trunc) << text;
		std::ofstream(path("timeline"), std::ios::app) << timeline;
		std::ofstream(path("slow"), std::ios::app) << slow;
		const auto dlls = DllTime::Get();
		text = "dll,mod,work_looks,windows_driver_looks,waiting_looks,through_looks,stutters,stutter_ms\n";
		for (const auto& u : dlls.uses) text += std::format("{},\"{}\",{},{},{},{},{},{:.0f}\n", u.dll, u.mod, u.own, u.calls, u.waiting, u.through, u.stutters, u.stutterMs);
		std::ofstream(path("dlls"), std::ios::trunc) << text;
	}

	void Restart()
	{
		std::scoped_lock l(g_lock);
		g_data = {};
		g_data.started = Stamp("%04d-%02d-%02d %02d:%02d:%02d");
		g_inside.clear();
		DllTime::Restart();
	}

	// everything slow (files, words, finding mods) happens on this thread, never on the game's
	void Work()
	{
		std::uint64_t     savedSamples = 0, savedLooks = 0;
		Clock::time_point tables = Clock::now(), report = tables, rows{};
		while (true) {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			const auto now = Clock::now();
			try {
				if (g_wantRestart.exchange(false)) {
					Restart();
					rows = {};
				}
				if (g_wantReport.exchange(false)) {
					const auto file = g_folder / ("Report " + Stamp("%04d-%02d-%02d %02d-%02d-%02d") + ".txt");
					auto       text = MakeReport(file);
					{
						std::scoped_lock l(g_pageLock);
						g_report = std::move(text);
						g_reportPath = file.string();
					}
					g_working = false;
					logger::info("Report written");
				}
				const auto seen = Clock::time_point(Clock::duration(g_pageSeen.load()));
				if (now - seen < std::chrono::seconds(1) && now - rows > std::chrono::seconds(2)) {
					rows = now;
					const auto data = Copy();
					auto       list = Report::Rows(data, 12);
					auto       sums = DllTime::Get();
					auto       dlls = Report::DllRows(sums, 12);
					std::scoped_lock l(g_pageLock);
					g_rows = std::move(list);
					g_dllRows = std::move(dlls);
					g_dllSums = std::move(sums);
					g_rowMinutes = data.secs[kPlay] / 60;
					g_rowLong = data.secs[kPlay] > 0 ? 100 * data.longLine[kPlay] / data.secs[kPlay] : 0.0;
				}
				if (now - tables > std::chrono::seconds(10) && (g_samples != savedSamples || DllTime::Get().looks != savedLooks)) {
					savedLooks = DllTime::Get().looks;
					tables = now;
					savedSamples = g_samples;
					SaveTables();
					if (now - report > std::chrono::seconds(60)) {
						report = now;
						MakeReport(g_folder / (g_session + "_report.txt"));
						const auto dlls = DllTime::Get();
						logger::info("{} readings, {} unreadable stacks; {} DLL looks, main thread stopped {:.1f} us on average, {:.0f} us at most", g_samples.load(),
							g_readErrors.load(), dlls.looks, dlls.stoppedUs, dlls.stoppedMaxUs);
					}
				}
			} catch (const std::exception& e) {
				g_working = false;
				logger::error("{}", e.what());
			}
		}
	}

	// DLL time has to be started by the game's main thread (F4SE's tasks run there)
	void StartDllTime()
	{
		static std::atomic<bool> done{ false };
		if (g_folder.empty() || done.exchange(true)) return;
		Diag::Step("starting DLL time on the main thread");
		if (DllTime::Start()) logger::info("DLL time started on the main thread {}", GetCurrentThreadId());
		else logger::error("The main thread could not be opened: DLL time is not recorded");
	}

	// ------------------------------------------------------------------------------------------------ the holotape

	std::atomic<std::uint32_t> g_holotapeID{ 0 };

	// exactly one in the player's inventory (given again if it was dropped or sold)
	void GiveHolotape()
	{
		Diag::Step("giving the holotape");
		const auto id = Game::LightPluginFormID(std::string(kPluginFile).c_str(), kHolotapeID);
		g_holotapeID = id;
		logger::info("Holotape form ID {:08X}", id);
		if (!id) {
			logger::warn("{} is not active in the load order: no holotape (the hotkey still works)", kPluginFile);
			return;
		}
		Game::Console(std::format("player.removeitem {:08X} 100 1", id));
		Game::Console(std::format("player.additem {:08X} 1 1", id));
	}

	// PipboyManager::PlayPipboyLoadHolotapeAnim(BGSNote*, bool): every holotape the player plays from the Pip-Boy goes
	// through it (it stores the tape in holotapeToLoad, +0x180, in all three versions). Our holotape opens the window
	// instead and never reaches the game's code; every other holotape plays as always.
	using PlayTape = void (*)(void*, void*, bool);
	PlayTape g_playTape = nullptr;

	void PlayTapeHook(void* a_manager, void* a_tape, bool a_noAnim)
	{
		const auto id = g_holotapeID.load();
		if (a_tape && id && Game::FormIDOf(a_tape) == id) {
			Diag::Step("Lag Recorder holotape played: opening the window");
			Overlay::Open();
			return;
		}
		g_playTape(a_manager, a_tape, a_noAnim);
	}

	bool HookHolotape()
	{
		// the start of the function: 1.10.163 mov [rsp+8],rbx / mov [rsp+10h],rsi / push rdi / sub rsp,20h;
		// 1.10.984 and 1.11.x mov [rsp+18h],r8b / mov [rsp+8],rcx / push r15 / sub rsp,70h
		static constexpr std::uint8_t kOG[15] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20 };
		static constexpr std::uint8_t kNew[16] = { 0x44, 0x88, 0x44, 0x24, 0x18, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70 };
		const bool og = Game::GetRuntime() == Game::Runtime::kOG;
		const auto at = Game::Address(5);
		if (!Game::Hook(at, og ? kOG : kNew, og ? sizeof(kOG) : sizeof(kNew), reinterpret_cast<void*>(&PlayTapeHook), reinterpret_cast<void**>(&g_playTape))) {
			logger::error("The game's holotape function does not start as expected for {}: the holotape cannot open the window (the hotkey still works)", Game::GameVersion());
			return false;
		}
		logger::info("Holotape hook installed at +{:X}", at - reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)));
		return true;
	}

	void Start()
	{
		const auto vm = VMNow();
		if (!vm) {
			logger::error("No script engine: nothing is recorded");
			return;
		}
		g_folder = Game::MyGames() / "F4SE" / "ScriptLagRecorder";
		std::error_code ec;
		std::filesystem::create_directories(g_folder, ec);
		g_session = Stamp("%04d%02d%02d_%02d%02d%02d");
		Restart();
		static Sink sink;
		using Register = void (*)(std::uintptr_t, void*);
		reinterpret_cast<Register>((*reinterpret_cast<void* const* const*>(vm))[0x3A])(vm, &sink);  // IVirtualMachine::RegisterForStatsEvent
		g_status = Recorder::Status::kRecording;
		std::thread(Work).detach();
		Overlay::Start();
		logger::info("Scripts {}, DLL time {}, hotkey {}; files go to {}", g_on ? "on" : "off", DllTime::IsOn() ? "on" : "off", g_hotkey.load(), g_folder.string());
	}
}

namespace Log
{
	namespace
	{
		std::mutex    g_logLock;
		std::ofstream g_logFile;
	}

	void Open()
	{
		std::scoped_lock l(g_logLock);
		const auto       dir = Game::MyGames() / "F4SE";
		std::error_code  ec;
		std::filesystem::create_directories(dir, ec);
		g_logFile.open(dir / "ScriptLagRecorder.log", std::ios::out | std::ios::trunc);
	}

	void Write(int a_level, const std::string& a_text)
	{
		SYSTEMTIME t{};
		GetLocalTime(&t);
		static const char* kLevel[] = { "I", "W", "E" };
		std::scoped_lock l(g_logLock);
		if (!g_logFile.is_open()) return;
		g_logFile << std::format("[{:02}:{:02}:{:02}.{:03}] [{}] {}\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, kLevel[a_level < 0 || a_level > 2 ? 0 : a_level], a_text);
		g_logFile.flush();
	}

	void TryWrite(int a_level, const std::string& a_text)
	{
		SYSTEMTIME t{};
		GetLocalTime(&t);
		static const char* kLevel[] = { "I", "W", "E" };
		std::unique_lock l(g_logLock, std::try_to_lock);
		if (!l.owns_lock() || !g_logFile.is_open()) return;
		g_logFile << std::format("[{:02}:{:02}:{:02}.{:03}] [{}] {}\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, kLevel[a_level < 0 || a_level > 2 ? 0 : a_level], a_text);
		g_logFile.flush();
	}
}

namespace Recorder
{
	Status GetStatus()
	{
		const auto status = g_status.load();
		return status == Status::kRecording && !g_on ? Status::kOff : status;
	}

	void SetOn(bool a_on)
	{
		g_on = a_on;
		SaveIni();
	}

	void SetDllsOn(bool a_on)
	{
		DllTime::SetOn(a_on);
		SaveIni();
	}

	void SetLanguage(const std::string& a_code)
	{
		Lang::Set(a_code);
		SaveIni();
	}

	std::vector<DllRow> LiveDlls(DllTime::Data& a_sums)
	{
		std::scoped_lock l(g_pageLock);
		a_sums = g_dllSums;
		return g_dllRows;
	}

	void AskReport()
	{
		g_working = true;
		g_wantReport = true;
	}

	void AskRestart() { g_wantRestart = true; }
	bool Working() { return g_working; }

	std::string LastReport(std::string& a_path)
	{
		std::scoped_lock l(g_pageLock);
		a_path = g_reportPath;
		return g_report;
	}

	std::vector<Row> LiveRows(double& a_playMinutes, double& a_longLinePct)
	{
		std::scoped_lock l(g_pageLock);
		a_playMinutes = g_rowMinutes;
		a_longLinePct = g_rowLong;
		return g_rows;
	}

	void                  PageShown() { g_pageSeen = Clock::now().time_since_epoch().count(); }
	std::filesystem::path Folder() { return g_folder; }
	int                   Hotkey() { return g_hotkey; }

	void SetHotkey(int a_vk)
	{
		g_hotkey = a_vk;
		SaveIni();
		logger::info("Hotkey set to {}", a_vk);
	}
}

namespace
{
	f4se::PluginHandle            g_handle = f4se::kPluginHandle_Invalid;
	f4se::F4SEMessagingInterface* g_messaging = nullptr;

	void OnMessage(f4se::F4SEMessagingInterface::Message* a_msg)
	{
		using M = f4se::F4SEMessagingInterface;
		if (!a_msg) return;
		switch (a_msg->type) {
		case M::kMessage_GameDataReady:
			if (static bool once = false; !once && a_msg->data) {
				once = true;
				Diag::Step("game data ready: starting the recorder");
				Diag::LoadedDlls();
				Start();
				Diag::Step("recorder started");
				Game::AddTask([] { StartDllTime(); });
			}
			break;
		case M::kMessage_PreLoadGame:
			Diag::Step("a save is being loaded");
			g_loading = true;
			Game::SetInGame(false);
			DllTime::SetPlaying(false);
			Overlay::Close();
			break;
		case M::kMessage_PostLoadGame:
		case M::kMessage_NewGame:
			Diag::Step(a_msg->type == M::kMessage_NewGame ? "new game started" : std::format("save loaded ({})", a_msg->data ? "ok" : "the game says it failed"));
			g_loading = false;
			g_inGame = true;
			g_loadEnded = Clock::now().time_since_epoch().count();
			Game::SetInGame(true);
			DllTime::SetPlaying(true);
			Game::AddTask([] {
				StartDllTime();
				GiveHolotape();
				Diag::Step("in game");
			});
			break;
		default:
			break;
		}
	}

	bool Load(const f4se::F4SEInterface* a_f4se)
	{
		Log::Open();
		logger::info("{} {} loading; F4SE {:08X}, game {:08X}", kName, kVersion, a_f4se->f4seVersion, a_f4se->runtimeVersion);
		if (a_f4se->isEditor) return false;
		g_handle = a_f4se->GetPluginHandle();
		if (!Game::Init(a_f4se->runtimeVersion, a_f4se->QueryInterface(f4se::kInterface_Task))) {
			logger::error("not started (see above)");
			return false;
		}
		g_game = Game::GameVersion();
		logger::info("Fallout 4 {}", g_game);
		Diag::Start();
		LoadIni();
		HookHolotape();
		g_messaging = static_cast<f4se::F4SEMessagingInterface*>(a_f4se->QueryInterface(f4se::kInterface_Messaging));
		if (!g_messaging || !g_messaging->RegisterListener(g_handle, "F4SE", OnMessage)) {
			logger::error("F4SE messaging is not available: not started");
			return false;
		}
		return true;
	}
}

extern "C"
{
	// F4SE 0.7.x (1.10.984, 1.11.x): read before anything is called
	__declspec(dllexport) f4se::F4SEPluginVersionData F4SEPlugin_Version = {
		f4se::F4SEPluginVersionData::kVersion,
		kVersion,
		"ScriptLagRecorder",
		"tonycubed2",
		f4se::F4SEPluginVersionData::kAddressIndependence_AddressLibrary_1_10_980 | f4se::F4SEPluginVersionData::kAddressIndependence_AddressLibrary_1_11_137,
		f4se::F4SEPluginVersionData::kStructureIndependence_1_10_980Layout | f4se::F4SEPluginVersionData::kStructureIndependence_1_11_137Layout,
		{ 0 },
		0,
		0,
		0,
		{ 0 },
	};

	// F4SE 0.6.23 (1.10.163) asks first
	__declspec(dllexport) bool F4SEPlugin_Query(const f4se::F4SEInterface* a_f4se, f4se::PluginInfo* a_info)
	{
		a_info->infoVersion = f4se::PluginInfo::kInfoVersion;
		a_info->name = "ScriptLagRecorder";
		a_info->version = kVersion;
		return !a_f4se->isEditor && a_f4se->runtimeVersion == f4se::kRuntime_1_10_163;
	}

	__declspec(dllexport) bool F4SEPlugin_Load(const f4se::F4SEInterface* a_f4se) { return Load(a_f4se); }
}
