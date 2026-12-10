// P2 differential checks. The reference and predecoded dispatchers intentionally
// share the existing OP_* semantics. These checks validate decode/dispatch,
// operands, fetch ordering and observable state, not the ISA against hardware.
#include "Chipset/CPU.hpp"
#include "Chipset/Chipset.hpp"
#include "Chipset/MMU.hpp"
#include "Chipset/U8Decoder.hpp"
#include "Emulator.hpp"
#include "Ext/Random.hpp"
#include "Gui/Hooks.h"
#include "ModelConfig.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {
using namespace casioemu;

void Check(bool value, const std::string& message) {
	if (!value) throw std::runtime_error(message);
}

std::string Hex(uint16_t value) {
	std::ostringstream out;
	out << "0x" << std::hex << std::setw(4) << std::setfill('0') << value;
	return out.str();
}

// Compare fields, never the padding bytes of the transfer structure.
std::vector<uint64_t> Fields(const U8State& state) {
	std::vector<uint64_t> result;
	for (auto value : state.r) result.push_back(value);
	for (auto value : state.cr) result.push_back(value);
	result.push_back(state.pc); result.push_back(state.csr);
	for (auto value : state.elr) result.push_back(value);
	for (auto value : state.ecsr) result.push_back(value);
	for (auto value : state.epsw) result.push_back(value);
	result.insert(result.end(), {state.sp, state.ea, state.dsr, state.last_dsr,
		state.fetch_addition, state.cpu_run_stat, state.mi_blocked});
	return result;
}

struct Access {
	char kind;
	size_t address;
	uint16_t value;
	bool software;
	bool operator==(const Access&) const = default;
};

// A deterministic sparse bus. Code words are supplied in fetch order and the
// actual requested addresses are recorded independently. Unspecified words are
// NOP, so unknown words and prefix chains always reach a terminating opcode.
class TestBus final : public ICpuMemory {
public:
	std::vector<Access> accesses;
	std::vector<uint16_t> program;
	std::map<size_t, uint8_t> writes;
	size_t fetches = 0;
	uint32_t seed = 0;

	void Start(const std::vector<uint16_t>& words, uint32_t new_seed) {
		program = words; seed = new_seed; fetches = 0;
		accesses.clear(); writes.clear();
	}
	uint16_t ReadCode(size_t address) override {
		if (fetches >= 32) throw std::runtime_error("synthetic instruction did not terminate");
		const uint16_t value = fetches < program.size() ? program[fetches] : 0xfe8f;
		++fetches;
		accesses.push_back({'C', address, value, true});
		return value;
	}
	uint8_t ReadData(size_t address, bool software = true) override {
		const auto it = writes.find(address);
		const uint8_t value = it == writes.end()
			? uint8_t((address * 0x9e3779b1u) ^ (address >> 8) ^ seed) : it->second;
		accesses.push_back({'R', address, value, software});
		return value;
	}
	void WriteData(size_t address, uint8_t value, bool software = true) override {
		writes[address] = value;
		accesses.push_back({'W', address, value, software});
	}
};

struct Outcome {
	U8State state{};
	std::vector<uint64_t> scratch, events, stack;
	std::vector<Access> accesses;
	bool paused = false;
	unsigned instructions = 0;
};

class Harness {
public:
	Harness(Emulator& emu) : emu_(emu), cpu_(emu.chipset.cpu) {
		emu_.chipset.mmu.SetDebugMemory(&bus);
		on_instruction = [&](CPU& cpu, InstructionEventArgs& event) {
			++current_->instructions;
			current_->events.insert(current_->events.end(), {1, event.pc_before, event.pc_after});
			const auto state = Fields(cpu.CaptureState());
			current_->events.insert(current_->events.end(), state.begin(), state.end());
			event.should_break = break_on_instruction_;
		};
		on_call_function = [&](CPU&, const FunctionEventArgs& event) {
			current_->events.insert(current_->events.end(), {2, event.pc, event.lr});
		};
		on_function_return = [&](CPU&, const FunctionEventArgs& event) {
			current_->events.insert(current_->events.end(), {3, event.pc, event.lr});
		};
		on_reset = [&](Chipset&) { if (current_) current_->events.push_back(4); };
		on_brk = [&](Chipset&, InterruptEventArgs& event) {
			if (current_) current_->events.insert(current_->events.end(), {5, event.index});
		};
		on_interrupt = nullptr;
		on_memory_read = nullptr;
		on_memory_write = nullptr;
		cpu_.Debug().StackTracking(); // Activate observers before seeding frames.
	}
	~Harness() {
		emu_.chipset.mmu.SetDebugMemory(nullptr);
		on_instruction = nullptr; on_call_function = nullptr; on_function_return = nullptr;
		on_reset = nullptr; on_brk = nullptr; on_interrupt = nullptr;
	}

