// U8 JIT AArch64 emitters: see U8JitEmitterA64.hpp for the rules, and
// U8JitShift.cpp (x86-64) for the reference of every form.
// Shift group: SLL, SLLC, SRA, SRL, SRLC.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_A64
#include "U8JitEmitterA64.hpp"

namespace casioemu::jit::a64 {
	namespace {
		// Only C is changed by the shift handlers (ShiftLeft8/ShiftRight8).
		constexpr uint8_t kCarry = uint8_t(CPU::PSW_C);
		constexpr int kCarryBit = [] {
			int b = 0;
			while ((1u << b) != kCarry) ++b;
			return b;
		}();
	} // namespace

	bool EmitShift(Emitter& e, const Insn& insn) {
		const auto op = insn.Operation();
		if (insn.RegisterSize(0) != 1) return false;
		const bool reg_count = insn.RegisterSize(1) == 1;
		if (!reg_count && insn.RegisterSize(1) != 0) return false;
		const bool left = op == U8Operation::SLL || op == U8Operation::SLLC;
		const bool carry_in = op == U8Operation::SLLC || op == U8Operation::SRLC;
		const bool arith = op == U8Operation::SRA;
		auto& a = e.a;
		const unsigned n = insn.Operand(0);

		// w0 = Rn (zero-extended). w1 = shift count s (count & 7).
		e.LoadR8(A::w0, n);
		if (reg_count) {
			e.LoadR8(A::w1, insn.Operand(1));
			e.AndImm(A::w1, A::w1, 7);
		}
		else {
			e.Mov(A::w1, uint32_t(insn.Operand(1) & 7));
		}
		// w2 = neighbouring register for SLLC (Rn-1) and SRLC (Rn+1); else 0.
		if (carry_in) {
			const unsigned b = left ? (n + 15) & 15 : (n + 1) & 15;
			e.LoadR8(A::w2, b);
		}
		else {
			a.mov(A::w2, A::wzr);
		}
		// w4 = 8 - s.
		e.Mov(A::w4, 8);
		a.sub(A::w4, A::w4, A::w1);

		if (left) {
			// result = (Rn << s) | (buffer >> (8 - s)); C = result bit 8.
			a.lsl(A::w3, A::w0, A::w1);
			a.lsr(A::w2, A::w2, A::w4);
			a.orr(A::w3, A::w3, A::w2);
			a.lsr(A::w2, A::w3, unsigned(8 - kCarryBit));
			e.AndImm(A::w2, A::w2, uint32_t(kCarry));
			e.UpdateFlags(kCarry, A::w2);
			e.StoreR8(n, A::w3);
			return true;
		}

		// Right shift: result = (Rn >> s) | (buffer << (8 - s)) in bits 8..15 of
		// (Rn << (8 - s)) | (buffer << (16 - s)); C = bit 7 of that value.
		if (arith) {
			// Arithmetic shift of the signed byte.
			a.sxtb(A::w5, A::w0);
			a.asr(A::w5, A::w5, A::w1);
		}
		a.lsl(A::w3, A::w0, A::w4);
		a.lsl(A::w2, A::w2, 8);
		a.lsl(A::w2, A::w2, A::w4);
		a.orr(A::w3, A::w3, A::w2);
		a.lsr(A::w2, A::w3, unsigned(7 - kCarryBit));
		e.AndImm(A::w2, A::w2, uint32_t(kCarry));
		e.UpdateFlags(kCarry, A::w2);
		if (arith) {
			e.StoreR8(n, A::w5);
		}
		else {
			a.lsr(A::w3, A::w3, 8);
			e.StoreR8(n, A::w3);
		}
		return true;
	}
} // namespace casioemu::jit::a64
#endif
