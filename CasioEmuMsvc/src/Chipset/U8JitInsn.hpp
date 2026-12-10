#pragma once
// Instruction units of a U8 JIT block, shared by the x86-64 and AArch64
// emitters (U8JitEmitter.hpp, U8JitEmitterA64.hpp).
#include "CPU.hpp"
#include "U8Decoder.hpp"

#include <cstdint>

// Code generator of this host, if any.
#if (defined(_M_X64) || defined(__x86_64__)) && !defined(__EMSCRIPTEN__)
#define CASIOEMU_U8JIT 1
#define CASIOEMU_U8JIT_X64 1
#elif (defined(_M_ARM64) || defined(__aarch64__)) && !defined(__EMSCRIPTEN__)
#define CASIOEMU_U8JIT 1
#define CASIOEMU_U8JIT_A64 1
#endif

namespace casioemu::jit {
	// One instruction unit: an instruction, with its DSR prefixes if any.
	struct Insn {
		uint32_t index = 0;       // position in the block; also its tick slot
		uint16_t pc = 0;          // PC of the first word (CSR is Emitter::csr)
		uint16_t next_pc = 0;     // PC of the sequential successor
		uint16_t opcode = 0;      // instruction word (after any DSR prefixes)
		uint16_t long_imm = 0;    // second word when hint & CPU::H_TI, else 0
		const DecodedInsn* decoded = nullptr;
		// DSR prefixes before the instruction. The core emits them; group
		// emitters only see their effect through Read8/Write8.
		static constexpr int kMaxPrefixes = 4;
		bool dsr_prefixed = false;
		uint8_t dsr_count = 0;
		const DecodedInsn* dsr_decoded[kMaxPrefixes] = {};
		// Data segment of this instruction's accesses: 0 without a DSR (or
		// with DSR 0), the value when known at compile time, -1 if only known
		// at run time (reg_dsr).
		int16_t dsr_segment = 0;

		uint16_t Hint() const { return decoded->hint; }
		U8Operation Operation() const { return decoded->operation; }
		// Operand as the interpreter decodes it: a register index when
		// RegisterSize(n) != 0, otherwise an immediate (not sign-extended).
		uint8_t Operand(int n) const { return decoded->operands[n].value; }
		uint8_t RegisterSize(int n) const { return decoded->operands[n].register_size; }
	};
} // namespace casioemu::jit
