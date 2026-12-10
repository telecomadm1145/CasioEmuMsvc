#pragma once
// Internal interface between the AArch64 JIT core (the CASIOEMU_U8JIT_A64 part
// of U8Jit.cpp) and the AArch64 instruction emitters (U8JitA64Alu.cpp,
// U8JitA64Shift.cpp, U8JitA64Mem.cpp, U8JitA64Branch.cpp). They mirror the
// x86-64 emitters (U8JitAlu.cpp etc.), which are the reference for every form.
//
// Rules for group emitters
// ------------------------
// * An emitter returns false without emitting anything when it does not
//   handle an instruction form; the core then interprets that instruction.
//   Decide first, then emit.
// * Emitted code must leave the machine exactly as CPU::NextPredecoded would
//   (registers including the full 16-bit raw value of 8-bit registers, PSW,
//   EA, SP, memory, bus access order). Compare against CPUArithmetic.cpp,
//   CPULoadStore.cpp, CPUPushPop.cpp and CPUControl.cpp, and the x86-64
//   emitter of the same group.
// * PC is not updated per instruction. The core writes it when the block
//   exits. Only branch emitters write reg_pc/reg_csr, and then call EndBlock.
// * Data accesses go through Read8/Write8, in the interpreter's order.
// * Registers (AAPCS64). Use 32-bit views (w) for data.
//     - Never touch x16, x17 (emitter helpers), x18 (platform), x19-x22
//       (fixed: kCpu, kCtx, kPages, kBudget), x27-x30 or sp.
//     - s0..s3 (w23-w26) survive Read8/Write8.
//     - w0-w15 are free scratch but do not survive Read8/Write8; Read8/Write8
//       clobber w0-w15 (Read8's dst excepted).
// * Immediates: AArch64 encodes few constants directly. Use Mov/AndImm/
//   OrrImm/EorImm/AddImm/SubImm/CmpImm/TstImm below instead of passing an
//   arbitrary Imm to the assembler. An unencodable operand makes asmjit
//   report an error, which the core turns into an exception at compile time.
#include "U8Jit.hpp"
#include "U8JitInsn.hpp"

