// U8 JIT AArch64 emitters: see U8JitEmitterA64.hpp for the rules, and
// U8JitAlu.cpp (x86-64) for the reference of every form.
// ALU group: ADD, ADD16, ADDC, AND, MOV16, MOV, OR, XOR, CMP16, SUB, SUBC, NEG, DAA, DAS, EXTBW.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_A64
#include "U8JitEmitterA64.hpp"

namespace casioemu::jit::a64 {
	namespace {
		// PSW bits written by each kind of instruction.
		constexpr uint8_t kArithMask = 0xF4;   // C, OV, HC, Z, S
		constexpr uint8_t kDecimalMask = 0xE4; // C, HC, Z, S (DAA/DAS leave OV alone)
		constexpr uint8_t kLogicMask = 0x60;   // Z, S

		// Register mapping from the x86-64 version: eax (x) = w0, ecx (y) = w1,
		// edx (carry in, flags out) = w2, r8d = w8, r9d = w9, r10d = w10.
		// esi, edi, ebp, r15d are Emitter::s0..s3.

		// w0 = x, w1 = y, w2 = carry in (0 or 1).
		// Out: w0 = (x + y + cin) & 0xFF, w2 = C (0x80), OV (0x10), HC (0x04).
		// Clobbers w1, w8, w9, w10.
		// Carry into bit i of x + y + cin is bit i of (x ^ y ^ sum).
		void Add8(Emitter& e) {
			auto& a = e.a;
			a.mov(A::w8, A::w0);
			a.add(A::w8, A::w8, A::w1);
			a.add(A::w8, A::w8, A::w2);      // w8 = sum
			a.eor(A::w9, A::w0, A::w1);
			a.eor(A::w9, A::w9, A::w8);      // w9 bit i = carry into bit i
			a.mov(A::w10, A::w8);
			a.lsr(A::w10, A::w10, 1);
			e.AndImm(A::w10, A::w10, 0x80);  // w10 = C (carry out of bit 7)
			a.mov(A::w2, A::w9);
			a.eor(A::w2, A::w2, A::w10);     // bit 7: carry into bit 7 ^ C
			a.lsr(A::w2, A::w2, 3);
			e.AndImm(A::w2, A::w2, 0x10);    // OV
			a.mov(A::w1, A::w9);
			a.lsr(A::w1, A::w1, 2);
			e.AndImm(A::w1, A::w1, 0x04);    // HC (carry into bit 4)
			a.orr(A::w2, A::w2, A::w1);
			a.orr(A::w2, A::w2, A::w10);     // C
			a.uxtb(A::w0, A::w8);
		}

		// x - y - cin, as the interpreter computes it: Add8 on ~x, then the
		// sum is inverted. Same inputs and outputs as Add8. Clobbers as Add8.
		void Sub8(Emitter& e) {
			auto& a = e.a;
			a.mvn(A::w0, A::w0);
			a.uxtb(A::w0, A::w0);
			Add8(e);
			e.EorImm(A::w0, A::w0, 0xFF);
		}

		// w2 |= S and Z of the result in w0 (bit 7, or bit 15 when wide).
		// gated: Z is kept only if PSW.Z was set on entry (ADDC, SUBC).
		// Clobbers w1 and s0. w2 must hold the other flag bits.
		void ZS(Emitter& e, bool wide, bool gated) {
			auto& a = e.a;
			a.mov(A::w1, A::w0);
			e.AndImm(A::w1, A::w1, wide ? 0x8000u : 0x80u);
			a.lsr(A::w1, A::w1, uint32_t(wide ? 10 : 2)); // to bit 5
			a.orr(A::w2, A::w2, A::w1);
			a.tst(A::w0, A::w0);
			a.cset(e.s0, A::CondCode::kEQ);
			a.lsl(e.s0, e.s0, 6);            // Z
			if (gated) {
				e.LoadPSW(A::w1);
				e.AndImm(A::w1, A::w1, 0x40);
				a.and_(e.s0, e.s0, A::w1);
			}
			a.orr(A::w2, A::w2, e.s0);
		}

		// w1 = Rs (8-bit) or the 8-bit immediate.
		void LoadY8(Emitter& e, const Insn& insn) {
			if (insn.RegisterSize(1)) e.LoadR8(A::w1, unsigned(insn.Operand(1)));
			else e.Mov(A::w1, uint32_t(insn.Operand(1)));
		}

		// s1 = Rs pair, or the immediate. A 7-bit immediate with H_IE is
		// sign-extended to 16 bits, as OP_ADD16 and OP_MOV16 do.
		void LoadY16(Emitter& e, const Insn& insn) {
			if (insn.RegisterSize(1)) {
				e.LoadR16(e.s1, unsigned(insn.Operand(1)));
				return;
			}
			uint32_t value = insn.Operand(1);
			if (insn.Hint() & CPU::H_IE)
				value |= (value & 0x40) ? 0xFF80u : 0u;
			e.Mov(e.s1, value);
		}