	Outcome Run(CPU::Interpreter interpreter, const U8State& initial,
		const std::vector<uint16_t>& words, CPU::CPUModel model, CPU::MemoryModel memory,
		bool reset_machine = false, bool break_on_instruction = false, bool corrupt = false) {
		// CW snapshots omit private pending-interrupt bookkeeping. Reset before
		// each system-op run rather than treating SaveStateAll as a full clone.
		current_ = nullptr;
		if (reset_machine) emu_.chipset.Reset();
		emu_.SetPaused(false);
		cpu_.SetInterpreter(interpreter);
		cpu_.SetCPUModel(model); cpu_.SetMemoryModel(memory);
		cpu_.RestoreState(initial);
		cpu_.impl_flags_changed = cpu_.impl_flags_out = cpu_.impl_flags_in = 0;
		cpu_.impl_shift_buffer = 0;
		cpu_.impl_opcode = cpu_.impl_long_imm = 0;
		cpu_.impl_hint = 0;
		for (auto& operand : cpu_.impl_operands) {
			operand.value = 0; operand.register_index = operand.register_size = 0;
		}
#ifdef DBG
		cpu_.stack.get()->clear();
#endif
		bus.Start(words, uint32_t(initial.sp) << 16 | initial.ea);
		Outcome outcome;
		current_ = &outcome;
		break_on_instruction_ = break_on_instruction;
		if (corrupt) cpu_.CorruptByDSR();
		cpu_.Next();
		outcome.state = cpu_.CaptureState();
		outcome.paused = emu_.GetPaused();
		outcome.accesses = bus.accesses;
		outcome.scratch = {cpu_.impl_flags_changed, cpu_.impl_flags_out, cpu_.impl_flags_in,
			cpu_.impl_shift_buffer, cpu_.impl_opcode, cpu_.impl_long_imm, cpu_.impl_hint};
		for (const auto& operand : cpu_.impl_operands)
			outcome.scratch.insert(outcome.scratch.end(), {operand.value, operand.register_index, operand.register_size});
#ifdef DBG
		for (const auto& frame : *cpu_.stack.get_const())
			outcome.stack.insert(outcome.stack.end(), {frame.lr_pushed, frame.is_jump, frame.er0, frame.er2,
				frame.sp, frame.lr_push_address, frame.lr, frame.new_pc});
#endif
		current_ = nullptr;
		return outcome;
	}

	Outcome Compare(const U8State& initial, const std::vector<uint16_t>& words,
		CPU::CPUModel model, CPU::MemoryModel memory, const std::string& context,
		bool system = false, bool break_on_instruction = false, bool corrupt = false) {
		const auto reference = Run(CPU::Interpreter::Reference, initial, words, model, memory,
			system, break_on_instruction, corrupt);
		const auto candidate = Run(CPU::Interpreter::Predecoded, initial, words, model, memory,
			system, break_on_instruction, corrupt);
		const auto expected = Fields(reference.state), actual = Fields(candidate.state);
		if (expected != actual) {
			const auto mismatch = std::mismatch(expected.begin(), expected.end(), actual.begin());
			throw std::runtime_error(context + ": state field " + std::to_string(mismatch.first - expected.begin()) + " differs");
		}
		Check(reference.accesses == candidate.accesses, context + ": bus transaction order/address/value differs");
		Check(reference.scratch == candidate.scratch, context + ": execution operands/flags differ");
		Check(reference.events == candidate.events, context + ": instruction/function/reset hooks differ");
		Check(reference.stack == candidate.stack, context + ": debug stack differs");
		Check(reference.paused == candidate.paused && reference.instructions == candidate.instructions,
			context + ": pause/instruction count differs");
		return candidate;
	}

	TestBus bus;
private:
	Emulator& emu_;
	CPU& cpu_;
	Outcome* current_ = nullptr;
	bool break_on_instruction_ = false;
};

