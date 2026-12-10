#pragma once

#include "CPU.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace casioemu {

	enum class U8Operation : uint8_t {
		Invalid,
		ADD, ADD16, ADDC, AND, MOV16, MOV, OR, XOR, CMP16, SUB, SUBC,
		SLL, SLLC, SRA, SRL, SRLC,
		LS_EA, LS_R, LS_I_R, LS_BP, LS_FP, LS_I,
		ADDSP, CTRL, PUSH, PUSHL, POP, POPL, CR_R, CR_EA, LEA,
		DAA, DAS, NEG, BITMOD, PSW_OR, PSW_AND, CPLC, BC, EXTBW,
		SWI, BRK, B, BL, MUL, DIV, INC_EA, DEC_EA, RT, RTI, NOP, DSR,
		ICESWI, RTICE
	};

	// Static operand information only. Register values and an external immediate
	// must still be read when the instruction executes.
	struct DecodedOperand {
		uint8_t value;
		uint8_t register_size;
	};

	struct DecodedInsn {
		uint16_t hint;
		U8Operation operation;
		DecodedOperand operands[2];
	};
	// The fetched opcode is already the table index and CPU::impl_opcode.
	// Keep entries at eight bytes (512 KiB for the full opcode space).
	static_assert(sizeof(DecodedInsn) == 8);

	// Indexed by the fetched word, rather than by its address. ROM replacement,
	// flash writes, bank switching and code-read hooks therefore cannot make this
	// table stale. DSR prefixes remain ordered runtime operations; their operand
	// may itself name a register modified by the previous prefix.
	class U8Decoder {
	public:
		U8Decoder(const CPU::OpcodeSource* sources, size_t count);

		const DecodedInsn& Decode(uint16_t opcode) const noexcept {
			return instructions_[opcode];
		}

		static U8Operation OperationForHandler(void (CPU::*handler)()) noexcept;
		// The table for CPU::opcode_sources, shared by the predecoded
		// interpreter and the JIT.
		static const U8Decoder& Shared();

	private:
		std::array<DecodedInsn, 0x10000> instructions_{};
	};

} // namespace casioemu