		// 16-bit add or subtract on s0 (X) and s1 (Y). X is the destination
		// value. Out: w0 = 16-bit result, w2 = flags from the high byte
		// (C, OV, HC). The low byte's carry feeds the high byte.
		void Chain16(Emitter& e, bool sub) {
			auto& a = e.a;
			a.mov(A::w0, e.s0);
			e.AndImm(A::w0, A::w0, 0xFF);
			a.mov(A::w1, e.s1);
			e.AndImm(A::w1, A::w1, 0xFF);
			a.mov(A::w2, A::wzr);
			if (sub) Sub8(e);
			else Add8(e);
			a.mov(e.s2, A::w0);              // low result
			a.mov(e.s3, A::w2);              // low flags
			a.mov(A::w0, e.s0);
			a.lsr(A::w0, A::w0, 8);
			a.mov(A::w1, e.s1);
			a.lsr(A::w1, A::w1, 8);
			a.mov(A::w2, e.s3);
			a.lsr(A::w2, A::w2, 7);
			e.AndImm(A::w2, A::w2, 1);       // carry from the low byte
			if (sub) Sub8(e);
			else Add8(e);
			a.lsl(A::w0, A::w0, 8);
			a.orr(A::w0, A::w0, e.s2);
		}

		// ADD, ADDC, SUB, SUBC, CMP, CMPC on bytes.
		bool EmitArith8(Emitter& e, const Insn& insn, bool sub, bool carry) {
			auto& a = e.a;
			const unsigned d = insn.Operand(0);
			e.LoadR8(A::w0, d);
			LoadY8(e, insn);
			if (carry) {
				e.LoadPSW(A::w2);
				e.AndImm(A::w2, A::w2, 0x80);
				a.lsr(A::w2, A::w2, 7);
			}
			else {
				a.mov(A::w2, A::wzr);
			}
			if (sub) Sub8(e);
			else Add8(e);
			ZS(e, false, carry);
			e.UpdateFlags(kArithMask, A::w2);
			if (insn.Hint() & CPU::H_WB) e.StoreR8(d, A::w0);
			return true;
		}

		// ADD16, CMP16 on register pairs or immediates.
		bool EmitArith16(Emitter& e, const Insn& insn, bool sub) {
			const unsigned d = insn.Operand(0);
			e.LoadR16(e.s0, d);
			LoadY16(e, insn);
			Chain16(e, sub);
			ZS(e, true, false);
			e.UpdateFlags(kArithMask, A::w2);
			if (insn.Hint() & CPU::H_WB) e.StoreR16(d, A::w0);
			return true;
		}

		// AND, OR, XOR on bytes.
		bool EmitLogic8(Emitter& e, const Insn& insn, U8Operation op) {
			auto& a = e.a;
			const unsigned d = insn.Operand(0);
			e.LoadR8(A::w0, d);
			LoadY8(e, insn);
			switch (op) {
			case U8Operation::AND: a.and_(A::w0, A::w0, A::w1); break;
			case U8Operation::OR: a.orr(A::w0, A::w0, A::w1); break;
			default: a.eor(A::w0, A::w0, A::w1); break;
			}
			a.mov(A::w2, A::wzr);
			ZS(e, false, false);
			e.UpdateFlags(kLogicMask, A::w2);
			if (insn.Hint() & CPU::H_WB) e.StoreR8(d, A::w0);
			return true;
		}