uint32_t Random(uint32_t& seed) {
	seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
	return seed;
}

U8State InitialState(uint32_t seed) {
	U8State state{};
	// Plugins expose uint16_t raw slots even for byte registers. Exercise upper
	// bits too: reads truncate through Register<uint8_t>, byte writes clear them.
	for (auto& value : state.r) value = uint16_t(Random(seed));
	for (auto& value : state.cr) value = uint16_t(Random(seed));
	for (auto& value : state.elr) value = uint16_t(Random(seed));
	for (auto& value : state.ecsr) value = uint16_t(Random(seed) & 15);
	for (auto& value : state.epsw) value = uint16_t(Random(seed));
	state.pc = uint16_t(Random(seed)); state.csr = uint16_t(Random(seed));
	state.sp = uint16_t(Random(seed)); state.ea = uint16_t(Random(seed));
	state.dsr = uint8_t(Random(seed)); state.last_dsr = uint8_t(Random(seed));
	state.fetch_addition = 2; state.cpu_run_stat = true; state.mi_blocked = true;
	return state;
}

void CheckDecode(CPU& cpu, const U8Decoder& decoder) {
	size_t valid = 0;
	for (uint32_t word = 0; word < 0x10000; ++word) {
		const auto& decoded = decoder.Decode(uint16_t(word));
		const auto* source = cpu.opcode_dispatch[word];
		const auto context = "decode " + Hex(uint16_t(word));
		Check(bool(source) == (decoded.operation != U8Operation::Invalid), context + ": validity differs");
		if (!source) continue;
		++valid;
		Check(decoded.operation == U8Decoder::OperationForHandler(source->handler_function), context + ": operation differs");
		Check(decoded.hint == source->hint, context + ": hint differs");
		for (int operand = 0; operand < 2; ++operand) {
			const auto& mask = source->operands[operand];
			Check(decoded.operands[operand].register_size == mask.register_size &&
				decoded.operands[operand].value == ((word >> mask.shift) & mask.mask), context + ": operand differs");
		}
	}
	std::cout << "PASS U8 decode: all 65536 words (" << valid << " valid)\n";
}

void CheckExecution(Harness& harness, CPU& cpu) {
	size_t cases = 0;
	for (auto model : {CPU::CM_NX_U8, CPU::CM_NX_U16}) {
		for (auto memory : {CPU::MM_SMALL, CPU::MM_LARGE}) {
			for (uint32_t word = 0; word < 0x10000; ++word) {
				const auto* source = cpu.opcode_dispatch[word];
				if (!source) continue;
				const auto state = InitialState(0x9e3779b9u ^ word ^ (uint32_t(model) << 20) ^ (uint32_t(memory) << 24));
				const uint16_t tail = (source->hint & CPU::H_DS) ? 0xfe8f : uint16_t(word ^ 0xa55a);
				const bool system = source->handler_function == &CPU::OP_SWI ||
					source->handler_function == &CPU::OP_BRK || source->handler_function == &CPU::OP_ICESWI;
				const auto result = harness.Compare(state, {uint16_t(word), tail}, model, memory,
					"execute " + Hex(uint16_t(word)) + " model " + std::to_string(model) + " memory " + std::to_string(memory), system);
				Check(result.instructions == 1, "valid opcode emitted other than one instruction hook");
				++cases;
			}
		}
	}
	std::cout << "PASS U8 execution: " << cases << " opcode/model/memory cases\n";
}

