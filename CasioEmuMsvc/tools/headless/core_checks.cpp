// Integration checks for the P1 wiring. Synthetic standalone ROMs exercise
// adapters against the existing engines without requiring proprietary ROMs.
#include "Chipset/Chipset.hpp"
#include "Chipset/CPU.hpp"
#include "Chipset/MMU.hpp"
#include "Chipset/T4xCore.hpp"
#include "Chipset/ePSCpu.h"
#include "Emulator.hpp"
#include "ModelConfig.h"
#include "Ext/Random.hpp"
#include "Gui/Hooks.h"
#include "Chipset/U8Jit.hpp"
#define _NO_FUND_API
#include "Plugin/PluginApi.h"
#undef _NO_FUND_API
extern PluginApi* g_pluginapi;
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>

namespace {
using namespace casioemu;

void Check(bool condition, const char* message) {
	if (!condition) throw std::runtime_error(message);
}

template<class T> std::string Save(T& machine) {
	std::ostringstream out(std::ios::binary);
	machine.SaveState(out);
	return out.str();
}

std::string SaveMachine(Emulator& emu) {
	std::ostringstream out(std::ios::binary);
	emu.chipset.SaveStateAll(out);
	return out.str();
}

void RestoreMachine(Emulator& emu, const std::string& bytes) {
	std::istringstream in(bytes, std::ios::binary);
	emu.chipset.LoadStateAll(in);
	Check(bool(in), "valid snapshot restore failed");
}

void CheckSnapshot(Emulator& emu, size_t memory_address) {
	auto& debug = emu.chipset.Core().Debug();
	const auto saved = SaveMachine(emu);
	debug.WriteData(memory_address, debug.ReadData(memory_address) ^ 1);
	RestoreMachine(emu, saved);
	Check(SaveMachine(emu) == saved, "snapshot round trip changed bytes");
	if (emu.chipset.Core().TransactionalState() || emu.chipset.epscpu) {
		bool rejected = false;
		try { RestoreMachine(emu, saved.substr(0, saved.size() - 1)); }
		catch (const std::exception&) { rejected = true; }
		Check(rejected, "truncated snapshot accepted");
		Check(SaveMachine(emu) == saved, "failed restore changed machine state");
	}
}

ModelInfo SyntheticModel(HardwareId hardware, const std::string& rom_name) {
	ModelInfo model{};
	model.hardware_id = hardware;
	model.model_name = "P1 synthetic core check";
	model.real_hardware = true;
	model.rom_path = rom_name;
	if (hardware == HW_TI_MULTI_VIEW) model.status_indicators.push_back({});
	return model;
}

void CheckEps(const std::filesystem::path& scratch, HardwareId hardware, bool ice) {
	std::vector<uint8_t> rom(0x20000, 0); // NOPs, packed little endian.
	rom[0x18000] = 0x34; rom[0x18001] = 0x12; // Outside the executed range.
	const auto filename = "eps-" + std::to_string(hardware) + ".bin";
	std::ofstream file(scratch / filename, std::ios::binary);
	file.write(reinterpret_cast<const char*>(rom.data()), rom.size()); file.close();
	Check(bool(file), "cannot write synthetic EPS ROM");
	auto model = SyntheticModel(hardware, filename);
	if (ice) {
		model.extra["ice_timer_scheduling"] = "true";
		model.extra["timer1_source_hz"] = "2563"; // deliberately fractional division
	}
	Emulator emu(model, false, true, scratch.string());
	auto& adapter = emu.chipset.Core();
	auto& debug = adapter.Debug();
	Check(emu.tick_thread == nullptr, "headless emulator started a worker");
	Check(adapter.ResetBeforeStartup() && debug.HasExecutionControl(), "wrong EPS capabilities");
	ePSCPU direct(FindHardwareDescriptor(hardware)->eps_variant);
	direct.SetPortBInput(0, 0); direct.SetPortCInput(0, 0);
	direct.SetIceTimerScheduling(ice);
	if (ice) direct.SetTimerCycleDivisor((emu.cycles_per_second + emu.eps_timer1_source_hz / 2) / emu.eps_timer1_source_hz);
	Check(direct.LoadRom(rom, Eps6800RomFormat::PackedLittleEndian), "direct EPS ROM load failed");
	direct.Reset();
	Check(Save(adapter) == Save(direct), "EPS reset/snapshot layout changed");
	uint64_t total = 0, expected_frames = 0;
	for (auto budget : {0u, 1u, 3998u, 1u, 8001u, 3977u, 4007u}) {
		emu.chipset.Run(budget);
		total += budget;
		while (expected_frames < total / 4000) {
			const auto frame = ++expected_frames;
			const auto source = emu.eps_timer1_source_hz;
			const auto hz = emu.cycles.cycles_per_second;
			const auto timer = (frame * 4000 * source / hz) - ((frame - 1) * 4000 * source / hz);
			Check(!direct.RunFrame(static_cast<uint32_t>(timer)), "direct EPS unexpectedly stopped");
		}
		Check(Save(adapter) == Save(direct), "EPS budget/frame execution differs from direct core");
		Check(emu.frame_cycle_remainder == total % 4000, "EPS frame remainder differs");
		Check(emu.eps_timer1_cycle_remainder == expected_frames * 4000 * emu.eps_timer1_source_hz % emu.cycles.cycles_per_second,
			"EPS timer remainder differs");
	}
	Check(emu.chipset.epscpu->DebugSnapshot().instruction_count > 0, "EPS test executed no instructions");
	debug.WriteData(0x100, 0x5a);
	Check(emu.chipset.mmu.ReadData(0x100) == 0x5a, "legacy EPS memory read broken");
	emu.chipset.mmu.WriteData(0x100, 0xa5);
	Check(debug.ReadData(0x100) == 0xa5, "legacy EPS memory write broken");
	Check(emu.chipset.mmu.ReadCode(0x18000) == 0x1234 && debug.ReadCode(0x18001) == 0x1234,
		"EPS byte/word code bridge broken");
	CheckSnapshot(emu, 0x100);
	const auto paused_state = Save(adapter);
	emu.SetPaused(true); emu.chipset.Run(17000);
	Check(Save(adapter) == paused_state && emu.frame_cycle_remainder == 0 && emu.eps_timer1_cycle_remainder == 0,
		"paused EPS consumed budget");
	emu.SetPaused(false);
	Check(debug.Request(DebugCommand::StepInto), "EPS step unsupported");
	emu.chipset.Run(4000);
	Check(emu.GetPaused() && debug.LastStop().reason == DebugStopReason::Step, "EPS step did not pause");
	Check(debug.Request(DebugCommand::Continue), "EPS continue unsupported");
	emu.SetPaused(false);
	// EPS checks execution breakpoints after executing the instruction.
	const auto next_pc = emu.chipset.epscpu->ProgramCounter() + 1;
	Check(debug.ConfigureExecutionBreakpoint({next_pc}), "EPS breakpoint rejected");
	Check(debug.ExecutionBreakpoints().size() == 1, "EPS breakpoint not visible");
	emu.chipset.Run(4000);
	Check(emu.GetPaused() && debug.LastStop().reason == DebugStopReason::ExecutionBreakpoint, "EPS breakpoint did not pause");
	debug.RemoveExecutionBreakpoint(next_pc);
	MemoryBreakpoint point{0x100};
	Check(debug.AddMemoryBreakpoint(point) && debug.MemoryBreakpoints().size() == 1, "EPS memory breakpoint rejected");
	Check(debug.RemoveMemoryBreakpoint(0x100, false), "EPS memory breakpoint removal failed");
	adapter.Reset(); emu.SetPaused(false); adapter.Break(); emu.chipset.Tick();
	Check(emu.GetPaused(), "EPS break did not pause");
	std::string error;
	const auto before_invalid = SaveMachine(emu);
	Check(!adapter.ReloadRom({1}, error) && !error.empty() && SaveMachine(emu) == before_invalid, "EPS invalid ROM reload changed state");
	Check(emu.chipset.ReloadRom(error) && error.empty(), "EPS valid ROM reload failed");
	emu.SetPaused(false); emu.SetClockSpeed(1);
	const auto callback_before = emu.chipset.epscpu->DebugSnapshot().instruction_count;
	emu.TimerCallback();
	const uint64_t elapsed = uint64_t(emu.cycles.cycles_per_second) * emu.timer_interval / 1000;
	Check(emu.cycles.cycles_emulated == elapsed && emu.frame_cycle_remainder == elapsed % 4000 &&
		emu.chipset.epscpu->DebugSnapshot().instruction_count - callback_before == elapsed / 4000 * 4000,
		"EPS TimerCallback budget incorrect");
	unsigned hook_calls = 0;
	on_core_instruction = [&](Chipset& sender, InstructionEventArgs& args) {
		Check(&sender == &emu.chipset && args.pc_after == args.pc_before + 1, "wrong EPS shared hook sender/PC");
		++hook_calls; args.should_break = true;
	};
	debug.Request(DebugCommand::Continue); emu.SetPaused(false); emu.chipset.Run(4000);
	on_core_instruction = nullptr;
	Check(hook_calls == 1 && emu.GetPaused() && debug.LastStop().reason == DebugStopReason::Hook,
		"EPS shared instruction hook did not stop exactly once");
	std::cout << "PASS EPS " << hardware << (ice ? " independent timer" : " legacy timer") << '\n';
}

void CheckT4x(const std::filesystem::path& scratch) {
	std::vector<uint8_t> rom(0x20000, 0); // NOPs
	rom[0x1ff00] = 0x34; rom[0x1ff01] = 0x12; // Beyond the 20ms callback's NOP range.
	std::ofstream file(scratch / "t4x.bin", std::ios::binary);
	file.write(reinterpret_cast<const char*>(rom.data()), rom.size()); file.close();
	Check(bool(file), "cannot write synthetic T4x ROM");
	Emulator emu(SyntheticModel(HW_TI_MULTI_VIEW, "t4x.bin"), false, true, scratch.string());
	auto& adapter = emu.chipset.Core();
	auto& debug = adapter.Debug();
	Check(debug.ReadCode(0x1ff00) == 0x1234 && debug.ReadCode(0x1ff01) == 0x1234,
		"T4x byte/word code bridge broken");
	T4xCore direct;
	Check(direct.LoadRom(rom), "direct T4x ROM load failed"); direct.Reset();
	uint64_t total = 0, frames = 0;
	for (auto budget : {0u, 1u, 998u, 1u, 2001u, 977u, 1007u}) {
		emu.chipset.Run(budget); total += budget;
		while (frames < total / 1000) { direct.RunBatch(T4xCore::InstructionsPerMillisecond); ++frames; }
		Check(Save(*emu.chipset.t4x) == Save(direct), "T4x budget execution differs from direct core");
		Check(emu.frame_cycle_remainder == total % 1000, "T4x frame remainder differs");
	}
	Check(emu.chipset.t4x->Snapshot().instructions == frames * T4xCore::InstructionsPerMillisecond, "T4x instruction budget differs");
	CheckSnapshot(emu, 0x100);
	const auto saved = SaveMachine(emu);
	emu.SetPaused(true); emu.chipset.Run(99000);
	Check(SaveMachine(emu) == saved && emu.frame_cycle_remainder == 0, "paused T4x consumed budget");
	Check(debug.Request(DebugCommand::StepInto), "T4x step unsupported");
	Check(emu.chipset.StepTiMultiView(), "T4x legacy step failed");
	Check(debug.LastStop().reason == DebugStopReason::Step, "T4x step did not stop");
	emu.SetPaused(false); // Legacy T4x auto-continue when unpausing.
	Check(!debug.LastStop().stopped(), "T4x unpause did not continue");
	Check(!debug.Request(DebugCommand::RunToAddress, 0x10000), "T4x accepted overflowing PC");
	const auto pc = emu.chipset.t4x->ProgramCounter();
	Check(debug.ConfigureExecutionBreakpoint({pc}), "T4x breakpoint rejected");
	emu.chipset.Run(1000);
	Check(emu.GetPaused() && debug.LastStop().reason == DebugStopReason::ExecutionBreakpoint, "T4x breakpoint did not pause");
	debug.RemoveExecutionBreakpoint(pc);
	MemoryBreakpoint point{0x100};
	Check(debug.AddMemoryBreakpoint(point) && debug.MemoryBreakpoints().size() == 1, "T4x memory breakpoint rejected");
	Check(debug.RemoveMemoryBreakpoint(0x100, false), "T4x memory breakpoint removal failed");
	adapter.Reset(); emu.SetPaused(false); adapter.Break();
	Check(emu.GetPaused(), "T4x break did not pause");
	std::string error;
	const auto before_invalid = SaveMachine(emu);
	Check(!adapter.ReloadRom({1}, error) && !error.empty() && SaveMachine(emu) == before_invalid, "T4x invalid ROM reload changed state");
	Check(emu.chipset.ReloadRom(error) && error.empty(), "T4x valid ROM reload failed");
	emu.SetPaused(false); emu.SetClockSpeed(1);
	emu.TimerCallback();
	const uint64_t elapsed = uint64_t(emu.cycles.cycles_per_second) * emu.timer_interval / 1000;
	Check(emu.chipset.t4x->Snapshot().instructions == elapsed / 1000 * T4xCore::InstructionsPerMillisecond,
		"T4x TimerCallback budget incorrect");
	adapter.Reset();
	emu.chipset.t4x->WriteCodeWord(0, 0x5005); // LD R0,#5
	emu.chipset.t4x->SetPc(0);
	unsigned hook_calls = 0, writes = 0;
	on_core_instruction = [&](Chipset& sender, InstructionEventArgs& args) {
		Check(&sender == &emu.chipset && args.pc_before == 0 && args.pc_after == 1, "wrong T4x shared hook sender/PC");
		++hook_calls; args.should_break = true;
	};
	on_core_memory_write = [&](Chipset&, MemoryEventArgs& args) {
		if (args.offset == 0) { ++writes; args.handled = true; }
	};
	emu.SetPaused(false); emu.chipset.Run(1000);
	on_core_instruction = nullptr; on_core_memory_write = nullptr;
	Check(hook_calls == 1 && writes == 1 && emu.chipset.t4x->Snapshot().reg[0] == 0 &&
		emu.GetPaused() && debug.LastStop().reason == DebugStopReason::Hook, "T4x shared hooks or memory override failed");
	std::cout << "PASS T4x\n";
}

// Run the same settings path as the desktop. Unlike the core-only tests,
// this checks the chipset scheduler, adapter-owned hook dispatchers, budget
// remainders and a live JIT -> interpreter -> JIT switch.
void CheckStandaloneSwitch(const std::filesystem::path& scratch, HardwareId hardware) {
	const bool t4 = hardware == HW_TI_MULTI_VIEW;
	const std::vector<uint16_t> loop = t4
		? std::vector<uint16_t>{0x5011, 0x4091, 0x3c10, 0x0801, 0x3840, 0xf001}
		: std::vector<uint16_t>{0x4300, 0x4e01, 0x2180, 0x4a01, 0x1380, 0x0c80, 0x7481, 0xc003};
	std::vector<uint8_t> rom(0x20000);
	for (size_t i = 0; i < loop.size(); ++i) {
		rom[2 * i] = static_cast<uint8_t>(loop[i]);
		rom[2 * i + 1] = static_cast<uint8_t>(loop[i] >> 8);
	}
	const auto filename = "jit-" + std::to_string(hardware) + ".bin";
	std::ofstream file(scratch / filename, std::ios::binary);
	file.write(reinterpret_cast<const char*>(rom.data()), rom.size()); file.close();
	Check(bool(file), "cannot create synthetic JIT test image");
	auto run = [&](bool enable) {
		util::Random::seed(123);
		Emulator emu(SyntheticModel(hardware, filename), false, true, scratch.string());
		Check(emu.chipset.Core().SupportsJit() == StandaloneJit::Supported(), "wrong JIT capability");
		auto stats = [&] { return t4 ? emu.chipset.t4x->JitStats() : emu.chipset.epscpu->JitStats(); };
		std::vector<std::string> states;
		auto record = [&] {
			Check(!emu.GetPaused(), "unexpected CPU stop");
			states.push_back(t4 ? Save(*emu.chipset.t4x) : Save(*emu.chipset.epscpu));
			states.push_back(std::to_string(emu.frame_cycle_remainder.load()));
			if (!t4) {
				const auto snap = emu.chipset.epscpu->DebugSnapshot();
				states.push_back(std::to_string(snap.instruction_count));
				states.push_back(std::to_string(snap.cycle_count));
			}
		};
		emu.SetJitEnabled(enable);
		for (auto budget : {1u, 998u, 1u, 3000u, 8401u}) {
			emu.chipset.Run(budget);
			record();
		}
		const auto warm = stats();
		Check(!warm.compile_failures, "JIT failed to compile via Emulator");
		Check((warm.native_instructions > 0) == (enable && StandaloneJit::Supported()),
			"Emulator JIT setting did not reach active CPU");
		emu.SetJitEnabled(false);
		emu.chipset.Run(4000);
		record();
		Check(stats().native_instructions == warm.native_instructions, "JIT still executing while off");
		emu.SetJitEnabled(enable);
		std::string trace;
		on_core_memory_write = [&](Chipset& sender, MemoryEventArgs& args) {
			Check(&sender == &emu.chipset, "wrong memory hook sender");
			trace += std::to_string(args.offset) + ":" + std::to_string(args.value) + ";";
		};
		try { emu.chipset.Run(4000); }
		catch (...) { on_core_memory_write = nullptr; throw; }
		on_core_memory_write = nullptr;
		Check(!trace.empty(), "JIT skipped subscribed memory observer");
		states.push_back(std::move(trace));
		record();
		emu.chipset.Run(8000);
		record();
		const auto end = stats();
		if (enable && StandaloneJit::Supported())
			Check(end.native_instructions > warm.native_instructions && !end.compile_failures,
				"did not resume JIT after observer removal");
		if (enable) std::cout << "Adapter hardware=" << hardware << " native="
			<< end.native_instructions << " interpreter=" << end.interpreted << '\n';
		return states;
	};
	const auto expected = run(false);
	Check(expected == run(true), "integrated JIT execution differs from interpreter");
}

void InitU8(Emulator& emu) {
	auto& cpu = emu.chipset.cpu;
	for (auto& reg : cpu.reg_r) reg = uint8_t{0};
	for (auto& reg : cpu.reg_cr) reg = uint8_t{0};
	for (auto& reg : cpu.reg_elr) reg = uint16_t{0};
	for (auto& reg : cpu.reg_ecsr) reg = uint16_t{0};
	for (auto& reg : cpu.reg_epsw) reg = uint8_t{0};
	cpu.reg_ea = uint16_t{0}; cpu.reg_pc = uint16_t{0}; cpu.reg_csr = uint16_t{0};
}

void CheckU8(const std::string& directory) {
	ModelInfo model{};
	std::string error;
	Check(LoadModelInfoFromFolder(directory, model, nullptr, &error), "cannot load U8 test model");
	Check(!IsEpsFamily(model.hardware_id) && model.hardware_id != HW_TI_MULTI_VIEW, "U8 check requires U8 model");
	util::Random::seed(123);
	Emulator ticks(model, false, true, directory); InitU8(ticks);
	for (unsigned i = 0; i < 25000; ++i) ticks.chipset.Tick();
	const auto expected = SaveMachine(ticks);
	util::Random::seed(123);
	Emulator budgets(model, false, true, directory); InitU8(budgets);
	for (auto budget : {0u, 1u, 999u, 7001u, 16999u}) budgets.chipset.Run(budget);
	Check(SaveMachine(budgets) == expected, "U8 budget execution differs from individual ticks");
	Check(!budgets.chipset.Core().ResetBeforeStartup(), "wrong U8 startup order");
	auto& debug = budgets.chipset.Core().Debug();
	Check(debug.HasExecutionControl(), "U8 debugger not connected");
	Check(debug.ReadCode(0) == budgets.chipset.mmu.ReadCode(0), "U8 code memory changed");
	CheckSnapshot(budgets, 0x9000);
	const auto paused = SaveMachine(budgets);
	budgets.SetPaused(true); budgets.chipset.Run(2000);
	Check(SaveMachine(budgets) == paused, "paused U8 consumed budget");
	std::cout << "PASS U8 ticks/budgets/state\n";
}

// util::Random maps engine output like MSVC's uniform_int_distribution, so
// seeded sequences (power-on RAM, headless traces) are the same with every
// standard library. Only an MSVC build can compare the two.
void CheckPortableRandom() {
#ifdef _MSC_VER
	constexpr uint64_t seed = 0x52414E44;
	std::mt19937_64 reference(seed), ranges(7), wide_reference(seed + 1), wide_got(seed + 1);
	util::Random::seed(seed);
	for (int round = 0; round < 20000; ++round) {
		const uint32_t a = uint32_t(ranges()), b = uint32_t(ranges());
		const std::pair<uint32_t, uint32_t> cases[] = {{0, 255}, {0, 0xFFFF}, {0, 0xF}, {0, 999}, {5, 5},
			{0, 0xFFFFFFFF}, {std::min(a, b), std::max(a, b)}, {0, a | 1}};
		for (const auto& [lo, hi] : cases)
			Check(std::uniform_int_distribution<uint32_t>(lo, hi)(reference) == util::Random::uniform_uint32(lo, hi),
				"util::Random::uniform_uint32 differs from MSVC's distribution");
		uint8_t byte;
		util::Random::fillRandomBytes(&byte, 1);
		Check(std::uniform_int_distribution<int>(0, 255)(reference) == byte,
			"util::Random::fillRandomBytes differs from MSVC's distribution");
		// Wide ranges exercise the redraw below the threshold.
		const uint64_t wide = (ranges() | (uint64_t{1} << 63)) + uint64_t(round);
		Check(std::uniform_int_distribution<uint64_t>(0, wide - 1)(wide_reference) == util::Random::below(wide_got, wide),
			"util::Random::below differs from MSVC's distribution");
		Check(wide_got == wide_reference, "util::Random::below consumed a different number of draws");
	}
	std::cout << "PASS portable random (matches MSVC uniform_int_distribution)\n";
#else
	std::cout << "SKIP portable random comparison (needs an MSVC build)\n";
#endif
}

std::vector<uint8_t> EncodeWords(std::initializer_list<uint16_t> words) {
	std::vector<uint8_t> bytes;
	for (auto w : words) {
		bytes.push_back(uint8_t(w));
		bytes.push_back(uint8_t(w >> 8));
	}
	return bytes;
}

void SaveImage(const std::filesystem::path& path, const std::vector<uint8_t>& image) {
	std::ofstream out(path, std::ios::binary);
	out.write(reinterpret_cast<const char*>(image.data()), image.size());
	Check(bool(out), "cannot write synthetic fixture");
}

struct BindPluginModel {
	explicit BindPluginModel(Emulator& current) : previous(m_emu) { m_emu = &current; }
	~BindPluginModel() { m_emu = previous; }
	Emulator* previous;
};

void CheckWarmStandaloneDebugger(const std::filesystem::path& scratch, HardwareId hardware) {
	const bool t4 = hardware == HW_TI_MULTI_VIEW;
	const auto rom_name = "debug-" + std::to_string(hardware) + ".bin";
	auto image = t4 ? EncodeWords({0x5011, 0x8093, 0x5022, 0xf000})
		: EncodeWords({0x4e01, 0x2180, 0x4e02, 0xc000});
	image.resize(0x20000, 0);
	SaveImage(scratch / rom_name, image);
	auto run = [&](bool enable) {
		util::Random::seed(7);
		Emulator emu(SyntheticModel(hardware, rom_name), false, true, scratch.string());
		BindPluginModel binding(emu);
		auto& chip = emu.chipset;
		auto& dbg = chip.Core().Debug();
		auto* transport = g_pluginapi->QueryInterface<IMMU>();
		auto* protocol = g_pluginapi->QueryInterface<IDebugger>();
		const auto stats = [&] { return t4 ? chip.t4x->JitStats() : chip.epscpu->JitStats(); };
		const auto count = [&] { return t4 ? chip.t4x->Snapshot().instructions : chip.epscpu->DebugSnapshot().instruction_count; };
		const auto set_pc = [&](uint32_t pc) {
			if (t4) chip.t4x->SetPc(static_cast<uint16_t>(pc));
			else chip.epscpu->SetPC(pc);
		};
		const unsigned observed = t4 ? 1 : 0x0a;
		const unsigned watched = t4 ? 0x109 : hardware == HW_EPS9500 ? 0x100 : 0x80;
		std::vector<std::string> states;
		auto record = [&] { states.push_back(SaveMachine(emu)); states.push_back(std::to_string(count())); };
		auto drive = [&] {
			emu.SetPaused(false);
			chip.Run(4000);
		};
		const auto stop = [&](DebugStopReason reason, uint32_t address, uint64_t instructions) {
			const auto got = dbg.LastStop();
			if (!emu.GetPaused() || got.reason != reason || dbg.ProgramCounter() != address ||
				got.program_counter != address || got.instruction_count != instructions)
				throw std::runtime_error("debug boundary hardware=" + std::to_string(hardware) +
					" reason=" + std::to_string(int(got.reason)) + " pc=" + std::to_string(got.program_counter) +
					" count=" + std::to_string(got.instruction_count) + " expected reason/pc/count=" +
					std::to_string(int(reason)) + "/" + std::to_string(address) + "/" + std::to_string(instructions));
			record();
		};
		emu.SetJitEnabled(enable);
		chip.Run(8000);
		auto warm = stats();
		Check((warm.native_instructions > 0) == (enable && StandaloneJit::Supported()), "cold debugger fixture");
		set_pc(0);
		auto n = count();
		Check(dbg.ConfigureExecutionBreakpoint({2}), "install breakpoint in hot sequence");
		drive();
		stop(DebugStopReason::ExecutionBreakpoint, 2, n + 2);
		Check(dbg.RemoveExecutionBreakpoint(2), "remove execution breakpoint");
		set_pc(0);
		n = count();
		Check(dbg.ConfigureExecutionBreakpoint({0}), "install entry breakpoint");
		drive();
		stop(DebugStopReason::ExecutionBreakpoint, 0, n);
		Check(dbg.ConfigureExecutionBreakpoint({2}), "install second breakpoint");
		Check(dbg.Continue(true), "continue from hot entry");
		drive();
		stop(DebugStopReason::ExecutionBreakpoint, 2, n + 2);
		dbg.RemoveExecutionBreakpoint(0);
		dbg.RemoveExecutionBreakpoint(2);
		Check(dbg.AddMemoryBreakpoint({watched, true}), "add write watchpoint");
		dbg.WriteData(watched, 0);
		set_pc(0);
		n = count();
		Check(dbg.Continue(true), "continue to write watchpoint");
		drive();
		stop(DebugStopReason::MemoryBreakpoint, 2, n + 2);
		const auto mem_stop = dbg.LastStop();
		Check(mem_stop.memory_address == watched && mem_stop.memory_write && dbg.ReadData(watched) != 0,
			"watchpoint lost completed write");
		Check(dbg.RemoveMemoryBreakpoint(watched, true), "remove write watchpoint");

		set_pc(0);
		n = count();
		unsigned callbacks = 0;
		on_core_instruction = [&](Chipset& caller, InstructionEventArgs& args) {
			Check(&caller == &chip && args.pc_before == 0 && args.pc_after == 1, "hook order");
			++callbacks;
			Check(dbg.ProgramCounter() == 1 && dbg.ReadData(observed) == 1, "observer cannot inspect completed op");
			const auto before = count();
			chip.Run(10000);
			chip.Tick();
			Check(count() == before, "guest ran recursively from an instruction hook");
			emu.SetPaused(true);
			protocol->WriteCode(2, t4 ? EncodeWords({0x8097}) : EncodeWords({0x4e07}));
			Check(transport->ReadCode(2) == (t4 ? 0x8097 : 0x4e07), "plugin code write did not reach guest fetch");
			on_core_instruction = {}; // Safe to detach from inside the call.
			args.should_break = true;
		};
		try { drive(); } catch (...) { on_core_instruction = {}; throw; }
		on_core_instruction = {};
		Check(callbacks == 1, "hook failed to stop at the first boundary");
		stop(DebugStopReason::Hook, 1, n + 1);
		Check(dbg.Request(DebugCommand::StepInto), "request single step through edited code");
		drive();
		stop(DebugStopReason::Step, 2, n + 2);
		Check(dbg.ReadData(t4 ? watched : observed) == 7, "single-step executed stale code");

		const auto call = t4 ? EncodeWords({0x9004, 0x5012, 0xf001, 0, 0x501b, 0x0300})
			: EncodeWords({0x0030, 4, 0x4e02, 0xc002, 0x4e0b, 0x2bfe});
		protocol->WriteCode(0, call);
		set_pc(0);
		n = count();
		Check(dbg.Request(DebugCommand::StepOver), "request step over");
		drive();
		const auto return_pc = t4 ? 1u : 2u;
		stop(DebugStopReason::StepOver, return_pc, n + 3);
		Check(dbg.ReadData(observed) == 11, "step-over did not execute callee exactly once");
		set_pc(0);
		n = count();
		Check(dbg.Request(DebugCommand::StepInto), "step into call");
		drive();
		stop(DebugStopReason::Step, 4, n + 1);
		Check(dbg.Request(DebugCommand::StepOut), "step out of call");
		drive();
		stop(DebugStopReason::StepOut, return_pc, n + 3);

		// Restore a complete state without restoring host code or changing the
		// independently edited ROM; the original image still reloads cleanly.
		const auto saved = SaveMachine(emu);
		RestoreMachine(emu, saved);
		Check(SaveMachine(emu) == saved, "restored different machine state");
		std::string error;
		Check(chip.ReloadRom(error), "reload original test image");
		Check(transport->ReadCode(0) == (t4 ? 0x5011 : 0x4e01), "reload kept patched bytes");
		drive();
		record();
		emu.SetJitEnabled(false);
		const auto off = stats();
		drive();
		record();
		Check(stats().native_instructions == off.native_instructions, "disabled mode still ran native code");
		emu.SetJitEnabled(enable);
		drive();
		record();
		if (enable && StandaloneJit::Supported()) {
			Check(stats().native_instructions > off.native_instructions, "failed to resume native mode");
			Check(stats().flushes > warm.flushes, "reset or edit did not invalidate native cache");
		}
		return states;
	};
	Check(run(false) == run(true), "debug integration diverged from the interpreter");
	std::cout << "PASS debugger and edits, hardware=" << hardware << "\n";
}

void CheckU8JitInvalidation(const std::filesystem::path& scratch) {
	std::vector<uint8_t> image(0x60000, 0);
	image[0] = 0x00; image[1] = 0x90;
	image[2] = 0x00; image[3] = 0x01; // Reset PC $0100.
	image[0x100] = 0x31; image[0x102] = 0xfe; image[0x103] = 0xce;
	SaveImage(scratch / "cwii.bin", image);
	util::Random::seed(7);
	auto model = SyntheticModel(HW_CLASSWIZ_II, "cwii.bin");
	model.csr_mask = 15; model.u16_mode = true;
	Emulator emu(model, false, true, scratch.string());
	BindPluginModel binding(emu);
	auto& chip = emu.chipset;
	auto* device = g_pluginapi->QueryInterface<IChipset>();
	auto* debugger = g_pluginapi->QueryInterface<IDebugger>();
	emu.SetJitEnabled(true);
	chip.Run(40000);
	Check(chip.cpu.reg_r[0].raw == 0x31, "U8 initial code");
	const auto* engine = chip.Jit();
	if (U8Jit::Supported()) Check(engine && engine->Stats().executed > 0, "U8 fixture never warmed");
	auto generation = chip.CodeGeneration();
	auto flushed = engine ? engine->Stats().flushes : 0;
	debugger->WriteCode(0x100, {0x67, 0x00});
	Check(chip.CodeGeneration() > generation, "ordinary debugger write failed to invalidate");
	chip.Run(40000);
	Check(chip.cpu.reg_r[0].raw == 0x67, "U8 patch reused stale native instruction");
	if (engine) Check(engine->Stats().flushes > flushed, "U8 cache never noticed code generation");
	auto* ptr = static_cast<uint8_t*>(device->GetRom());
	Check(ptr && chip.HasLegacyRomView(), "legacy plugin did not mark mutable ROM view");
	ptr[0x100] = 0x53;
	const auto before = engine ? engine->Stats().executed : 0;
	chip.Run(40000);
	Check(chip.cpu.reg_r[0].raw == 0x53, "legacy view live code not seen");
	if (engine) Check(engine->Stats().executed == before, "legacy mutable view kept stale native code");
	std::cout << "PASS U8 hot code edit and deoptimization for legacy plugin ROM view\n";

	// Original ClassWiz doesn't use the CWII event scheduler. Exercise its
	// ROM-map transition through the very same block engine one op at a time.
	if (!U8Jit::Supported()) return;
	image[0xff00] = 0x79;
	SaveImage(scratch / "cw.bin", image);
	Emulator cw(SyntheticModel(HW_CLASSWIZ, "cw.bin"), false, true, scratch.string());
	auto& w = cw.chipset;
	w.cpu.Debug().SetStackTracking(false);
	U8Jit translations(cw);
	U8JitContext ctx;
	w.cpu.reg_pc = uint16_t(0x100);
	Check(translations.Run(ctx, 1) == 1 && w.cpu.reg_r[0].raw == 0x31, "ClassWiz baseline mapping");
	w.remap = true;
	w.cpu.reg_pc = uint16_t(0x100);
	Check(translations.Run(ctx, 1) == 1 && w.cpu.reg_r[0].raw == 0x79 && translations.Stats().flushes,
		"ClassWiz mapping transition reused the old block");
	std::cout << "PASS U8 executable address remap\n";
}

} // namespace

