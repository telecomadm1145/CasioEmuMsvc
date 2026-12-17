// Headless driver for the shared emulator. The run and engine-check
// commands also accept standalone ePS/T4x models. See --help.
//
//   cemu_headless unpack <file.package> <out-dir>      (password: CEMU_PKG_PASSWORD)
//   cemu_headless info   <model-dir>
//   cemu_headless bench  <model-dir> [run options]
//   cemu_headless trace  <model-dir> <out.trace> [run options] [trace options]
//   cemu_headless diff   <a.trace> <b.trace>
//
// Run options:
//   --ticks N         ticks to run after input finishes (default 20000000)
//   --boot N          ticks to run before the first key (default 4000000)
//   --keys a,b,c      key names from the model's button list, raw 0x.. KI/KO codes,
//                     or wait:N to idle N extra ticks
//   --hold N          ticks a key stays down (default 200000)
//   --gap N           ticks between keys (default 200000)
//   --screen out.pgm  write the final LCD contents
//   --engine NAME     reference (default) or predecoded U8 interpreter, or jit
//                     (compiled blocks in CPU batches, predecoded elsewhere)
//
// Trace options:
//   --checkpoint N    instructions per checkpoint line (default 100000)
//   --state-every N   also hash the full chipset state every N checkpoints (default 10)
//   --detail A:B      print every instruction with index in [A, B)
//   --full-state      v2 CPU hash adds CR/exception registers and retained state

#define SDL_MAIN_HANDLED // keep our own main(); SDL.h would rename it to SDL_main

#include "Chipset/CPU.hpp"
#include "Chipset/Chipset.hpp"
#include "Chipset/MMU.hpp"
#include "Chipset/U8Jit.hpp"
#include "Chipset/TickProfile.hpp"
#include "Emulator.hpp"
#include "Gui/Hooks.h"
#include "ModelConfig.h"
#include "Peripheral/Keyboard.hpp"
#include "Peripheral/Screen.hpp"
#include "RomPackage.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

// Defined by casioemu.cpp in the GUI executable.
bool low_perf_ext = true;
SDL_Texture* bg_txt = nullptr;

int CheckJitDebuggerIntegration(const std::string& directory);
int CheckStandaloneIntegration(const std::string& directory);
int CheckCpuCoreAdapters(const std::string& u8_directory, const std::string& scratch_directory);
int CheckU8Interpreter(const std::string& model_directory);
int CheckU8Debug(const std::string& model_directory);
int CheckMmuLayout(const std::vector<std::string>& model_directories);
int CheckU8Jit(const std::vector<std::string>& args);
int CheckAbsSupport(const std::vector<std::string>& args);

namespace {
	using casioemu::Emulator;
	using casioemu::ModelInfo;

	constexpr uint64_t kRandomSeed = 0x5EED0C45105EEDull;
	constexpr uint64_t kFnvOffset = 1469598103934665603ull;
	constexpr uint64_t kFnvPrime = 1099511628211ull;

	inline uint64_t Mix(uint64_t h, uint64_t v) {
		// FNV-1a over the 8 bytes of v.
		for (int i = 0; i < 8; ++i) {
			h ^= (v >> (i * 8)) & 0xFF;
			h *= kFnvPrime;
		}
		return h;
	}

	uint64_t HashBytes(const std::string& s) {
		uint64_t h = kFnvOffset;
		for (unsigned char c : s) {
			h ^= c;
			h *= kFnvPrime;
		}
		return h;
	}

	[[noreturn]] void Fail(const std::string& message) {
		std::fprintf(stderr, "error: %s\n", message.c_str());
		std::exit(2);
	}

	struct Options {
		uint64_t ticks = 20000000;
		uint64_t boot = 4000000;
		uint64_t hold = 200000;
		uint64_t gap = 200000;
		std::vector<std::string> keys;
		uint64_t checkpoint = 100000;
		uint64_t state_every = 10;
		uint64_t detail_from = 0, detail_to = 0;
		std::string screen_path;
		std::string rom_override;
		std::optional<casioemu::CPU::Interpreter> interpreter;
		std::optional<casioemu::Chipset::Scheduler> scheduler;
		bool full_state = false;
	};

	uint64_t ParseU64(const std::string& s) {
		try {
			if (s.empty() || s[0] == '-' || s[0] == ' ' || s[0] == '\t') throw std::invalid_argument(s);
			size_t pos = 0;
			auto v = std::stoull(s, &pos, 0);
			if (pos != s.size()) throw std::invalid_argument(s);
			return v;
		}
		catch (...) {
			Fail("bad number: " + s);
		}
	}

	Options ParseOptions(int argc, char** argv, int first) {
		Options o;
		for (int i = first; i < argc; ++i) {
			std::string a = argv[i];
			auto next = [&]() -> std::string {
				if (i + 1 >= argc) Fail("missing value for " + a);
				return argv[++i];
			};
			if (a == "--ticks") o.ticks = ParseU64(next());
			else if (a == "--boot") o.boot = ParseU64(next());
			else if (a == "--hold") o.hold = ParseU64(next());
			else if (a == "--gap") o.gap = ParseU64(next());
			else if (a == "--checkpoint") o.checkpoint = ParseU64(next());
			else if (a == "--state-every") o.state_every = ParseU64(next());
			else if (a == "--screen") o.screen_path = next();
			else if (a == "--rom") {
				o.rom_override = next();
				if (o.rom_override.empty() || o.rom_override.starts_with("--"))
					Fail("--rom requires the path to a program image");
			}
			else if (a == "--full-state") o.full_state = true;
			else if (a == "--scheduler") {
				const auto scheduler = next();
				if (scheduler == "tick") o.scheduler = casioemu::Chipset::Scheduler::Tick;
				else if (scheduler == "events") o.scheduler = casioemu::Chipset::Scheduler::Events;
				else Fail("--scheduler expects tick or events");
			}
			else if (a == "--engine") {
				const auto engine = next();
				if (engine == "reference") o.interpreter = casioemu::CPU::Interpreter::Reference;
				else if (engine == "predecoded") o.interpreter = casioemu::CPU::Interpreter::Predecoded;
				else if (engine == "jit") o.interpreter = casioemu::CPU::Interpreter::Jit;
				else Fail("--engine expects reference, predecoded or jit");
			}
			else if (a == "--keys") {
				std::stringstream ss(next());
				std::string k;
				while (std::getline(ss, k, ','))
					if (!k.empty()) o.keys.push_back(k);
			}
			else if (a == "--detail") {
				auto v = next();
				auto colon = v.find(':');
				if (colon == std::string::npos) Fail("--detail expects A:B");
				o.detail_from = ParseU64(v.substr(0, colon));
				o.detail_to = ParseU64(v.substr(colon + 1));
			}
			else Fail("unknown option " + a);
		}
		if (o.checkpoint == 0) o.checkpoint = 1;
		return o;
	}

	ModelInfo LoadModel(const std::string& dir) {
		ModelInfo model;
		std::string error;
		if (!casioemu::LoadModelInfoFromFolder(dir, model, nullptr, &error))
			Fail("cannot load model from " + dir + ": " + error);
		return model;
	}

	bool Standalone(const ModelInfo& model) {
		return casioemu::IsEpsFamily(model.hardware_id) || model.hardware_id == casioemu::HW_TI_MULTI_VIEW;
	}

