#pragma once
// Internal interface between the JIT core (U8Jit.cpp) and the per-group
// instruction emitters (U8JitAlu.cpp, U8JitShift.cpp, U8JitMem.cpp,
// U8JitBranch.cpp). Only included where CASIOEMU_U8JIT_X64 is defined.
//
// Rules for group emitters
// ------------------------
// * An emitter returns false without emitting anything when it does not
//   handle an instruction form; the core then interprets that instruction.
//   Decide first, then emit.
// * Emitted code must leave the machine exactly as CPU::NextPredecoded would
//   (registers including the full 16-bit raw value of 8-bit registers, PSW,
//   EA, SP, memory, bus access order). Compare against CPUArithmetic.cpp,
//   CPULoadStore.cpp, CPUPushPop.cpp and CPUControl.cpp.
// * PC is not updated per instruction. The core writes it when the block
//   exits. Only branch emitters write reg_pc/reg_csr, and then call EndBlock.
// * Data accesses go through Read8/Write8, in the interpreter's order.
// * Never touch rbx, r12, r13, r14, rsp or r11 directly (r11 belongs to
//   the emitter helpers). Free scratch registers:
//     - s0..s3 (esi, edi, ebp, r15d) survive Read8/Write8,
//     - eax, ecx, edx, r8d, r9d, r10d do not survive Read8/Write8.
#include "U8Jit.hpp"
#include "U8JitInsn.hpp"