int CheckStandaloneIntegration(const std::string& directory) {
	const auto scratch = std::filesystem::absolute(directory);
	Check(std::filesystem::create_directories(scratch), "pass a new directory for synthetic test files");
	for (const auto hardware : {casioemu::HW_EPS6800, casioemu::HW_EPS6009, casioemu::HW_EPS9500,
			casioemu::HW_EPS6800_W192, casioemu::HW_TI_MULTI_VIEW})
		CheckStandaloneSwitch(scratch, hardware);
	std::cout << "PASS Emulator::SetJitEnabled / Chipset::Run, all standalone CPU variants\n";
	return 0;
}

int CheckCpuCoreAdapters(const std::string& u8_directory, const std::string& scratch_directory) {
	const auto scratch = std::filesystem::absolute(scratch_directory);
	std::filesystem::create_directories(scratch);
	CheckPortableRandom();
	CheckU8(u8_directory);
	for (auto hardware : {casioemu::HW_EPS6800, casioemu::HW_EPS6009, casioemu::HW_EPS9500, casioemu::HW_EPS6800_W192}) {
		CheckEps(scratch, hardware, false);
		CheckEps(scratch, hardware, true);
	}
	CheckT4x(scratch);
	std::cout << "Core adapter checks passed\n";
	return 0;
}

