#include "ICpuCore.hpp"
#include "Chipset.hpp"
#include "CPU.hpp"
#include "U8Jit.hpp"
#include "MMU.hpp"
#include "T4xCore.hpp"
#include "ePSCpu.h"
#include "Emulator.hpp"
#include "Gui/Hooks.h"
#include "Logger.hpp"
#include "Peripheral/Peripheral.hpp"
#include "Peripheral/Screen.hpp"
#include <algorithm>
#include <exception>
#include <limits>
#include <type_traits>

namespace casioemu {

// The adapters own the standalone machines. Chipset's public pointers are
// compatibility aliases for GUI/plugins until P7, never separate owners.
class U8CpuCore final : public ICpuCore {
	Chipset& chip;
public:
	explicit U8CpuCore(Chipset& chip) : chip(chip) {}
	bool SupportsJit() const override { return U8Jit::Supported(); }
	void SetJitEnabled(bool enabled) override {
		const auto next = enabled ? CPU::Interpreter::Jit : CPU::Interpreter::Reference;
		if (chip.cpu.GetInterpreter() != next) {
			chip.InvalidateCode();
			chip.cpu.SetInterpreter(next);
		}
	}
	void SetupInternals() override { chip.SetupU8Internals(); }
	void Shutdown() override { chip.DestructClockGenerator(); chip.DestructInterruptSFR(); }
	void Reset() override { chip.ResetU8(); }
	void Break() override { chip.BreakU8(); }
	void Tick() override { chip.TickU8(); }
	void Run(uint64_t budget) override {
		chip.RunU8Slice(budget);
	}
	void SaveState(std::ostream& stream) override { chip.SaveU8State(stream); }
	void LoadState(std::istream& stream) override { chip.LoadU8State(stream); }
	bool TransactionalState() const override { return chip.emulator.hardware_id == HW_TI_MATH_PRINT; }
	bool ResetBeforeStartup() const override { return false; }
	bool ReloadRom(std::vector<uint8_t> data, std::string&) override {
		// ROMWindow direct pages point directly into chip.rom_data.data();
		// update in place without reallocating chip.rom_data.
		const size_t n = std::min(data.size(), chip.rom_data.size());
		std::copy_n(data.begin(), n, chip.rom_data.begin());
		if (n < chip.rom_data.size())
			std::fill(chip.rom_data.begin() + static_cast<std::ptrdiff_t>(n), chip.rom_data.end(), 0);
		return true;
	}
	CodePatch PatchCode(size_t address, std::span<const uint8_t> bytes) override {
		if (address >= chip.rom_data.size() || bytes.empty()) return CodePatch::Rejected;
		auto dst = chip.rom_data.begin() + static_cast<std::ptrdiff_t>(address);
		auto data = bytes.first(std::min(bytes.size(), chip.rom_data.size() - address));
		if (std::equal(data.begin(), data.end(), dst)) return CodePatch::Unchanged;
		std::copy(data.begin(), data.end(), dst);
		return CodePatch::Changed;
	}
	CpuExecutionCounters ExecutionCounters() const override {
		const auto* engine = chip.Jit();
		const auto* stats = engine ? &engine->Stats() : nullptr;
		return {chip.cpu.Debug().InstructionCounter(), chip.GetScheduleStats().ticks,
			stats ? stats->executed - std::min(stats->executed, stats->interpreted) : 0};
	}
	ICpuDebug& Debug() override { return chip.cpu.Debug(); }
	void OnPauseChanged(bool paused) override { if (!paused) chip.cpu.Debug().OnResume(); }

};

// Both standalone engines already implement CoreDebug.hpp. Keep their native
// debugger behavior, including address validation and breakpoint hit counters.
template<class Core>
class StandaloneCpuCore : public ICpuCore, public ICpuDebug {
protected:
	Chipset& chip;
	std::unique_ptr<Core> core;
	bool CanReplaceImage(const std::vector<uint8_t>& data, std::string& error) const {
		if (!chip.HasLegacyRomView() || data.size() == chip.rom_data.size()) return true;
		error = "a plug-in holds the legacy ROM view; reload requires an image of the same size";
		return false;
	}
	void ReplaceImage(std::vector<uint8_t> data) {
		// Stable backing store for native plug-ins which retain the old view.
		if (chip.HasLegacyRomView()) std::copy(data.begin(), data.end(), chip.rom_data.begin());
		else chip.rom_data = std::move(data);
	}
public:
	StandaloneCpuCore(Chipset& chip, Core* core) : chip(chip), core(core) {}
	bool SupportsJit() const override { return StandaloneJit::Supported(); }
	void SetJitEnabled(bool enabled) override { core->SetJitEnabled(enabled); }
	void Shutdown() override {}
	bool ResetBeforeStartup() const override { return true; }
	ICpuDebug& Debug() override { return *this; }
	bool HasExecutionControl() const override { return true; }
	uint32_t ProgramCounter() const override { return core->ProgramCounter(); }
	bool Continue(bool honor) override { core->RequestContinue(honor); return true; }
	uint64_t MemoryBreakpointsVersion() const override { return core->MemoryBreakpointsVersion(); }
	std::vector<MemoryBreakpointHit> MemoryBreakpointHits(uint32_t a, bool w) const override { return core->MemoryBreakpointHits(a, w); }
	DebugStop LastStop() const override { return core->LastDebugStop(); }
	bool Request(DebugCommand command, uint32_t address) override {
		switch (command) {
		case DebugCommand::Continue: core->RequestContinue(); return true;
		case DebugCommand::StepInto: core->RequestStepInto(); return true;
		case DebugCommand::StepOver: core->RequestStepOver(); return true;
		case DebugCommand::StepOut: return core->RequestStepOut();
		case DebugCommand::RunToAddress:
			if constexpr (std::is_same_v<Core, T4xCore>) {
				if (address > 0xffff) return false;
				core->RequestRunToAddress(static_cast<uint16_t>(address));
			}
			else core->RequestRunToAddress(address);
			return true;
		case DebugCommand::Cancel: core->CancelDebugRun(); return true;
		}
		return false;
	}
	bool ConfigureExecutionBreakpoint(const ExecutionBreakpoint& point) override { return core->ConfigureExecutionBreakpoint(point); }
	bool RemoveExecutionBreakpoint(uint32_t address) override { core->RemoveExecutionBreakpoint(address); return true; }
	std::vector<ExecutionBreakpoint> ExecutionBreakpoints() const override { return core->ExecutionBreakpointDetails(); }
	bool AddMemoryBreakpoint(const MemoryBreakpoint& point) override { return core->AddMemoryBreakpoint(point); }
	bool RemoveMemoryBreakpoint(uint32_t address, bool write) override { return core->RemoveMemoryBreakpoint(address, write); }
	std::vector<MemoryBreakpoint> MemoryBreakpoints() const override { return core->MemoryBreakpoints(); }
	uint8_t ReadData(size_t address, bool) override { return core->ReadDebugMemory(static_cast<uint32_t>(address)); }
	void WriteData(size_t address, uint8_t value, bool) override { core->WriteDebugMemory(static_cast<uint32_t>(address), value); }
};

class EpsCpuCore final : public StandaloneCpuCore<ePSCPU> {
	bool RunFrame(uint32_t timer_cycles = 0) {
		return chip.run_mode == Chipset::RM_RUN && core->RunFrame(timer_cycles);
	}
	void ClearRemainders() {
		chip.emulator.frame_cycle_remainder.store(0, std::memory_order_relaxed);
		chip.emulator.eps_timer1_cycle_remainder.store(0, std::memory_order_relaxed);
	}
public:
	explicit EpsCpuCore(Chipset& chip) : StandaloneCpuCore(chip, chip.epscpu) {}
	void SetupInternals() override { chip.SetupEpsInternals(); }
	void Reset() override {
		RaiseEvent(on_reset, chip);
		for (auto* peripheral : chip.peripherals) peripheral->Reset();
		core->Reset();
		chip.run_mode = Chipset::RM_RUN;
		chip.emulator.qr_code.Reset(false);
	}
	void Break() override {
		InterruptEventArgs args{};
		args.index = Chipset::INT_BREAK;
		RaiseEvent(on_brk, chip, args);
		if (!args.handled) core->RequestBreak();
	}
	void Tick() override {
		const std::lock_guard execution_lock(chip.emulator.access_mx);
		if (RunFrame()) chip.emulator.SetPaused(true);
	}
	void Run(uint64_t budget) override {
		auto& emu = chip.emulator;
		constexpr uint64_t frame_cycles = 4000;
		if (emu.GetPaused()) { ClearRemainders(); return; }
		emu.frame_cycle_remainder.fetch_add(budget, std::memory_order_relaxed);
		while (emu.frame_cycle_remainder.load(std::memory_order_relaxed) >= frame_cycles) {
			if (emu.GetPaused()) { ClearRemainders(); break; }
			uint32_t timer_cycles = 0;
			if (emu.eps_timer1_source_hz != 0) {
				const auto increment = frame_cycles * emu.eps_timer1_source_hz;
				const auto numerator = emu.eps_timer1_cycle_remainder.fetch_add(increment, std::memory_order_relaxed) + increment;
				timer_cycles = static_cast<uint32_t>(numerator / emu.cycles.cycles_per_second);
				emu.eps_timer1_cycle_remainder.store(numerator % emu.cycles.cycles_per_second, std::memory_order_relaxed);
			}
			if (RunFrame(timer_cycles)) { emu.SetPaused(true); ClearRemainders(); break; }
			emu.frame_cycle_remainder.fetch_sub(frame_cycles, std::memory_order_relaxed);
		}
	}
	void SaveState(std::ostream& stream) override { core->SaveState(stream); }
	void LoadState(std::istream& stream) override { core->LoadState(stream); }
	bool ReloadRom(std::vector<uint8_t> data, std::string& error) override {
		if (!CanReplaceImage(data, error)) return false;
		if (!core->LoadRom(data, core->RomFormat())) { error = "Invalid EPS6800 ROM image"; return false; }
		ReplaceImage(std::move(data)); return true;
	}
	CodePatch PatchCode(size_t address, std::span<const uint8_t> bytes) override {
		constexpr uint32_t flash_base = 0x18000; // ePS word address past on-chip ROM
		auto result = CodePatch::Rejected;
		for (size_t i = 0; i < bytes.size(); ++i) {
			const auto limit = std::numeric_limits<uint32_t>::max();
			if (address > limit || i > limit - address) break;
			const auto byte = address + i;
			const auto word_address = static_cast<uint32_t>(byte >> 1);
			const auto word = core->ReadCodeWord(word_address);
			const unsigned shift = unsigned(byte & 1u) * 8;
			const auto value = static_cast<uint16_t>((word & ~(0xFFu << shift)) | (unsigned(bytes[i]) << shift));
			if (!core->WriteCodeWord(word_address, value)) break;
			if (word != value) {
				if (word_address >= flash_base)
					core->WriteFlashImageWord(chip.flash_data, word_address - flash_base, value);
				else core->WriteRomImageWord(chip.rom_data, word_address, value);
				result = CodePatch::Changed;
			}
			else if (result == CodePatch::Rejected) result = CodePatch::Unchanged;
		}
		return result;
	}
	CpuExecutionCounters ExecutionCounters() const override {
		const auto debug = core->DebugSnapshot();
		return {debug.instruction_count, debug.cycle_count, core->JitStats().native_instructions};
	}
	uint16_t ReadCode(size_t address) override { return core->ReadCodeWord(static_cast<uint32_t>(address >> 1)); }
};

class T4xCpuCore final : public StandaloneCpuCore<T4xCore> {
public:
	explicit T4xCpuCore(Chipset& chip) : StandaloneCpuCore(chip, chip.t4x) {}
	void SetupInternals() override {
		if (!core->LoadRom(chip.rom_data)) PANIC("Invalid T4x ROM image\n");
		for (auto* peripheral : chip.peripherals) peripheral->Initialise();
	}
	void Reset() override {
		RaiseEvent(on_reset, chip);
		core->Reset();
		for (auto* peripheral : chip.peripherals) peripheral->Reset();
		chip.run_mode = Chipset::RM_RUN;
	}
	void Break() override { chip.emulator.SetPaused(true); }
	void Tick() override {
		const std::lock_guard execution_lock(chip.emulator.access_mx);
		if (chip.run_mode == Chipset::RM_RUN) Step(1);
	}
	bool Step(unsigned instructions) override {
		try {
			const bool began_paused = chip.emulator.GetPaused();
			T4xCore::InstructionHook instruction;
			T4xCore::FunctionHook function;
			T4xCore::MemoryHook memory;
			T4xCore::InterruptHook interrupt;
			if (on_core_instruction) instruction = [this, began_paused](uint32_t before, uint32_t after, uint8_t sp) {
				InstructionEventArgs args{before, after}; args.stack_pointer = sp;
				RaiseEvent(on_core_instruction, chip, args);
				return args.should_break || (!began_paused && chip.emulator.GetPaused());
			};
			if (on_core_memory_read || on_core_memory_write) memory = [this](uint32_t address, uint8_t& value, bool write) {
				MemoryEventArgs args{address, false, value};
				if (write) { RaiseEvent(on_core_memory_write, chip, args); }
				else { RaiseEvent(on_core_memory_read, chip, args); }
				value = args.value; return args.handled;
			};
			if (on_interrupt) interrupt = [this](uint8_t index) {
				InterruptEventArgs args{index}; RaiseEvent(on_interrupt, chip, args); return args.handled;
			};
			if (on_t4x_call_function || on_t4x_function_return || HasCoreFunctionHooks()) {
				function = [this, began_paused](const T4xCore::FunctionEvent& event) {
					StandaloneFunctionEventArgs args{{event.frame.pc, event.frame.lr}, event.registers, event.backtrace};
					RaiseCoreFunction(chip, args, event.call);
					if (event.call) { RaiseEvent(on_t4x_call_function, args); }
					else { RaiseEvent(on_t4x_function_return, args); }
					return !began_paused && chip.emulator.GetPaused();
				};
			}
			core->SetDebugHooks(std::move(instruction), std::move(memory), std::move(interrupt), std::move(function));
			core->RunBatch(instructions);
			if (core->LastDebugStop().stopped()) chip.emulator.SetPaused(true);
			return true;
		}
		catch (const std::exception& error) {
			logger::Info("[T4x] PC=%04X: %s\n", core->ProgramCounter(), error.what());
			chip.emulator.SetPaused(true); return false;
		}
	}
	void Run(uint64_t budget) override {
		auto& emu = chip.emulator;
		if (emu.GetPaused()) { emu.frame_cycle_remainder.store(0); return; }
		const auto total = emu.frame_cycle_remainder.load() + budget;
		emu.frame_cycle_remainder.store(total % 1000);
		for (uint64_t i = 0; i < total / 1000 && !emu.GetPaused(); ++i)
			if (chip.run_mode == Chipset::RM_RUN) Step(T4xCore::InstructionsPerMillisecond);
		if (emu.GetPaused()) emu.frame_cycle_remainder.store(0);
	}
	void OnPauseChanged(bool paused) override {
		if (!paused && core->LastDebugStop().stopped()) core->RequestContinue();
	}
	bool TransactionalState() const override { return true; }
	void SaveState(std::ostream& stream) override {
		core->SaveState(stream);
		for (auto* peripheral : chip.peripherals)
			if (peripheral->QueryInterface(typeid(IScreenFrameProvider).name())) peripheral->SaveState(stream);
	}
	void LoadState(std::istream& stream) override {
		core->LoadState(stream);
		for (auto* peripheral : chip.peripherals)
			if (peripheral->QueryInterface(typeid(IScreenFrameProvider).name())) peripheral->LoadState(stream);
	}
	bool ReloadRom(std::vector<uint8_t> data, std::string& error) override {
		if (!CanReplaceImage(data, error)) return false;
		if (!core->LoadRom(data)) { error = "Invalid T4x ROM image"; return false; }
		ReplaceImage(std::move(data)); return true;
	}
	CodePatch PatchCode(size_t address, std::span<const uint8_t> bytes) override {
		if (!chip.emulator.GetPaused() || address >= chip.rom_data.size() || bytes.empty())
			return CodePatch::Rejected;
		const auto count = std::min(bytes.size(), chip.rom_data.size() - address);
		auto result = CodePatch::Unchanged;
		for (size_t i = 0; i < count; ++i) {
			if (chip.rom_data[address + i] == bytes[i]) continue;
			core->WriteCodeByte(static_cast<unsigned>(address + i), bytes[i]);
			chip.rom_data[address + i] = bytes[i];
			result = CodePatch::Changed;
		}
		return result;
	}
	CpuExecutionCounters ExecutionCounters() const override {
		const auto state = core->Snapshot();
		return {state.instructions, state.cycles, core->JitStats().native_instructions};
	}
	uint16_t ReadCode(size_t address) override { return address < 0x20000 ? core->CodeWord(static_cast<uint16_t>(address >> 1)) : 0; }
};

std::unique_ptr<ICpuCore> MakeCpuCore(Chipset& chipset) {
	if (chipset.t4x) return std::make_unique<T4xCpuCore>(chipset);
	if (chipset.epscpu) return std::make_unique<EpsCpuCore>(chipset);
	return std::make_unique<U8CpuCore>(chipset);
}

} // namespace casioemu
