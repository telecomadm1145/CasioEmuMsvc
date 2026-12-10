// U8 JIT emitters: see U8JitEmitter.hpp for the rules.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_X64
#include "U8JitEmitter.hpp"

namespace casioemu::jit {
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

		// eax = Rn (zero-extended). ecx = shift count (count & 7).
		e.LoadR8(x86::eax, n);
		if (reg_count) {
			a.movzx(x86::ecx, e.R(insn.Operand(1)));
			a.and_(x86::ecx, 7);
		}
		else {
			a.mov(x86::ecx, uint32_t(insn.Operand(1) & 7));
		}
		// edx = neighbouring register for SLLC (Rn-1) and SRLC (Rn+1); else 0.
		if (carry_in) {
			const unsigned b = left ? (n + 15) & 15 : (n + 1) & 15;
			e.LoadR8(x86::edx, b);
		}
		else {
			a.xor_(x86::edx, x86::edx);
		}

		if (left) {
			// result = (Rn << s) | (buffer >> (8 - s)); C = result bit 8.
			a.mov(x86::r8d, x86::eax);
			a.shl(x86::r8d, x86::cl);
			a.mov(x86::r9d, 8);
			a.sub(x86::r9d, x86::ecx);
			a.mov(x86::ecx, x86::r9d);
			a.shr(x86::edx, x86::cl);
			a.or_(x86::r8d, x86::edx);
			a.mov(x86::edx, x86::r8d);
			a.shr(x86::edx, 8 - kCarryBit);
			a.and_(x86::edx, uint32_t(kCarry));
			e.UpdateFlags(kCarry, x86::edx);
			e.StoreR8(n, x86::r8d);
			return true;
		}

		// Right shift: result = (Rn >> s) | (buffer << (8 - s)) in bits 8..15 of
		// (Rn << (8 - s)) | (buffer << (16 - s)); C = bit 7 of that value.
		if (arith) {
			// Arithmetic shift of the signed byte, computed before ecx changes.
			a.movsx(x86::r10d, x86::al);
			a.sar(x86::r10d, x86::cl);
		}
		a.mov(x86::r9d, 8);
		a.sub(x86::r9d, x86::ecx);
		a.mov(x86::ecx, x86::r9d);
		a.mov(x86::r8d, x86::eax);
		a.shl(x86::r8d, x86::cl);
		a.shl(x86::edx, 8);
		a.shl(x86::edx, x86::cl);
		a.or_(x86::r8d, x86::edx);
		a.mov(x86::edx, x86::r8d);
		a.shr(x86::edx, 7 - kCarryBit);
		a.and_(x86::edx, uint32_t(kCarry));
		e.UpdateFlags(kCarry, x86::edx);
		if (arith) {
			e.StoreR8(n, x86::r10d);
		}
		else {
			a.shr(x86::r8d, 8);
			e.StoreR8(n, x86::r8d);
		}
		return true;
	}
} // namespace casioemu::jit
#endif