	ModelInfo SelectModel(const std::string& directory, const Options& options) {
		auto model = LoadModel(directory);
		if (options.rom_override.empty()) return model;
		namespace fs = std::filesystem;
		// A CLI path is normally relative to the invoking directory. For
		// compatibility also accept a name within the selected model folder.
		fs::path selected = options.rom_override;
		std::error_code error;
		if (selected.is_relative() && !fs::is_regular_file(selected, error))
			selected = fs::path(directory) / selected;
		error.clear();
		if (!fs::is_regular_file(selected, error))
			Fail("cannot open ROM image: " + options.rom_override);
		model.rom_path = fs::absolute(selected).lexically_normal().string();
		return model;
	}

	uint64_t AddTicks(uint64_t base, uint64_t ticks) {
		if (ticks > std::numeric_limits<uint64_t>::max() - base)
			Fail("tick budget is too large");
		return base + ticks;
	}

	int CmdUnpack(const std::string& package, const std::string& out) {
		std::ifstream ifs(package, std::ios::binary);
		if (!ifs) Fail("cannot open " + package);
		RomPackage rp{};
		Binary::Read(ifs, rp);
		if (rp.IsEncrypted) {
			const char* password = std::getenv("CEMU_PKG_PASSWORD");
			if (!password) Fail("package is encrypted; set CEMU_PKG_PASSWORD");
			rp.Decrypt(password);
		}
		std::filesystem::create_directories(std::filesystem::path(out).parent_path());
		rp.ExtractTo(out);
		std::printf("%s -> %s (%s, hw %u, real_hardware %d)\n", package.c_str(), out.c_str(),
			rp.ModelInfo.model_name.c_str(), rp.ModelInfo.hardware_id, rp.ModelInfo.real_hardware);
		return 0;
	}

	int CmdInfo(const std::string& dir) {
		auto m = LoadModel(dir);
		std::printf("name          %s\n", m.model_name.c_str());
		std::printf("hardware_id   %u (%s)\n", m.hardware_id, casioemu::HardwareDisplayName(m.hardware_id));
		std::printf("real_hardware %d\n", m.real_hardware);
		std::printf("rom           %s\n", m.rom_path.c_str());
		std::printf("flash         %s\n", m.flash_path.c_str());
		std::printf("csr_mask      0x%X  u16 %d  large %d  sample %d\n", m.csr_mask, m.u16_mode, m.LARGE_model, m.is_sample_rom);
		std::printf("keys         ");
		for (auto& b : m.buttons)
			if (!b.keyname.empty()) std::printf(" %s", b.keyname.c_str());
		std::printf("\n");
		return 0;
	}

	// Owns an emulator and replays a deterministic key schedule. The schedule
	// is expressed in ticks so runs are reproducible across builds.
	class Session {
	public:
		Session(const std::string& dir, const Options& o, bool accept_standalone = false)
			: opts(o), model(SelectModel(dir, o)), standalone(Standalone(model)) {
			if (standalone && !accept_standalone)
				Fail("this command requires an nX-U8/U16 model; use run or engine-check for ePS and T4x");
			if (standalone && opts.scheduler)
				Fail("--scheduler applies only to nX-U8/U16");
			if (standalone && opts.interpreter == casioemu::CPU::Interpreter::Predecoded)
				Fail("--engine predecoded applies only to nX-U8/U16; use reference or jit");
			// Power-on RAM contents come from util::Random, and the CPU's
			// general registers are never initialised. Pin both down.
			util::Random::seed(kRandomSeed);
			emu = std::make_unique<Emulator>(model, false, true, dir);
			if (standalone) {
				emu->SetJitEnabled(opts.interpreter == casioemu::CPU::Interpreter::Jit);
				kbd = emu->chipset.QueryInterface<casioemu::IKeyboardAutomation>();
				if (kbd) kbd->SetMinimumPressFilter(false);
				BuildSchedule();
				return;
			}
			auto& cpu = emu->chipset.cpu;
			if (opts.interpreter) cpu.SetInterpreter(*opts.interpreter);
			if (opts.scheduler) emu->chipset.SetScheduler(*opts.scheduler);
			for (int i = 0; i < 16; ++i) {
				cpu.reg_r[i] = uint8_t(util::Random::uniform_uint32(0, 255));
				cpu.reg_cr[i] = uint8_t(util::Random::uniform_uint32(0, 255));
			}
			cpu.reg_ea = uint16_t(util::Random::uniform_uint32(0, 0xFFFF));
			// The reset interrupt taken on the first tick saves PC/CSR into LR/LCSR.
			cpu.reg_pc = uint16_t(util::Random::uniform_uint32(0, 0xFFFF) & ~1u);
			cpu.reg_csr = uint16_t(util::Random::uniform_uint32(0, 0xF));
			for (int i = 0; i < 4; ++i) {
				cpu.reg_elr[i] = uint16_t(util::Random::uniform_uint32(0, 0xFFFF));
				cpu.reg_ecsr[i] = uint16_t(util::Random::uniform_uint32(0, 0xF));
				if (i) cpu.reg_epsw[i] = uint8_t(util::Random::uniform_uint32(0, 255));
			}
			kbd = emu->chipset.QueryInterface<casioemu::IKeyboardAutomation>();
			if (kbd) kbd->SetMinimumPressFilter(false); // hold time is --hold ticks
			// The GUI drives LSCLK/EMUCLK peripherals from a 25 ms SDL timer when the
			// model does not emulate the real clock generator. Use the equivalent
			// emulated period so results don't depend on wall-clock time.
			if (!model.real_hardware)
				emulator_tick_period = std::max<uint64_t>(1, uint64_t(emu->cycles_per_second) * 25 / 1000);
			BuildSchedule();
		}

		uint64_t TotalTicks() const { return AddTicks(input_end, opts.ticks); }

		// Runs [tick, end). Returns false if the emulator paused itself.
		bool RunUntil(uint64_t end) {
			while (tick < end) {
				while (next_event < events.size() && events[next_event].tick == tick) {
					const auto& e = events[next_event++];
					if (kbd) kbd->PressCode(uint8_t(e.code), e.press);
				}
				if (emu->GetPaused()) return false;
				uint64_t boundary = end;
				if (next_event < events.size()) boundary = std::min(boundary, events[next_event].tick);
				if (emulator_tick_period)
					boundary = std::min(boundary, tick + emulator_tick_period - tick % emulator_tick_period);
				if (standalone) {
					emu->chipset.Run(boundary - tick);
					tick = boundary;
					if (emu->GetPaused()) return false;
					continue;
				}
				const auto consumed = emu->chipset.RunSlice(boundary - tick);
				tick += consumed;
				if (!consumed) return false;
				if (emulator_tick_period && tick % emulator_tick_period == 0)
					emu->chipset.EmulatorTick();
			}
			return true;
		}

		uint64_t tick = 0;
		Options opts;
		ModelInfo model;
		std::unique_ptr<Emulator> emu;
		const bool standalone;