#include <asmjit/a64.h>
#include <asmjit/arm/armutils.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace casioemu::jit::a64 {
	namespace A = asmjit::a64;
	using Gp = asmjit::a64::Gp;

	class Emitter {
	public:
		Emitter(A::Assembler& a, CPU& cpu, uint16_t csr) : a(a), cpu(cpu), csr(csr) {}

		A::Assembler& a;
		CPU& cpu;
		const uint16_t csr; // block-constant code segment
		// Chipset::isMIBlocked (EI and RTI set it; the core clears it at block
		// entry). Store 1 with Mov(w0, 1); MovPtr(x1, mi_blocked); a.strb(w0, A::ptr(x1)).
		bool* mi_blocked = nullptr;
		// Page table of each data segment (null: every access takes the MMU
		// slow path, e.g. segments the MMU remaps on real hardware).
		const void* const* seg_pages = nullptr;

		// Fixed registers, valid for the whole block.
		static inline const Gp kCpu = A::x19;    // CPU*
		static inline const Gp kCtx = A::x20;    // U8JitContext*
		static inline const Gp kPages = A::x21;  // MMU::Page[256] of data segment 0
		static inline const Gp kBudget = A::w22; // instructions left in the chain
		static inline const Gp kTemp = A::x17, kTemp2 = A::x16; // emitter helpers only
		// Scratch registers preserved across Read8/Write8.
		static inline const Gp s0 = A::w23, s1 = A::w24, s2 = A::w25, s3 = A::w26;

		// ---- Immediates ----------------------------------------------------
		// dst = imm (any 32-bit value; dst may be w or x, upper half cleared).
		void Mov(const Gp& dst, uint32_t imm) {
			const Gp w = dst.w();
			if (!(imm >> 16)) {
				a.movz(w, imm);
			}
			else if (!(imm & 0xFFFF)) {
				a.movz(w, imm >> 16, A::lsl(16));
			}
			else {
				a.movz(w, imm & 0xFFFF);
				a.movk(w, imm >> 16, A::lsl(16));
			}
		}
		// dst (x) = 64-bit pointer or constant.
		void MovPtr(const Gp& dst, const void* pointer) { Mov64(dst, uint64_t(reinterpret_cast<uintptr_t>(pointer))); }
		void Mov64(const Gp& dst, uint64_t value) {
			const Gp x = dst.x();
			bool first = true;
			for (unsigned shift = 0; shift < 64; shift += 16) {
				const uint32_t part = uint32_t(value >> shift) & 0xFFFF;
				if (!part && !(first && shift == 48)) continue;
				if (first) a.movz(x, part, A::lsl(shift));
				else a.movk(x, part, A::lsl(shift));
				first = false;
			}
			if (first) a.movz(x, 0);
		}
		// dst = src op imm (32-bit). Uses kTemp when imm is not encodable;
		// src may equal dst. Logical immediates must not be 0 or all ones.
		void AndImm(const Gp& dst, const Gp& src, uint32_t imm) { Logic(0, dst, src, imm); }
		void OrrImm(const Gp& dst, const Gp& src, uint32_t imm) { Logic(1, dst, src, imm); }
		void EorImm(const Gp& dst, const Gp& src, uint32_t imm) { Logic(2, dst, src, imm); }
		// dst = src + imm / src - imm (32-bit, wrapping). Any imm.
		void AddImm(const Gp& dst, const Gp& src, uint32_t imm) {
			const Gp d = dst.w(), s = src.w();
			if (imm < 4096) a.add(d, s, imm);
			else if (uint32_t(-imm) < 4096) a.sub(d, s, uint32_t(-imm));
			else if (!(imm & 0xFFF) && imm < (4096u << 12)) a.add(d, s, imm >> 12, A::lsl(12));
			else {
				Mov(kTemp.w(), imm);
				a.add(d, s, kTemp.w());
			}
		}
		void SubImm(const Gp& dst, const Gp& src, uint32_t imm) { AddImm(dst, src, uint32_t(0) - imm); }
		// Flags of src - imm (32-bit), for b.cond / cset.
		void CmpImm(const Gp& src, uint32_t imm) {
			const Gp s = src.w();
			if (imm < 4096) a.cmp(s, imm);
			else {
				Mov(kTemp.w(), imm);
				a.cmp(s, kTemp.w());
			}
		}
		// Flags of src & imm (32-bit): Z set when no bit of imm is set in src.
		void TstImm(const Gp& src, uint32_t imm) {
			if (EncodableLogical(imm)) {
				a.tst(src.w(), imm);
			}
			else {
				Mov(kTemp.w(), imm);
				a.tst(src.w(), kTemp.w());
			}
		}
		// AND/ORR/EOR/TST immediate encodable for a 32-bit operation.
		static bool EncodableLogical(uint32_t imm) { return asmjit::arm::Utils::is_logical_imm(imm, 32); }

		// ---- CPU fields ----------------------------------------------------
		template <typename T>
		int32_t Offset(const T& member) const {
			return int32_t(reinterpret_cast<const char*>(&member) - reinterpret_cast<const char*>(&cpu));
		}
		// dst = the member (1, 2, 4 or 8 bytes), zero-extended.
		template <typename T>
		void Load(const Gp& dst, const T& member) { LoadAt(dst, Offset(member), unsigned(sizeof(T))); }
		// member = low sizeof(T) bytes of src.
		template <typename T>
		void Store(const T& member, const Gp& src) { StoreAt(Offset(member), unsigned(sizeof(T)), src); }
		// Same, for size bytes at a byte offset from kCpu (1: low byte only).
		// Large offsets use kTemp for the address.
		void LoadAt(const Gp& dst, int32_t offset, unsigned size) {
			const auto m = FieldMem(offset, size);
			switch (size) {
			case 1: a.ldrb(dst.w(), m); break;
			case 2: a.ldrh(dst.w(), m); break;
			case 4: a.ldr(dst.w(), m); break;
			default: a.ldr(dst.x(), m); break;
			}
		}
		void StoreAt(int32_t offset, unsigned size, const Gp& src) {
			const auto m = FieldMem(offset, size);
			switch (size) {
			case 1: a.strb(src.w(), m); break;
			case 2: a.strh(src.w(), m); break;
			case 4: a.str(src.w(), m); break;
			default: a.str(src.x(), m); break;
			}
		}

		int32_t ROffset(unsigned n) const { return Offset(cpu.reg_r[n].raw); }
		int32_t PswOffset() const { return Offset(cpu.reg_psw.raw); }

		// dst = zero-extended Rn (the low byte, as the interpreter reads it).
		void LoadR8(const Gp& dst, unsigned n) { LoadAt(dst, ROffset(n), 1); }
		// Rn = low byte of src; the 16-bit raw value is zero-extended like
		// Register<uint8_t>::operator=. src is not modified.
		void StoreR8(unsigned n, const Gp& src) {
			a.uxtb(kTemp2.w(), src.w());
			StoreAt(ROffset(n), 2, kTemp2);
		}
		// Rn = imm8.
		void StoreR8Imm(unsigned n, uint8_t value) {
			Mov(kTemp2.w(), value);
			StoreAt(ROffset(n), 2, kTemp2);
		}
		// dst = Rn | Rn+1 << 8, for any n (n + 1 must be < 16).
		void LoadR16(const Gp& dst, unsigned n) {
			LoadAt(dst, ROffset(n), 1);
			LoadAt(kTemp2, ROffset(n + 1), 1);
			a.orr(dst.w(), dst.w(), kTemp2.w(), A::lsl(8));
		}
		// Rn = low byte, Rn+1 = second byte of src. src is not modified.
		void StoreR16(unsigned n, const Gp& src) {
			a.uxtb(kTemp2.w(), src.w());
			StoreAt(ROffset(n), 2, kTemp2);
			a.ubfx(kTemp2.w(), src.w(), 8, 8);
			StoreAt(ROffset(n + 1), 2, kTemp2);
		}
		// dst = PSW (low byte of the raw value).
		void LoadPSW(const Gp& dst) { LoadAt(dst, PswOffset(), 1); }
		// Low byte of PSW = low byte of src (the high byte is kept).
		void StorePSW(const Gp& src) { StoreAt(PswOffset(), 1, src); }

		// PSW = (PSW & ~mask) | (flags & mask). Clobbers flags (the register)
		// and kTemp2.
		void UpdateFlags(uint8_t mask, const Gp& flags) {
			if (!mask) return;
			AndImm(flags, flags, mask);
			LoadPSW(kTemp2);
			AndImm(kTemp2, kTemp2, uint8_t(~mask));
			a.orr(kTemp2.w(), kTemp2.w(), flags.w());
			StorePSW(kTemp2);
		}

		// ---- Data bus ----------------------------------------------------
		// Byte access at the address in addr, as the interpreter passes it to
		// the MMU: normally 16 bits; a larger value (e.g. SP + n past 0xFFFF)
		// takes the slow path like it does in the interpreter. In a unit with a
		// nonzero DSR the MMU uses segment DSR and the low 16 bits of addr for
		// every access; Read8/Write8 apply that themselves (insn.dsr_segment).
		// Direct pages are accessed inline; other pages call the MMU, which
		// may synchronize the batch, and the block then ends after this
		// instruction. addr and value must be one of s0..s3, w8..w11; dst may be
		// any of w0..w11 or s0..s3 and may equal addr. Clobbers w0-w15.
		void Read8(const Gp& dst, const Gp& addr, const Insn& insn);
		void Write8(const Gp& addr, const Gp& value, const Insn& insn);
		// x16 = host pointer of the page holding addr (Page::read, or
		// Page::write when write), branching to slow if there is none.
		void LookupPage(const Gp& addr, const Insn& insn, bool write, const asmjit::Label& slow);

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

	private:
		void Logic(int kind, const Gp& dst, const Gp& src, uint32_t imm) {
			const Gp d = dst.w(), s = src.w();
			if (EncodableLogical(imm)) {
				if (kind == 0) a.and_(d, s, imm);
				else if (kind == 1) a.orr(d, s, imm);
				else a.eor(d, s, imm);
				return;
			}
			if (imm == 0) {
				if (kind == 0) a.mov(d, A::wzr);
				else if (d.id() != s.id()) a.mov(d, s);
				return;
			}
			if (imm == 0xFFFFFFFFu) {
				if (kind == 0) { if (d.id() != s.id()) a.mov(d, s); }
				else if (kind == 1) a.movn(d, 0);
				else a.mvn(d, s);
				return;
			}
			Mov(kTemp.w(), imm);
			if (kind == 0) a.and_(d, s, kTemp.w());
			else if (kind == 1) a.orr(d, s, kTemp.w());
			else a.eor(d, s, kTemp.w());
		}
		// Memory operand for size bytes at offset from kCpu.
		A::Mem FieldMem(int32_t offset, unsigned size) {
			const int32_t limit = int32_t(4095 * size);
			if ((offset >= 0 && offset <= limit && offset % int32_t(size) == 0) || (offset >= -256 && offset < 256))
				return A::ptr(kCpu, offset);
			Mov(kTemp.w(), uint32_t(offset));
			a.add(kTemp, kCpu, kTemp);
			return A::ptr(kTemp);
		}
	};

	// Group emitters. Each returns true if it emitted the instruction.
	bool EmitAlu(Emitter& e, const Insn& insn);     // 8/16-bit arithmetic, logic, MOV, CMP, NEG, DAA/DAS, EXTBW
	bool EmitShift(Emitter& e, const Insn& insn);   // SLL, SLLC, SRA, SRL, SRLC
	bool EmitMemory(Emitter& e, const Insn& insn);  // load/store, LEA, PUSH/POP, ADDSP, CTRL, EA inc/dec, BITMOD, coprocessor
	bool EmitBranch(Emitter& e, const Insn& insn);  // B, BL, BC, RT, PSW ops, MUL, DIV, NOP
} // namespace casioemu::jit::a64