// Local model workload, distinct from the U8-only schedule and trace tools.
// The reference and native passes use the same public model loader and budget
// scheduler as the desktop. Save only guest state, never a host JIT cache.
int CheckStandaloneModel(const std::string& directory, uint64_t frames) {
	Check(frames > 0 && frames <= 1000, "cpu-jit-model expects 1..1000 frames");
	casioemu::ModelInfo model{};
	std::string error;
	if (!casioemu::LoadModelInfoFromFolder(directory, model, nullptr, &error))
		throw std::runtime_error("cannot load model: " + error);
	const bool t4 = model.hardware_id == casioemu::HW_TI_MULTI_VIEW;
	Check(t4 || casioemu::IsEpsFamily(model.hardware_id), "use engine-check for nX-U8/U16");
	std::vector<std::string> expected;
	expected.reserve(static_cast<size_t>(frames));
	for (bool enable : {false, true}) {
		util::Random::seed(123);
		casioemu::Emulator emu(model, false, true, directory);
		emu.SetJitEnabled(enable);
		for (uint64_t frame = 0; frame < frames; ++frame) {
			emu.chipset.Run(t4 ? 1000 : 4000);
			Check(!emu.GetPaused(), "model stopped; check the ROM or debug hooks");
			auto data = t4 ? Save(*emu.chipset.t4x) : Save(*emu.chipset.epscpu);
			if (!t4) {
				const auto snap = emu.chipset.epscpu->DebugSnapshot();
				data += ":" + std::to_string(snap.instruction_count) + ":" + std::to_string(snap.cycle_count);
			}
			data += ":" + std::to_string(emu.frame_cycle_remainder.load()) + ":" +
				std::to_string(emu.eps_timer1_cycle_remainder.load());
			if (!enable) expected.push_back(std::move(data));
			else if (expected[frame] != data)
				throw std::runtime_error("standalone model mismatch after frame " + std::to_string(frame + 1));
		}
		if (enable) {
			const auto stats = t4 ? emu.chipset.t4x->JitStats() : emu.chipset.epscpu->JitStats();
			Check(!stats.compile_failures, "native code installation failed");
			std::cout << "PASS " << frames << " frames; native=" << stats.native_instructions
				<< " interpreter=" << stats.interpreted << " translations=" << stats.blocks << '\n';
			if (!stats.native_instructions)
				std::cout << "No native instructions executed: check host support and workload.\n";
		}
	}
	return 0;
}

int CheckJitDebuggerIntegration(const std::string& directory) {
	const auto scratch = std::filesystem::absolute(directory);
	Check(std::filesystem::create_directories(scratch), "pass a new directory for synthetic debugger images");
	for (auto hardware : {HW_EPS6800, HW_EPS6009, HW_EPS9500, HW_EPS6800_W192, HW_TI_MULTI_VIEW})
		CheckWarmStandaloneDebugger(scratch, hardware);
	CheckU8JitInvalidation(scratch);
	std::cout << "PASS cpu-jit-debug-check: breakpoint, step, watch, callback, cache, plugin APIs\n";
	return 0;
}