#include <asmjit/x86.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace casioemu::jit {
	namespace x86 = asmjit::x86;

	class Emitter {
	public:
		Emitter(x86::Assembler& a, CPU& cpu, uint16_t csr) : a(a), cpu(cpu), csr(csr) {}

		x86::Assembler& a;
		CPU& cpu;
		const uint16_t csr; // block-constant code segment
		// Chipset::isMIBlocked (EI and RTI set it; the core clears it at block
		// entry). Store with a.mov(rax, address); a.mov(byte_ptr(rax), 1).
		bool* mi_blocked = nullptr;
		// Page table of each data segment (null: every access takes the MMU
		// slow path, e.g. segments the MMU remaps on real hardware).
		const void* const* seg_pages = nullptr;

		// Fixed registers, valid for the whole block.
		static inline const x86::Gp kCpu = x86::rbx;   // CPU*
		static inline const x86::Gp kCtx = x86::r12;   // U8JitContext*
		static inline const x86::Gp kPages = x86::r13; // MMU::Page[256] of data segment 0
		static inline const x86::Gp kBudget = x86::r14;
		static inline const x86::Gp kTemp = x86::r11;  // emitter helpers only
		// Scratch registers preserved across Read8/Write8.
		static inline const x86::Gp s0 = x86::esi, s1 = x86::edi, s2 = x86::ebp, s3 = x86::r15d;

		// ---- CPU fields --------------------------------------------------
		// Operand addressing any CPU member, e.g. Field(cpu.reg_ea.raw).
		template <typename T>
		x86::Mem Field(const T& member) const {
			const auto offset = reinterpret_cast<const char*>(&member) - reinterpret_cast<const char*>(&cpu);
			return x86::Mem(kCpu, int32_t(offset), uint32_t(sizeof(T)));
		}
		// Low byte of Rn (8-bit view, as the interpreter reads it).
		x86::Mem R(unsigned n) const { auto m = Field(cpu.reg_r[n].raw); m.set_size(1); return m; }
		x86::Mem PSW() const { auto m = Field(cpu.reg_psw.raw); m.set_size(1); return m; }
		x86::Mem SP() const { return Field(cpu.reg_sp.raw); }
		x86::Mem EA() const { return Field(cpu.reg_ea.raw); }
		x86::Mem PC() const { return Field(cpu.reg_pc.raw); }
		x86::Mem CSR() const { return Field(cpu.reg_csr.raw); }
		x86::Mem LR() const { return Field(cpu.reg_lr.raw); }
		x86::Mem LCSR() const { return Field(cpu.reg_lcsr.raw); }

		// dst (32-bit) = zero-extended Rn.
		void LoadR8(const x86::Gp& dst, unsigned n) { a.movzx(dst, R(n)); }
		// Rn = low byte of src; the 16-bit raw value is zero-extended like
		// Register<uint8_t>::operator=.
		void StoreR8(unsigned n, const x86::Gp& src) {
			auto raw = Field(cpu.reg_r[n].raw);
			a.movzx(kTemp.r32(), src.r8());
			a.mov(raw, kTemp.r16());
		}
		// Rn = imm8.
		void StoreR8Imm(unsigned n, uint8_t value) { a.mov(Field(cpu.reg_r[n].raw), uint32_t(value)); }
		// dst (32-bit) = Rn | Rn+1 << 8, for any n (n + 1 must be < 16).
		void LoadR16(const x86::Gp& dst, unsigned n) {
			a.movzx(dst, R(n));
			a.movzx(kTemp.r32(), R(n + 1));
			a.shl(kTemp.r32(), 8);
			a.or_(dst, kTemp.r32());
		}
		// Rn = low byte, Rn+1 = second byte of src. src is not modified.
		void StoreR16(unsigned n, const x86::Gp& src) {
			a.movzx(kTemp.r32(), src.r8());
			a.mov(Field(cpu.reg_r[n].raw), kTemp.r16());
			a.mov(kTemp.r32(), src.r32());
			a.shr(kTemp.r32(), 8);
			a.movzx(kTemp.r32(), kTemp.r8());
			a.mov(Field(cpu.reg_r[n + 1].raw), kTemp.r16());
		}

		// PSW = (PSW & ~mask) | (flags & mask). Clobbers flags (the register).
		void UpdateFlags(uint8_t mask, const x86::Gp& flags) {
			if (!mask) return;
			a.and_(flags.r32(), uint32_t(mask));
			a.and_(PSW(), uint32_t(uint8_t(~mask)));
			a.or_(PSW(), flags.r8());
		}

		// ---- Data bus ----------------------------------------------------
		// Byte access at the address in addr, as the interpreter passes it to
		// the MMU: normally 16 bits; a larger value (e.g. SP + n past 0xFFFF)
		// takes the slow path like it does in the interpreter. In a unit with a
		// nonzero DSR the MMU uses segment DSR and the low 16 bits of addr for
		// every access; Read8/Write8 apply that themselves (insn.dsr_segment).
		// Direct pages are accessed inline;
		// other pages call the MMU, which synchronizes the batch, and the block
		// then ends after this instruction. addr and value must be one of
		// s0..s3, r8d or r9d; dst may be any 32-bit scratch register and may
		// equal addr. Clobbers eax, ecx, edx, r8d-r10d (Read8's dst excepted).
		void Read8(const x86::Gp& dst, const x86::Gp& addr, const Insn& insn);
		void Write8(const x86::Gp& addr, const x86::Gp& value, const Insn& insn);
		// rax = host pointer of the page holding addr (Page::read, or
		// Page::write when write), jumping to slow if there is none.
		void LookupPage(const x86::Gp& addr, const Insn& insn, bool write, const asmjit::Label& slow);

		// ---- Control flow ------------------------------------------------
		// Ends the block after this instruction. The emitter has already
		// written reg_pc (and reg_csr if it changed).
		void EndBlock(const Insn& insn);
		// Emits code after the block body (slow paths, rarely taken branches).
		void Cold(std::function<void()> body) { cold.push_back(std::move(body)); }

		// ---- Core bookkeeping (U8Jit.cpp) ----------------------------------
		bool unit_used_bus = false;  // the current unit may have left direct pages
		bool unit_ended_block = false;
		std::vector<std::function<void()>> cold;
		asmjit::Label end_block;  // PC (and CSR) already written; may link to the next block
		uint64_t read_helper = 0, write_helper = 0;
	};

	// Group emitters. Each returns true if it emitted the instruction.
	bool EmitAlu(Emitter& e, const Insn& insn);     // 8/16-bit arithmetic, logic, MOV, CMP, NEG, DAA/DAS, EXTBW
	bool EmitShift(Emitter& e, const Insn& insn);   // SLL, SLLC, SRA, SRL, SRLC
	bool EmitMemory(Emitter& e, const Insn& insn);  // load/store, LEA, PUSH/POP, ADDSP, CTRL, EA inc/dec, BITMOD, coprocessor
	bool EmitBranch(Emitter& e, const Insn& insn);  // B, BL, BC, RT, PSW ops, MUL, DIV, NOP
} // namespace casioemu::jit