	private:
		struct Event {
			uint64_t tick;
			int code;
			bool press;
		};
		void BuildSchedule() {
			uint64_t t = opts.boot;
			for (auto& name : opts.keys) {
				int code = -1;
				if (name.rfind("wait:", 0) == 0) {
					t = AddTicks(t, ParseU64(name.substr(5)));
					continue;
				}
				if (name.rfind("0x", 0) == 0) {
					const auto raw = ParseU64(name);
					if (raw > 255) Fail("key code must fit in one byte: " + name);
					code = int(raw); // raw KI/KO code, as in the model's button list
				}
				else {
					for (auto& b : model.buttons)
						if (b.keyname == name) code = b.kiko;
				}
				if (code < 0) Fail("model has no key named '" + name + "' (see `info`, or pass a 0x.. code)");
				if (!kbd) Fail("model has no keyboard automation interface");
				events.push_back({t, code, true});
				t = AddTicks(t, opts.hold);
				events.push_back({t, code, false});
				t = AddTicks(t, opts.gap);
			}
			input_end = t;
		}
		casioemu::IKeyboardAutomation* kbd = nullptr;
		std::vector<Event> events;
		size_t next_event = 0;
		uint64_t input_end = 0;
		uint64_t emulator_tick_period = 0;
	};

	// Writes the LCD as a binary PGM (dark pixels = ink) for eyeballing a run.
	void WriteScreen(Emulator& emu, const std::string& path) {
		if (path.empty()) return;
		auto* screen = emu.chipset.QueryInterface<casioemu::IScreenFrameProvider>();
		if (!screen) Fail("model has no screen frame provider");
		screen->UpdateFrameAlpha();
		const int w = screen->GetFrameWidth(), h = screen->GetFrameHeight();
		std::vector<uint8_t> rgba(size_t(w) * h * 4);
		screen->WriteFrameRgba(rgba.data(), 0, 0, 0);
		// Desktop builds compute the ink alpha on the screen's update thread
		// (only Emscripten does it here), so the frame may be blank. Fall back
		// to the primary display RAM plane of ClassWiz models: rows of 32
		// bytes at F800, most significant bit leftmost.
		bool ink = false;
		for (size_t i = 0; i < size_t(w) * h && !ink; ++i) ink = rgba[i * 4 + 3] != 0;
		if (!ink && w == 192 && h == 64 &&
			(emu.hardware_id == casioemu::HW_CLASSWIZ || emu.hardware_id == casioemu::HW_CLASSWIZ_II)) {
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x) {
					const auto byte = emu.chipset.mmu.ReadData(size_t(0xF800 + y * 32 + x / 8));
					rgba[(size_t(y) * w + x) * 4 + 3] = (byte >> (7 - x % 8)) & 1 ? 255 : 0;
				}
		}
		std::ofstream out(path, std::ios::binary);
		if (!out) Fail("cannot write " + path);
		out << "P5\n" << w << " " << h << "\n255\n";
		for (size_t i = 0; i < size_t(w) * h; ++i)
			out.put(char(255 - rgba[i * 4 + 3]));
	}

	std::string Snapshot(Emulator& emu) {
		std::ostringstream os(std::ios::binary);
		emu.chipset.SaveStateAll(os);
		return os.str();
	}

	uint64_t StateHash(Emulator& emu) {
		return HashBytes(Snapshot(emu));
	}

	uint64_t NativeCount(Emulator& emu) {
		return emu.chipset.Core().ExecutionCounters().native;
	}

	int CmdRun(const std::string& directory, const Options& options) {
		Session s(directory, options, true);
		const bool completed = s.RunUntil(s.TotalTicks());
		WriteScreen(*s.emu, options.screen_path);
		const auto pc = s.emu->chipset.Core().Debug().ProgramCounter();
		std::printf("%s model=%s pc_%s=0x%05x ticks=%llu state=%016llx native=%llu\n",
			completed ? "completed" : "stopped", s.model.model_name.c_str(),
			s.standalone ? "word" : "byte", pc, (unsigned long long)s.tick,
			(unsigned long long)StateHash(*s.emu), (unsigned long long)NativeCount(*s.emu));
		return completed ? 0 : 1;
	}

	int CmdStandaloneEngineCheck(const std::string& directory, const Options& options) {
		std::vector<uint64_t> reference;
		auto engine = options.interpreter.value_or(casioemu::CPU::Interpreter::Jit);
		if (engine == casioemu::CPU::Interpreter::Predecoded)
			Fail("--engine predecoded applies only to nX-U8/U16; use reference or jit");
		for (int pass = 0; pass < 2; ++pass) {
			auto opts = options;
			opts.interpreter = pass ? engine : casioemu::CPU::Interpreter::Reference;
			Session s(directory, opts, true);
			const auto total = s.TotalTicks();
			if (total / opts.checkpoint > 1000000)
				Fail("too many checkpoints; increase --checkpoint or reduce --ticks");
			size_t position = 0;
			while (s.tick < total) {
				const auto end = s.tick + std::min(opts.checkpoint, total - s.tick);
				if (!s.RunUntil(end))
					Fail("engine check: model stopped at tick " + std::to_string(s.tick));
				auto state = StateHash(*s.emu);
				state = Mix(state, s.emu->frame_cycle_remainder.load());
				state = Mix(state, s.emu->eps_timer1_cycle_remainder.load());
				const auto counters = s.emu->chipset.Core().ExecutionCounters();
				state = Mix(state, counters.instructions);
				state = Mix(state, counters.cycles);
				if (!pass) reference.push_back(state);
				else if (position >= reference.size() || reference[position] != state)
					Fail("engine check: machine state differs at tick " + std::to_string(s.tick));
				++position;
			}
			if (pass) {
				if (position != reference.size()) Fail("engine check: different tick budgets");
				std::printf("engine check passed: %zu checkpoints, native=%llu\n", position,
					(unsigned long long)NativeCount(*s.emu));
			}
		}
		return 0;
	}

	int CmdBench(const std::string& dir, const Options& o) {
		// Sessions share the process-wide util::Random engine, which peripherals
		// also draw from while running, so each pass is built right before it runs.
		uint64_t insns = 0;
		bool count_ok;
		uint64_t total;
		uint64_t counted_state;
		std::string counted_snapshot;
		{
			// Pass 1: count instructions (hook installed, not timed).
			Session counter(dir, o);
			total = counter.TotalTicks();
			on_instruction = [&](casioemu::CPU&, InstructionEventArgs&) { ++insns; };
			count_ok = counter.RunUntil(total);
			on_instruction = nullptr;
			counted_snapshot = Snapshot(*counter.emu);
			counted_state = HashBytes(counted_snapshot);
		}

		// Pass 2: plain timing, no hooks, no profiling.
		Session s(dir, o);
		auto t0 = std::chrono::steady_clock::now();
		const bool ok = s.RunUntil(total);
		double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		const auto timed_snapshot = Snapshot(*s.emu);
		const uint64_t final_state = HashBytes(timed_snapshot);
		WriteScreen(*s.emu, o.screen_path);
		const uint64_t ticks_run = s.tick;
		const unsigned cps = s.emu->cycles_per_second;
		s.emu.reset();

		// Pass 3: split CPU time from everything else.
		Session p(dir, o);
		casioemu::tick_profile::Clear();
		casioemu::tick_profile::enabled = true;
		const uint64_t tsc0 = casioemu::tick_profile::Now();
		const bool profile_ok = p.RunUntil(total);
		const uint64_t tsc_total = casioemu::tick_profile::Now() - tsc0;
		casioemu::tick_profile::enabled = false;
		if (!count_ok || !ok || !profile_ok) Fail("benchmark paused before completing its tick budget");
		const auto profiled_snapshot = Snapshot(*p.emu);
		const auto profiled_state = HashBytes(profiled_snapshot);
		if (counted_state != final_state || profiled_state != final_state) {
			std::fprintf(stderr, "state hashes: count=%016llx timed=%016llx profile=%016llx\n",
				(unsigned long long)counted_state, (unsigned long long)final_state, (unsigned long long)profiled_state);
			for (const auto* other : {&timed_snapshot, &profiled_snapshot}) {
				const auto n = std::min(counted_snapshot.size(), other->size());
				for (size_t i = 0, shown = 0; i < n && shown < 16; ++i)
					if (counted_snapshot[i] != (*other)[i]) {
						std::fprintf(stderr, "snapshot byte %zu: count=%02x other=%02x (size %zu/%zu)\n",
							i, uint8_t(counted_snapshot[i]), uint8_t((*other)[i]), counted_snapshot.size(), other->size());
						++shown;
					}
			}
			Fail("benchmark passes produced different final states");
		}

		namespace tp = casioemu::tick_profile;
		const double cpu_share = tsc_total ? double(tp::cpu_cycles + tp::batch_cycles - tp::sync_cycles) / double(tsc_total) : 0;
		const double sync_share = tsc_total ? double(tp::sync_cycles) / double(tsc_total) : 0;
		const double emulated_secs = double(ticks_run) / cps;
		std::printf("model            %s (hw %u, real_hardware %d)\n", p.model.model_name.c_str(), p.model.hardware_id, p.model.real_hardware);
		std::printf("ticks            %llu%s\n", (unsigned long long)ticks_run, ok ? "" : " (emulator paused early)");
		std::printf("instructions     %llu%s\n", (unsigned long long)insns, count_ok ? "" : " (paused early)");
		std::printf("ticks w/ insn    %llu (%.1f%% of ticks; the rest are HALT/STOP or clock gaps)\n",
			(unsigned long long)casioemu::tick_profile::cpu_calls, 100.0 * casioemu::tick_profile::cpu_calls / std::max<uint64_t>(1, p.tick));
		std::printf("wall time        %.3f s\n", secs);
		std::printf("ticks/s          %.2f M\n", ticks_run / secs / 1e6);
		std::printf("MIPS             %.2f\n", insns / secs / 1e6);
		std::printf("speed            %.1fx real time (%.2f emulated s at %u Hz)\n", emulated_secs / secs, emulated_secs, cps);
		std::printf("time in CPU      %.1f%% (instrumented estimate, incl. batched instructions; rest: clocks, peripherals, interrupts, driver)\n", 100 * cpu_share);
		std::printf("batch resyncs    %.1f%% (peripheral catch-up and deadline updates inside CPU batches)\n", 100 * sync_share);
		std::printf("state hash       %016llx\n", (unsigned long long)final_state);
		const auto stats = p.emu->chipset.GetScheduleStats();
		std::printf("idle ticks skipped %llu in %llu spans\n", (unsigned long long)stats.skipped_ticks,
			(unsigned long long)stats.idle_spans);
		std::printf("unbatched RUN    %llu ticks ineligible, %llu near an event, %llu in probe backoff\n",
			(unsigned long long)stats.run_ticks_ineligible, (unsigned long long)stats.run_ticks_near_event,
			(unsigned long long)stats.run_ticks_backoff);
		std::printf("CPU batches      %llu instructions in %llu batches, %llu bus syncs (+%llu owner-only), %llu interrupts accepted\n",
			(unsigned long long)stats.batch_instructions, (unsigned long long)stats.batch_spans,
			(unsigned long long)stats.batch_syncs, (unsigned long long)stats.batch_owner_syncs,
			(unsigned long long)stats.batch_interrupts);
		if (const auto* jit = p.emu->chipset.Jit()) {
			const auto& j = jit->Stats();
			std::printf("JIT              %llu blocks (%llu instructions, %llu native, %llu KiB code); ran %llu instructions in %llu block runs\n",
				(unsigned long long)j.blocks, (unsigned long long)j.block_insns, (unsigned long long)j.native_insns,
				(unsigned long long)(j.code_bytes / 1024), (unsigned long long)j.executed, (unsigned long long)j.runs);
			std::printf("JIT exits        %llu MMU slow-path accesses, %llu interpreted instructions, %llu flushes\n",
				(unsigned long long)j.slow_accesses, (unsigned long long)j.interpreted, (unsigned long long)j.flushes);
		}
		return 0;
	}

	uint64_t MixCpuState(uint64_t h, const casioemu::U8State& state) {
		for (auto value : state.r) h = Mix(h, value);
		for (auto value : state.cr) h = Mix(h, value);
		for (auto value : state.elr) h = Mix(h, value);
		for (auto value : state.ecsr) h = Mix(h, value);
		for (auto value : state.epsw) h = Mix(h, value);
		for (auto value : {state.pc, state.csr, state.sp, state.ea, state.dsr}) h = Mix(h, value);
		for (uint64_t value : {uint64_t(state.last_dsr), uint64_t(state.fetch_addition),
			uint64_t(state.cpu_run_stat), uint64_t(state.mi_blocked)}) h = Mix(h, value);
		return h;
	}

	std::string TimingState(Emulator& emu) {
		std::ostringstream os(std::ios::binary);
		emu.chipset.SaveTimingState(os);
		return os.str();
	}

	// Runs a workload with the event scheduler and no hooks (so CPU batches and
	// JIT blocks run as in the emulator), first with the predecoded interpreter,
	// then with the selected engine (default jit). CPU state and the serialized
	// machine state must agree at every --checkpoint ticks.
	int CmdEngineCheck(const std::string& dir, const Options& options) {
		if (Standalone(LoadModel(dir))) return CmdStandaloneEngineCheck(dir, options);
		struct Point { uint64_t tick, cpu, machine; };
		std::vector<Point> reference;
		const auto engine = options.interpreter.value_or(casioemu::CPU::Interpreter::Jit);
		std::string jit_summary;
		for (int pass = 0; pass < 2; ++pass) {
			Options o = options;
			o.scheduler = casioemu::Chipset::Scheduler::Events;
			o.interpreter = pass ? engine : casioemu::CPU::Interpreter::Predecoded;
			Session s(dir, o);
			const auto total = s.TotalTicks();
			size_t index = 0;
			bool ok = true;
			while (ok && s.tick < total) {
				ok = s.RunUntil(std::min(total, s.tick + o.checkpoint));
				const Point point{s.tick, MixCpuState(kFnvOffset, s.emu->chipset.cpu.CaptureState()), StateHash(*s.emu)};
				if (!pass) {
					reference.push_back(point);
					continue;
				}
				if (index >= reference.size()) Fail("engine check: the engine ran past the reference");
				const auto& r = reference[index++];
				if (r.tick != point.tick || r.cpu != point.cpu || r.machine != point.machine) {
					char text[200];
					std::snprintf(text, sizeof text, "engine mismatch at checkpoint %zu tick %llu: cpu %016llx/%016llx machine %016llx/%016llx",
						index - 1, (unsigned long long)r.tick, (unsigned long long)r.cpu, (unsigned long long)point.cpu,
						(unsigned long long)r.machine, (unsigned long long)point.machine);
					Fail(text);
				}
			}
			if (pass && index != reference.size()) Fail("engine check: the engine stopped early");
			if (pass) {
				const auto& stats = s.emu->chipset.GetScheduleStats();
				char text[320];
				std::snprintf(text, sizeof text, "%llu batched instructions", (unsigned long long)stats.batch_instructions);
				jit_summary = text;
				if (const auto* jit = s.emu->chipset.Jit()) {
					const auto& j = jit->Stats();
					std::snprintf(text, sizeof text, "; JIT %llu blocks, %llu/%llu instructions native, ran %llu instructions in %llu block runs",
						(unsigned long long)j.blocks, (unsigned long long)j.native_insns, (unsigned long long)j.block_insns,
						(unsigned long long)j.executed, (unsigned long long)j.runs);
					jit_summary += text;
				}
			}
		}
		std::printf("engine check passed: %zu checkpoints, %s\n", reference.size(), jit_summary.c_str());
		return 0;
	}

	int CmdScheduleCheck(const std::string& dir, const Options& options) {
		struct Checkpoint {
			uint64_t tick, instructions, events, machine, cpu;
			std::string timing;
			bool operator==(const Checkpoint&) const = default;
		};
		std::vector<Checkpoint> reference;
		uint64_t accelerated_ticks = 0, batched_ticks = 0, batch_spans = 0, batch_instructions = 0, batch_syncs = 0;
		for (auto scheduler : {casioemu::Chipset::Scheduler::Tick, casioemu::Chipset::Scheduler::Events}) {
			auto o = options;
			o.scheduler = scheduler;
			Session session(dir, o);
			// Exercise CPU batches although the hooks below observe every instruction.
			session.emu->chipset.SetObservedBatches(true);
			uint64_t instructions = 0, events = kFnvOffset;
			on_instruction = [&](casioemu::CPU& cpu, InstructionEventArgs& e) {
				++instructions;
				events = Mix(events, session.emu->chipset.GetScheduleStats().ticks);
				events = Mix(events, e.pc_before);
				events = MixCpuState(events, cpu.CaptureState());
			};
			on_interrupt = [&](casioemu::Chipset&, InterruptEventArgs& e) {
				events = Mix(events, session.emu->chipset.GetScheduleStats().ticks);
				events = Mix(events, uint64_t{0x1000000} | e.index);
			};
			// Deliberately cross clock/prescaler periods and externally scheduled
			// input boundaries with differently sized slices, including tiny ones.
			constexpr uint64_t sizes[] = {1, 2, 127, 128, 129, 1023, 8191, 65536, 17, 4096};
			size_t checkpoint = 0;
			while (session.tick < session.TotalTicks()) {
				const auto end = session.tick + std::min(sizes[checkpoint % std::size(sizes)], session.TotalTicks() - session.tick);
				if (!session.RunUntil(end)) Fail("scheduler check paused before its budget");
				Checkpoint actual{session.tick, instructions, events, StateHash(*session.emu),
					MixCpuState(kFnvOffset, session.emu->chipset.cpu.CaptureState()), TimingState(*session.emu)};
				if (scheduler == casioemu::Chipset::Scheduler::Tick) {
					reference.push_back(std::move(actual));
				}
				else if (checkpoint >= reference.size() || actual != reference[checkpoint]) {
					if (checkpoint < reference.size()) {
						const auto& expected = reference[checkpoint];
						std::fprintf(stderr, "scheduler fields: insns %llu/%llu events %llx/%llx machine %llx/%llx cpu %llx/%llx timing sizes %zu/%zu\n",
							(unsigned long long)expected.instructions, (unsigned long long)actual.instructions,
							(unsigned long long)expected.events, (unsigned long long)actual.events,
							(unsigned long long)expected.machine, (unsigned long long)actual.machine,
							(unsigned long long)expected.cpu, (unsigned long long)actual.cpu, expected.timing.size(), actual.timing.size());
						for (size_t i = 0; i < std::min(expected.timing.size(), actual.timing.size()); ++i)
							if (expected.timing[i] != actual.timing[i])
								std::fprintf(stderr, "timing byte %zu: %02x/%02x\n", i, uint8_t(expected.timing[i]), uint8_t(actual.timing[i]));
					}
					Fail("scheduler mismatch at checkpoint " + std::to_string(checkpoint) + " tick " + std::to_string(session.tick));
				}
				++checkpoint;
			}
			on_instruction = nullptr;
			on_interrupt = nullptr;
			if (scheduler == casioemu::Chipset::Scheduler::Events) {
				const auto& stats = session.emu->chipset.GetScheduleStats();
				accelerated_ticks = stats.skipped_ticks;
				batched_ticks = stats.batched_ticks;
				batch_spans = stats.batch_spans;
				batch_instructions = stats.batch_instructions;
				batch_syncs = stats.batch_syncs;
			}
		}
		std::printf("scheduler check passed: %zu checkpoints, %llu idle ticks skipped, %llu CPU ticks in %llu batches (%llu instructions, %llu bus syncs)\n",
			reference.size(), (unsigned long long)accelerated_ticks, (unsigned long long)batched_ticks,
			(unsigned long long)batch_spans, (unsigned long long)batch_instructions, (unsigned long long)batch_syncs);
		return 0;
	}

	// Registers synced for their owner only inside CPU batches
	// (MMURegion::sync_owner). A program at 1:2000 (scratch ROM space, as in
	// jit-check) uses BCD registers and commands and display RAM in batches,
	// starts a BCD macro inside a batch (it then steps only when its registers
	// are accessed), polls while the macro runs, and writes a command during a
	// macro, which stops the CPU until the macro ends. The event scheduler, with the
	// predecoded interpreter and with the JIT, must match the reference
	// scheduler at every checkpoint. Returns the checkpoints compared.
	size_t CheckOwnerSync(const std::string& dir) {
		using casioemu::Chipset;
		using casioemu::CPU;
		constexpr uint16_t kCsr = 1, kPc = 0x2000;
		constexpr size_t kCodeOffset = 0x10000 + kPc;
		struct Pass {
			Chipset::Scheduler scheduler;
			CPU::Interpreter engine;
		};
		std::vector<std::string> reference;
		for (const auto pass : {Pass{Chipset::Scheduler::Tick, CPU::Interpreter::Predecoded},
				 Pass{Chipset::Scheduler::Events, CPU::Interpreter::Predecoded},
				 Pass{Chipset::Scheduler::Events, CPU::Interpreter::Jit}}) {
			Options o;
			o.scheduler = pass.scheduler;
			o.interpreter = pass.engine;
			Session session(dir, o);
			auto& chip = session.emu->chipset;
			auto& cpu = chip.cpu;
			chip.Tick(); // Accept the initial reset.
			uint16_t ram = 0;
			for (uint32_t address = 0x8000; address < 0xF000 && !ram; address += uint32_t(casioemu::MMU::PageSize)) {
				const auto* page = chip.mmu.PageAt(address);
				if (page && page->write) ram = uint16_t(address);
			}
			if (!ram) Fail("owner sync check: no RAM page in data segment 0");
			// Defined operands for the macros.
			for (uint16_t reg = 0; reg < 4; ++reg)
				for (uint16_t i = 0; i < 12; ++i) chip.mmu.WriteData(0xF480 + 0x20 * reg + i, uint8_t(0x11 * (reg + 1) + i));

			std::vector<uint16_t> code;
			const auto mov = [&](int r, uint8_t imm) { code.push_back(uint16_t(r << 8 | imm)); };
			const auto st = [&](int r, uint16_t address) { code.push_back(uint16_t(0x9011 | r << 8)); code.push_back(address); };
			const auto ld = [&](int r, uint16_t address) { code.push_back(uint16_t(0x9010 | r << 8)); code.push_back(address); };
			// BC cond, target: the displacement counts words after the branch.
			const auto bc = [&](int cond, size_t target) {
				code.push_back(uint16_t(0xC000 | cond << 8 | uint8_t(int(target) - int(code.size()) - 1)));
			};
			// BCD command and register traffic.
			mov(0, 0x12); st(0, 0xF480); // BCDREGA
			mov(1, 0x34); st(1, 0xF4A0); // BCDREGB
			mov(2, 0x04); st(2, 0xF400); // BCDCMD: A += B
			ld(3, 0xF480); ld(4, 0xF410); // result, BCDFLG
			st(3, ram); st(4, uint16_t(ram + 1));
			// Display RAM.
			st(3, 0xF800); st(4, 0xF801);
			// A macro started inside a batch.
			mov(5, 3); st(5, 0xF404); // BCDMCN
			mov(5, 2); st(5, 0xF405); // BCDMCR: multiply
			// Poll until it ends, counting.
			mov(6, 0);
			const auto poll = code.size();
			code.push_back(0x1601); // ADD R6, #1
			ld(7, 0xF405);
			code.push_back(0x7700); // CMP R7, #0
			bc(8, poll); // BC NE
			st(6, uint16_t(ram + 2));
			// A command written while a macro runs stops the CPU until it ends.
			mov(5, 2); st(5, 0xF405);
			st(2, 0xF400);
			ld(3, 0xF480); st(3, uint16_t(ram + 3));
			// Forever: ALU work, BCD reads and display writes.
			const auto loop = code.size();
			code.push_back(0x1801); // ADD R8, #1
			ld(9, 0xF480);
			st(8, 0xF802);
			st(9, uint16_t(ram + 4));
			bc(14, loop); // BC AL
			if (chip.rom_data.size() < kCodeOffset + 2 * code.size()) Fail("owner sync check: ROM too small for the scratch code");
			for (size_t i = 0; i < code.size(); ++i) {
				chip.rom_data[kCodeOffset + 2 * i] = uint8_t(code[i]);
				chip.rom_data[kCodeOffset + 2 * i + 1] = uint8_t(code[i] >> 8);
			}
			chip.InvalidateCode();
			cpu.reg_csr = kCsr;
			cpu.reg_pc = kPc;
			cpu.cpu_run_stat = true;
			chip.run_mode = Chipset::RM_RUN;

			size_t checkpoint = 0;
			const auto capture = [&] {
				std::ostringstream os(std::ios::binary);
				chip.SaveStateAll(os);
				chip.SaveTimingState(os);
				Binary::Write(os, chip.GetScheduleStats().ticks);
				Binary::Write(os, MixCpuState(kFnvOffset, cpu.CaptureState()));
				auto value = os.str();
				if (pass.scheduler == Chipset::Scheduler::Tick) reference.push_back(std::move(value));
				else if (checkpoint >= reference.size() || value != reference[checkpoint]) {
					size_t at = 0;
					if (checkpoint < reference.size())
						while (at < value.size() && at < reference[checkpoint].size() && value[at] == reference[checkpoint][at]) ++at;
					Fail("owner sync mismatch at checkpoint " + std::to_string(checkpoint) +
						(pass.engine == CPU::Interpreter::Jit ? " (jit)" : " (predecoded)") + ", byte " + std::to_string(at) +
						" of " + std::to_string(value.size()) + ", pc " + std::to_string(cpu.reg_pc.raw));
				}
				++checkpoint;
			};
			// Uneven slices put checkpoints inside batches, macros and stalls.
			for (int i = 0; i < 160; ++i) {
				const uint64_t size = uint64_t{1} << (i % 13);
				if (chip.RunSlice(size) != size) Fail("owner sync check: slice not consumed");
				capture();
			}
			if (pass.scheduler == Chipset::Scheduler::Events) {
				const auto& stats = chip.GetScheduleStats();
				if (!stats.batch_instructions || !stats.batch_owner_syncs)
					Fail("owner sync check: no batched owner-only accesses");
			}
		}
		return reference.size();
	}

	int CmdScheduleUnit(const std::string& dir) {
		std::vector<std::string> reference;
		for (auto scheduler : {casioemu::Chipset::Scheduler::Tick, casioemu::Chipset::Scheduler::Events}) {
			Options o;
			o.scheduler = scheduler;
			Session session(dir, o);
			auto& chip = session.emu->chipset;
			auto& cpu = chip.cpu;
			chip.Tick(); // Accept the initial reset before forcing a standby mode.
			cpu.cpu_run_stat = false;
			size_t checkpoint = 0;
			const auto capture = [&] {
				std::ostringstream os(std::ios::binary);
				chip.SaveStateAll(os);
				chip.SaveTimingState(os);
				Binary::Write(os, chip.GetScheduleStats().ticks);
				Binary::Write(os, MixCpuState(kFnvOffset, cpu.CaptureState()));
				auto value = os.str();
				if (scheduler == casioemu::Chipset::Scheduler::Tick) reference.push_back(std::move(value));
				else if (checkpoint >= reference.size() || value != reference[checkpoint]) {
					size_t at = 0;
					if (checkpoint < reference.size())
						while (at < value.size() && at < reference[checkpoint].size() && value[at] == reference[checkpoint][at]) ++at;
					Fail("scheduler boundary mismatch at case " + std::to_string(checkpoint) + ", byte " + std::to_string(at) +
						" of " + std::to_string(value.size()));
				}
				++checkpoint;
			};
			for (int code = 0; code <= 6; ++code) {
				for (bool low : {false, true}) {
					chip.mmu.WriteData(0xf00a, uint8_t((code << 4) | int(low)));
					chip.mmu.WriteData(0xf006, 0xff);
					chip.mmu.WriteData(0xf007, 0x07);
					chip.mmu.WriteData(0xf020, 3);
					chip.mmu.WriteData(0xf021, 0);
					chip.mmu.WriteData(0xf024, uint8_t((low ? 0 : 8) | code)); // LS/HS prescalers.
					chip.mmu.WriteData(0xf025, 1);
					chip.Halt();
					for (uint64_t size : {0, 1, 2, 7, 127, 128, 129, 1024, 8192}) {
						if (chip.RunSlice(size) != size) Fail("scheduler did not consume boundary-test budget");
						capture();
					}
					chip.mmu.WriteData(0xf00d, 0); // Pending HTBR reset/forced edge.
					chip.mmu.WriteData(0xf00c, 0); // Pending LTBR reset/forced edge.
					chip.RunSlice(129);
					capture();
					chip.Stop();
					chip.RunSlice(4097);
					capture();
				}
			}
			// Level-sensitive external input must keep reasserting requests, even
			// with interrupt masks clear. It cannot be treated as a one-shot edge.
			chip.mmu.WriteData(0xf018, 0xaa);
			chip.Halt();
			chip.RunSlice(17);
			capture();
			chip.mmu.WriteData(0xf018, 0);
			chip.MaskableInterrupts[0].SetEnabled(true);
			chip.MaskableInterrupts[0].TryRaise();
			chip.isMIBlocked = true;
			cpu.reg_psw |= casioemu::CPU::PSW_MIE;
			chip.RunSlice(17);
			capture();
			chip.isMIBlocked = false;
			chip.RunSlice(17);
			capture();
			// A hook pause must stop on the same tick, with no unused budget charged.
			cpu.cpu_run_stat = true;
			chip.run_mode = casioemu::Chipset::RM_RUN;
			const auto before = chip.GetScheduleStats().ticks;
			on_instruction = [](casioemu::CPU&, InstructionEventArgs& e) { e.should_break = true; };
			const auto consumed = chip.RunSlice(4096);
			on_instruction = nullptr;
			if (!session.emu->GetPaused() || !consumed || consumed >= 4096 ||
				chip.GetScheduleStats().ticks - before != consumed) Fail("scheduler failed hook-pause accounting");
			capture();
		}
		// A stopped real-clock machine with no LSCLK source has no internal
		// event. Verify a huge budget advances in one span, with unchanged state.
		Options o;
		Session stopped(dir, o);
		if (stopped.model.real_hardware) {
			auto& chip = stopped.emu->chipset;
			chip.Tick();
			chip.Stop();
			chip.RunSlice(1); // Settle keyboard edge tracking.
			const auto timing = TimingState(*stopped.emu);
			const auto machine = Snapshot(*stopped.emu);
			const auto before = chip.GetScheduleStats();
			constexpr uint64_t huge = uint64_t{1} << 32;
			if (chip.RunSlice(huge) != huge || chip.GetScheduleStats().skipped_ticks - before.skipped_ticks != huge ||
				chip.GetScheduleStats().idle_spans - before.idle_spans != 1 || TimingState(*stopped.emu) != timing ||
				Snapshot(*stopped.emu) != machine) Fail("stopped clock batching failed");
		}
		const auto owner_checkpoints = CheckOwnerSync(dir);
		std::printf("scheduler boundary checks passed: %zu cases, owner-sync program %zu checkpoints x2\n",
			reference.size(), owner_checkpoints);
		return 0;
	}

	int CmdTrace(const std::string& dir, const std::string& out_path, const Options& o) {
		Session s(dir, o);
		std::ofstream out(out_path);
		if (!out) Fail("cannot write " + out_path);
		out << "# cemu_headless trace v" << (o.full_state ? 2 : 1) << "\n";
		out << "# model " << s.model.model_name << " hw " << s.model.hardware_id << "\n";
		out << "# columns: insn tick pc cpu_hash [snapshot_hash]\n";

		uint64_t insns = 0, h = kFnvOffset, checkpoints = 0;
		bool want_state = false;
		on_instruction = [&](casioemu::CPU& cpu, InstructionEventArgs& e) {
			// Fold the architectural state after each instruction into the hash.
			uint64_t regs = 0;
			for (int i = 0; i < 8; ++i) regs |= uint64_t(uint8_t(cpu.reg_r[i])) << (i * 8);
			h = Mix(h, regs);
			regs = 0;
			for (int i = 0; i < 8; ++i) regs |= uint64_t(uint8_t(cpu.reg_r[i + 8])) << (i * 8);
			h = Mix(h, regs);
			h = Mix(h, (uint64_t(e.pc_after) << 32) | (uint64_t(uint16_t(cpu.reg_sp)) << 16) | uint16_t(cpu.reg_ea));
			h = Mix(h, (uint64_t(uint8_t(cpu.reg_psw)) << 24) | (uint64_t(uint8_t(cpu.reg_dsr)) << 16) | uint16_t(cpu.reg_lr));
			if (o.full_state) {
				// Extend v1 without hashing struct padding or changing its goldens.
				const auto state = cpu.CaptureState();
				for (auto value : state.r) h = Mix(h, value);
				for (auto value : state.cr) h = Mix(h, value);
				for (auto value : state.elr) h = Mix(h, value);
				for (auto value : state.ecsr) h = Mix(h, value);
				for (auto value : state.epsw) h = Mix(h, value);
				h = Mix(h, state.pc); h = Mix(h, state.csr);
				h = Mix(h, state.sp); h = Mix(h, state.ea); h = Mix(h, state.dsr);
				h = Mix(h, state.last_dsr); h = Mix(h, state.fetch_addition);
				h = Mix(h, state.cpu_run_stat); h = Mix(h, state.mi_blocked);
			}
			if (insns >= o.detail_from && insns < o.detail_to) {
				char line[256];
				int n = std::snprintf(line, sizeof line, "D %llu t=%llu pc=%05X->%05X psw=%02X sp=%04X ea=%04X dsr=%02X lr=%X:%04X r=",
					(unsigned long long)insns, (unsigned long long)s.tick, e.pc_before, e.pc_after,
					uint8_t(cpu.reg_psw), uint16_t(cpu.reg_sp), uint16_t(cpu.reg_ea), uint8_t(cpu.reg_dsr),
					uint16_t(cpu.reg_lcsr), uint16_t(cpu.reg_lr));
				for (int i = 0; i < 16 && n < 240; ++i) n += std::snprintf(line + n, sizeof line - n, "%02X", uint8_t(cpu.reg_r[i]));
				out << line << "\n";
			}
			++insns;
			if (insns % o.checkpoint == 0) {
				char line[160];
				std::snprintf(line, sizeof line, "C %llu %llu %05X %016llx",
					(unsigned long long)insns, (unsigned long long)s.tick, e.pc_after, (unsigned long long)h);
				out << line;
				if (o.state_every && ++checkpoints % o.state_every == 0) want_state = true;
				else out << "\n";
			}
		};

		// State hashing must happen between ticks, not inside the hook.
		const uint64_t total = s.TotalTicks();
		bool ok = true;
		while (s.tick < total && ok) {
			ok = s.RunUntil(s.tick + 1);
			if (want_state) {
				char buf[40];
				std::snprintf(buf, sizeof buf, " %016llx\n", (unsigned long long)StateHash(*s.emu));
				out << buf;
				want_state = false;
			}
		}
		on_instruction = nullptr;
		WriteScreen(*s.emu, o.screen_path);
		char line[200];
		std::snprintf(line, sizeof line, "E %llu %llu %016llx %016llx%s\n", (unsigned long long)insns,
			(unsigned long long)s.tick, (unsigned long long)h, (unsigned long long)StateHash(*s.emu), ok ? "" : " paused");
		out << line;
		std::printf("%s", line);
		return ok ? 0 : 1;
	}

	int CmdDiff(const std::string& a, const std::string& b) {
		std::ifstream fa(a), fb(b);
		if (!fa) Fail("cannot open " + a);
		if (!fb) Fail("cannot open " + b);
		std::string la, lb;
		uint64_t line = 0;
		std::string last_good;
		while (true) {
			bool ea = !std::getline(fa, la), eb = !std::getline(fb, lb);
			++line;
			if (ea && eb) {
				std::printf("identical (%llu lines)\n", (unsigned long long)line - 1);
				return 0;
			}
			if (ea != eb || la != lb) {
				if (!la.empty() && la[0] == '#' && !lb.empty() && lb[0] == '#') continue;
				std::printf("first difference at line %llu\n", (unsigned long long)line);
				std::printf("  last equal: %s\n", last_good.c_str());
				std::printf("  %s: %s\n", a.c_str(), ea ? "<eof>" : la.c_str());
				std::printf("  %s: %s\n", b.c_str(), eb ? "<eof>" : lb.c_str());
				std::printf("rerun both with --detail <last equal insn>:<diverging insn> to see each instruction\n");
				return 1;
			}
			if (!la.empty() && la[0] != '#') last_good = la;
		}
	}

	void Usage(FILE* out) {
		std::fprintf(out,
			"usage: cemu_headless <command> [options]\n"
			"  cemu_headless help [command]\n"
			"  cemu_headless run <model-dir> [--rom FILE] [--engine reference|jit] [--ticks N] [--boot N]\n"
			"  cemu_headless unpack <file.package> <out-dir>   (password from CEMU_PKG_PASSWORD)\n"
			"  cemu_headless info   <model-dir>\n"
			"  cemu_headless bench  <model-dir> [--ticks N] [--boot N] [--keys a,b] [--hold N] [--gap N]\n"
			"  cemu_headless trace  <model-dir> <out.trace> [run options] [--checkpoint N] [--state-every N] [--detail A:B]\n"
			"  cemu_headless diff   <a.trace> <b.trace>\n"
			"  cemu_headless core-check <u8-model-dir> <scratch-dir> [--jit|--rom-formats]\n"
			"  cemu_headless u8-check <u8-model-dir>\n"
            "  cemu_headless debug-check <u8-model-dir>\n"
			"  cemu_headless mmu-check <u8-model-dir>...\n"
			"  cemu_headless schedule-check <u8-model-dir> [run options]\n"
			"  cemu_headless schedule-unit <u8-model-dir>\n"
			"  cemu_headless engine-check <model-dir> [run options] [--checkpoint N]\n"
			"  cemu_headless jit-check <u8-model-dir> [--group alu|shift|mem|branch|all] [--iterations N] [--seed S] [--length N] [--quiet]\n"
			"  cemu_headless abs-check <u8-model-dir> [--omf <file.abs>] [--omf-nodbg <file.abs>] [--srec <file.srec>] [--elf <file.abs>]\n"
			"  Run options: --rom FILE, --ticks N, --boot N, --engine reference|predecoded|jit, --keys LIST, --hold N, --gap N, --screen FILE\n"
			"  nX-only: --engine predecoded, --scheduler tick|events; trace also accepts --full-state.\n"
			"  ROM format is detected automatically. The model, not the ROM extension, chooses the CPU.\n");
	}

	int Help(const std::string& cmd) {
		if (cmd.empty()) { Usage(stdout); return 0; }
		if (cmd == "run" || cmd == "engine-check" || cmd == "bench" || cmd == "trace") {
			std::printf("usage: cemu_headless %s <model-dir>%s [run options]%s\n",
				cmd.c_str(), cmd == "trace" ? " <out.trace>" : "",
				cmd == "trace" ? " [trace options]" : cmd == "engine-check" ? " [--checkpoint N]" : "");
			std::puts("  --rom FILE     raw .bin, LAPIS .abs/.elf, or Intel HEX as supported by the model\n"
				"  --boot N       ticks before the first key; --ticks N after input finishes\n"
				"  --keys LIST    model key names, 0xNN button codes, or wait:N; --hold N; --gap N\n"
				"  --engine NAME  reference or jit; nX also accepts predecoded\n"
				"  --scheduler MODE  nX-only tick or events; --screen FILE  for run/bench/trace");
			if (cmd == "bench" || cmd == "trace") std::puts("  This command requires an nX-U8/U16 model; use run for ePS/T4x.");
			if (cmd == "trace") std::puts("  --checkpoint N, --state-every N, --detail A:B, --full-state");
			if (cmd == "engine-check") std::puts("  Compare --engine (default jit) every --checkpoint ticks. Baseline: nX predecoded or standalone reference.");
			return 0;
		}
		if (cmd == "core-check" || cmd == "abs-check" || cmd == "debug-check" ||
			cmd == "jit-check" || cmd == "mmu-check" || cmd == "u8-check" ||
			cmd == "schedule-check" || cmd == "schedule-unit" || cmd == "info" || cmd == "unpack" || cmd == "diff") {
			Usage(stdout);
			return 0;
		}
		Fail("unknown command '" + cmd + "'; see --help");
	}
} // namespace