		// DAA and DAS. Correction and flags follow OP_DAA and OP_DAS. Both read
		// the PSW on entry (s0). DAA adds the correction, DAS subtracts it.
		bool EmitDecimal(Emitter& e, const Insn& insn, bool das) {
			auto& a = e.a;
			const unsigned d = insn.Operand(0);
			e.LoadR8(A::w0, d);
			e.LoadPSW(e.s0);
			a.mov(A::w1, A::wzr); // correction

			// corr |= 0x06 if (a & 0x0F) > 9 || HC
			auto set6 = a.new_label(), no6 = a.new_label();
			e.AndImm(A::w2, A::w0, 0x0F);
			e.CmpImm(A::w2, 9);
			a.b_hi(set6);
			e.TstImm(e.s0, 0x04);
			a.b_eq(no6);
			a.bind(set6);
			e.OrrImm(A::w1, A::w1, 0x06);
			a.bind(no6);

			// corr |= 0x60 if (a & 0xF0) > 0x90 || C
			auto set60 = a.new_label(), no60 = a.new_label();
			e.AndImm(A::w2, A::w0, 0xF0);
			e.CmpImm(A::w2, 0x90);
			a.b_hi(set60);
			e.TstImm(e.s0, 0x80);
			a.b_eq(no60);
			a.bind(set60);
			e.OrrImm(A::w1, A::w1, 0x60);
			a.bind(no60);

			if (!das) {
				// DAA only: corr |= 0x60 if (a & 0xF0) == 0x90 && (a & 0x0F) > 9 && !HC
				auto no3 = a.new_label();
				e.AndImm(A::w2, A::w0, 0xF0);
				e.CmpImm(A::w2, 0x90);
				a.b_ne(no3);
				e.AndImm(A::w2, A::w0, 0x0F);
				e.CmpImm(A::w2, 9);
				a.b_ls(no3);
				e.TstImm(e.s0, 0x04);
				a.b_ne(no3);
				e.OrrImm(A::w1, A::w1, 0x60);
				a.bind(no3);
			}

			a.mov(A::w2, A::wzr);
			if (das) Sub8(e);
			else Add8(e);
			// C is the adder's carry, or'ed with the original C.
			e.AndImm(e.s0, e.s0, 0x80);
			a.orr(A::w2, A::w2, e.s0);
			ZS(e, false, false);
			e.UpdateFlags(kDecimalMask, A::w2);
			if (insn.Hint() & CPU::H_WB) e.StoreR8(d, A::w0);
			return true;
		}

		// EXTBW: Rn+1 = sign of Rn (0x00 or 0xFF). Z and S from the new value.
		bool EmitExtbw(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned src = (insn.opcode & 0x00E0) >> 4;
			e.LoadR8(A::w0, src);
			a.sxtb(A::w0, A::w0);
			a.asr(A::w0, A::w0, 31);         // 0 or -1
			e.AndImm(A::w0, A::w0, 0xFF);
			e.StoreR8(src + 1, A::w0);
			a.mov(A::w2, A::wzr);
			ZS(e, false, false);
			e.UpdateFlags(kLogicMask, A::w2);
			return true;
		}
	} // namespace

	bool EmitAlu(Emitter& e, const Insn& insn) {
		auto& a = e.a;
		const auto op = insn.Operation();
		const bool two8 = insn.RegisterSize(0) == 1 && (insn.RegisterSize(1) == 0 || insn.RegisterSize(1) == 1);
		const bool two16 = insn.RegisterSize(0) == 2 && (insn.RegisterSize(1) == 0 || insn.RegisterSize(1) == 2);
		const bool one8 = insn.RegisterSize(0) == 1;
		const unsigned d = insn.Operand(0);
		const bool wb = (insn.Hint() & CPU::H_WB) != 0;

		switch (op) {
		case U8Operation::ADD:
			return two8 && EmitArith8(e, insn, false, false);
		case U8Operation::ADDC:
			return two8 && EmitArith8(e, insn, false, true);
		case U8Operation::SUB:
			return two8 && EmitArith8(e, insn, true, false);
		case U8Operation::SUBC:
			return two8 && EmitArith8(e, insn, true, true);
		case U8Operation::AND:
		case U8Operation::OR:
		case U8Operation::XOR:
			return two8 && EmitLogic8(e, insn, op);
		case U8Operation::MOV:
			if (!two8) return false;
			LoadY8(e, insn);
			a.mov(A::w0, A::w1);
			a.mov(A::w2, A::wzr);
			ZS(e, false, false);
			e.UpdateFlags(kLogicMask, A::w2);
			if (wb) e.StoreR8(d, A::w0);
			return true;
		case U8Operation::MOV16:
			if (!two16) return false;
			LoadY16(e, insn);
			a.mov(A::w0, e.s1);
			a.mov(A::w2, A::wzr);
			ZS(e, true, false);
			e.UpdateFlags(kLogicMask, A::w2);
			if (wb) e.StoreR16(d, A::w0);
			return true;
		case U8Operation::ADD16:
			return two16 && EmitArith16(e, insn, false);
		case U8Operation::CMP16:
			return two16 && EmitArith16(e, insn, true);
		case U8Operation::NEG:
			if (!one8) return false;
			// 0 - Rn: Sub8 with x = 0, y = Rn.
			a.mov(A::w0, A::wzr);
			e.LoadR8(A::w1, d);
			a.mov(A::w2, A::wzr);
			Sub8(e);
			ZS(e, false, false);
			e.UpdateFlags(kArithMask, A::w2);
			if (wb) e.StoreR8(d, A::w0);
			return true;
		case U8Operation::DAA:
			return one8 && EmitDecimal(e, insn, false);
		case U8Operation::DAS:
			return one8 && EmitDecimal(e, insn, true);
		case U8Operation::EXTBW:
			if (insn.RegisterSize(0) != 0) return false;
			return EmitExtbw(e, insn);
		default:
			return false;
		}
	}
} // namespace casioemu::jit::a64
#endif