void CheckBoundaries(Harness& harness, CPU& cpu) {
	auto state = InitialState(0x12345678);
	state.pc = 0xffff; state.csr = 0xffff; state.last_dsr = 0xa7;
	const auto mask = cpu.impl_csr_mask;
	const auto dsr_mask = cpu.dsr_mask;
	// Two prefix updates followed by recall, then load. The instruction hook
	// observes active DSR; the returned boundary state has cleared it again.
	const auto prefix = harness.Compare(state, {0xe31b, 0xe37e, 0xfe9f, 0x9030},
		CPU::CM_NX_U16, CPU::MM_LARGE, "DSR chain and PC wrap");
	Check(prefix.instructions == 1 && prefix.state.last_dsr == (0x7e & dsr_mask) && prefix.state.dsr == 0,
		"DSR chain did not fuse into one instruction boundary");
	Check(prefix.accesses.size() == 5 && prefix.accesses[0].address == (size_t(mask) << 16 | 0xfffe) &&
		prefix.accesses[1].address == (size_t(mask) << 16) &&
		prefix.accesses.back().address == ((size_t(0x7e & dsr_mask) << 16) | state.ea),
		"DSR chain fetch wrap or segment address incorrect");
	// A register-sourced prefix must read its register when it executes.
	state.r[3] = 0x39;
	const auto register_prefix = harness.Compare(state, {0x903f, 0xfe9f, 0x9030},
		CPU::CM_NX_U8, CPU::MM_SMALL, "register DSR prefix");
	Check(register_prefix.state.last_dsr == (0x39 & dsr_mask), "register DSR value lost");
	const auto immediate = harness.Compare(state, {0xf000, 0x1235},
		CPU::CM_NX_U16, CPU::MM_LARGE, "long immediate fetch wrap");
	Check(immediate.state.pc == 0x1235 && immediate.accesses.size() == 2 &&
		immediate.accesses[1].address == (size_t(mask) << 16), "long immediate was not fetched through wrapped PC");
	state.pc = 0x100; state.csr = 0;
	const auto corrupt = harness.Compare(state, {0xfe8f}, CPU::CM_NX_U8, CPU::MM_SMALL,
		"CorruptByDSR fetch increment", false, false, true);
	Check(corrupt.state.pc == 0x10f0 && corrupt.state.fetch_addition == 2,
		"CorruptByDSR did not apply once");
	const auto stopped_state = [&] { auto value = state; value.cpu_run_stat = false; return value; }();
	const auto stopped = harness.Compare(stopped_state, {0xfe8f}, CPU::CM_NX_U8, CPU::MM_SMALL, "stopped CPU");
	Check(stopped.accesses.empty() && stopped.instructions == 0 && Fields(stopped.state) == Fields(stopped_state),
		"stopped CPU changed state or touched the bus");
	const auto paused = harness.Compare(state, {0xfe8f}, CPU::CM_NX_U8, CPU::MM_SMALL, "instruction hook break", false, true);
	Check(paused.paused && paused.instructions == 1, "instruction hook did not pause");
	for (uint32_t word = 0; word < 0x10000; ++word) {
		if (cpu.opcode_dispatch[word]) continue;
		const auto unknown = harness.Compare(state, {uint16_t(word), 0xfe8f},
			CPU::CM_NX_U8, CPU::MM_SMALL, "unknown opcode followed by NOP");
		Check(unknown.instructions == 1 && unknown.accesses.size() == 2 && unknown.state.pc == state.pc + 4,
			"unknown opcode fallback did not fetch the following instruction");
		break;
	}
	// Transfer must preserve raw bits even in the legacy 8-bit register slots.
	auto raw = state;
	for (auto& value : raw.r) value |= 0xab00;
	for (auto& value : raw.cr) value |= 0xcd00;
	for (auto& value : raw.epsw) value |= 0xef00;
	raw.dsr = 0x1234;
	cpu.RestoreState(raw);
	Check(Fields(cpu.CaptureState()) == Fields(raw), "U8State transfer truncated raw register storage");
	std::cout << "PASS U8 DSR chains, long immediates, PC/CSR normalization, corrupt fetch, stopped CPU, hooks, state transfer\n";
}
} // namespace

int CheckU8Interpreter(const std::string& directory) {
	ModelInfo model{};
	std::string error;
	Check(LoadModelInfoFromFolder(directory, model, nullptr, &error), "cannot load U8 test model: " + error);
	Check(!IsEpsFamily(model.hardware_id) && model.hardware_id != HW_TI_MULTI_VIEW && model.hardware_id != HW_TI_MATH_PRINT,
		"u8-check requires a CW/ES nX-U8 model (TI SWIs are model-specific)");
	util::Random::seed(0x5032);
	Emulator emu(model, false, true, directory);
	auto& cpu = emu.chipset.cpu;
	const auto decoder = std::make_unique<U8Decoder>(CPU::opcode_sources, CPU::OpcodeSourceCount());
	CheckDecode(cpu, *decoder);
	Harness harness(emu);
	CheckExecution(harness, cpu);
	CheckBoundaries(harness, cpu);
	std::cout << "U8 interpreter checks passed\n";
	return 0;
}