int main(int argc, char** argv) {
	if (argc < 2) { Usage(stderr); return 2; }
	std::string cmd = argv[1];
	if (cmd == "-h" || cmd == "--help") return Help({});
	if (cmd == "help" && argc <= 3) return Help(argc == 3 ? argv[2] : "");
	if (argc == 3 && (std::string_view(argv[2]) == "--help" || std::string_view(argv[2]) == "-h"))
		return Help(cmd);
	if (argc < 3) Fail("missing arguments for '" + cmd + "'; see '" + cmd + " --help'");
	try {
		if (cmd == "debug-check" && argc == 3) return CheckU8Debug(argv[2]);
		if (cmd == "u8-check" && argc == 3) return CheckU8Interpreter(argv[2]);
		if (cmd == "mmu-check") return CheckMmuLayout(std::vector<std::string>(argv + 2, argv + argc));
		if (cmd == "jit-check") return CheckU8Jit(std::vector<std::string>(argv + 2, argv + argc));
		if (cmd == "abs-check") return CheckAbsSupport(std::vector<std::string>(argv + 2, argv + argc));
		if (cmd == "core-check" && (argc == 4 || argc == 5)) {
			const std::string_view suite = argc == 5 ? argv[4] : "";
			if (suite == "--rom-formats") return CheckAbsSupport({argv[2]});
			if (!suite.empty() && suite != "--jit") Fail("core-check expects --jit or --rom-formats");
			const int result = CheckCpuCoreAdapters(argv[2], argv[3]);
			if (result || suite.empty()) return result;
			const auto scratch = std::filesystem::path(argv[3]);
			if (int jit = CheckStandaloneIntegration((scratch / "jit").string())) return jit;
			return CheckJitDebuggerIntegration((scratch / "debugger").string());
		}
		if (cmd == "run") return CmdRun(argv[2], ParseOptions(argc, argv, 3));
		if (cmd == "unpack" && argc == 4) return CmdUnpack(argv[2], argv[3]);
		if (cmd == "info" && argc == 3) return CmdInfo(argv[2]);
		if (cmd == "bench") return CmdBench(argv[2], ParseOptions(argc, argv, 3));
		if (cmd == "schedule-check") return CmdScheduleCheck(argv[2], ParseOptions(argc, argv, 3));
		if (cmd == "engine-check") return CmdEngineCheck(argv[2], ParseOptions(argc, argv, 3));
		if (cmd == "schedule-unit" && argc == 3) return CmdScheduleUnit(argv[2]);
		if (cmd == "trace" && argc >= 4) return CmdTrace(argv[2], argv[3], ParseOptions(argc, argv, 4));
		if (cmd == "diff" && argc == 4) return CmdDiff(argv[2], argv[3]);
	}
	catch (const std::exception& e) {
		Fail(e.what());
	}
	Fail("unknown command or wrong arguments for '" + cmd + "'; see --help");
}
