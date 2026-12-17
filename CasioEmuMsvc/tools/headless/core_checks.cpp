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
