// U8 JIT emitters: see U8JitEmitter.hpp for the rules.
//
// ALU group: ADD, ADD16, ADDC, AND, MOV16, MOV, OR, XOR, CMP16, SUB, SUBC,
// NEG, DAA, DAS, EXTBW. Flag rules follow CPUArithmetic.cpp:
//  - C, OV and HC come from the byte adder (Add8). SUB adds ~x and inverts the
//    sum, so its C is the borrow-style carry of that addition.
//  - Z starts set. ZSCheck clears it for non-zero bytes. ADDC/SUBC keep it only
//    if PSW.Z was set on entry. Multi-byte ops test the full result.
//  - S is bit 7 of the last byte checked (bit 15 of the result for 16-bit ops).
//  - Writeback happens only with H_WB. SUB/SUBC without H_WB are CMP/CMPC.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_X64
#include "U8JitEmitter.hpp"

namespace casioemu::jit {
	namespace {
		// PSW bits written by each kind of instruction.
		constexpr uint8_t kArithMask = 0xF4;   // C, OV, HC, Z, S
		constexpr uint8_t kDecimalMask = 0xE4; // C, HC, Z, S (DAA/DAS leave OV alone)
		constexpr uint8_t kLogicMask = 0x60;   // Z, S

		// eax = x, ecx = y, edx = carry in (0 or 1).
		// Out: eax = (x + y + cin) & 0xFF, edx = C (0x80), OV (0x10), HC (0x04).
		// Clobbers ecx, r8d, r9d, r10d.
		// Carry into bit i of x + y + cin is bit i of (x ^ y ^ sum).
		void Add8(x86::Assembler& a) {
			a.mov(x86::r8d, x86::eax);
			a.add(x86::r8d, x86::ecx);
			a.add(x86::r8d, x86::edx);       // r8d = sum
			a.mov(x86::r9d, x86::eax);
			a.xor_(x86::r9d, x86::ecx);
			a.xor_(x86::r9d, x86::r8d);      // r9d bit i = carry into bit i
			a.mov(x86::r10d, x86::r8d);
			a.shr(x86::r10d, 1);
			a.and_(x86::r10d, uint32_t(0x80)); // r10d = C (carry out of bit 7)
			a.mov(x86::edx, x86::r9d);
			a.xor_(x86::edx, x86::r10d);     // bit 7: carry into bit 7 ^ C
			a.shr(x86::edx, 3);
			a.and_(x86::edx, uint32_t(0x10)); // OV
			a.mov(x86::ecx, x86::r9d);
			a.shr(x86::ecx, 2);
			a.and_(x86::ecx, uint32_t(0x04)); // HC (carry into bit 4)
			a.or_(x86::edx, x86::ecx);
			a.or_(x86::edx, x86::r10d);      // C
			a.movzx(x86::eax, x86::r8b);
		}

		// x - y - cin, as the interpreter computes it: Add8 on ~x, then the
		// sum is inverted. Same inputs and outputs as Add8. Clobbers as Add8.
		void Sub8(x86::Assembler& a) {
			a.not_(x86::eax);
			a.movzx(x86::eax, x86::al);
			Add8(a);
			a.xor_(x86::eax, uint32_t(0xFF));
		}

		// edx |= S and Z of the result in eax (bit 7, or bit 15 when wide).
		// gated: Z is kept only if PSW.Z was set on entry (ADDC, SUBC).
		// Clobbers ecx and esi. edx must hold the other flag bits.
		void ZS(Emitter& e, bool wide, bool gated) {
			auto& a = e.a;
			a.mov(x86::ecx, x86::eax);
			a.and_(x86::ecx, uint32_t(wide ? 0x8000 : 0x80));
			a.shr(x86::ecx, wide ? 10 : 2); // to bit 5
			a.or_(x86::edx, x86::ecx);
			a.xor_(x86::esi, x86::esi);
			a.test(x86::eax, x86::eax);
			a.sete(x86::sil);
			a.shl(x86::esi, 6);             // Z
			if (gated) {
				a.movzx(x86::ecx, e.PSW());
				a.and_(x86::ecx, uint32_t(0x40));
				a.and_(x86::esi, x86::ecx);
			}
			a.or_(x86::edx, x86::esi);
		}

		// ecx = Rs (8-bit) or the 8-bit immediate.
		void LoadY8(Emitter& e, const Insn& insn) {
			if (insn.RegisterSize(1)) e.LoadR8(x86::ecx, insn.Operand(1));
			else e.a.mov(x86::ecx, uint32_t(insn.Operand(1)));
		}

		// edi = Rs pair, or the immediate. A 7-bit immediate with H_IE is
		// sign-extended to 16 bits, as OP_ADD16 and OP_MOV16 do.
		void LoadY16(Emitter& e, const Insn& insn) {
			if (insn.RegisterSize(1)) {
				e.LoadR16(x86::edi, insn.Operand(1));
				return;
			}
			uint32_t value = insn.Operand(1);
			if (insn.Hint() & CPU::H_IE)
				value |= (value & 0x40) ? 0xFF80u : 0u;
			e.a.mov(x86::edi, value);
		}

		// 16-bit add or subtract on esi (X) and edi (Y). X is the destination
		// value. Out: eax = 16-bit result, edx = flags from the high byte
		// (C, OV, HC). The low byte's carry feeds the high byte.
		void Chain16(x86::Assembler& a, bool sub) {
			a.mov(x86::eax, x86::esi);
			a.and_(x86::eax, uint32_t(0xFF));
			a.mov(x86::ecx, x86::edi);
			a.and_(x86::ecx, uint32_t(0xFF));
			a.xor_(x86::edx, x86::edx);
			if (sub) Sub8(a);
			else Add8(a);
			a.mov(x86::ebp, x86::eax);      // low result
			a.mov(x86::r15d, x86::edx);     // low flags
			a.mov(x86::eax, x86::esi);
			a.shr(x86::eax, 8);
			a.mov(x86::ecx, x86::edi);
			a.shr(x86::ecx, 8);
			a.mov(x86::edx, x86::r15d);
			a.shr(x86::edx, 7);
			a.and_(x86::edx, uint32_t(1));  // carry from the low byte
			if (sub) Sub8(a);
			else Add8(a);
			a.shl(x86::eax, 8);
			a.or_(x86::eax, x86::ebp);
		}

		// ADD, ADDC, SUB, SUBC, CMP, CMPC on bytes.
		bool EmitArith8(Emitter& e, const Insn& insn, bool sub, bool carry) {
			auto& a = e.a;
			const unsigned d = insn.Operand(0);
			e.LoadR8(x86::eax, d);
			LoadY8(e, insn);
			if (carry) {
				a.movzx(x86::edx, e.PSW());
				a.and_(x86::edx, uint32_t(0x80));
				a.shr(x86::edx, 7);
			}
			else {
				a.xor_(x86::edx, x86::edx);
			}
			if (sub) Sub8(a);
			else Add8(a);
			ZS(e, false, carry);
			e.UpdateFlags(kArithMask, x86::edx);
			if (insn.Hint() & CPU::H_WB) e.StoreR8(d, x86::eax);
			return true;
		}

		// ADD16, CMP16 on register pairs or immediates.
		bool EmitArith16(Emitter& e, const Insn& insn, bool sub) {
			auto& a = e.a;
			const unsigned d = insn.Operand(0);
			e.LoadR16(x86::esi, d);
			LoadY16(e, insn);
			Chain16(a, sub);
			ZS(e, true, false);
			e.UpdateFlags(kArithMask, x86::edx);
			if (insn.Hint() & CPU::H_WB) e.StoreR16(d, x86::eax);
			return true;
		}

		// AND, OR, XOR on bytes.
		bool EmitLogic8(Emitter& e, const Insn& insn, U8Operation op) {
			auto& a = e.a;
			const unsigned d = insn.Operand(0);
			e.LoadR8(x86::eax, d);
			LoadY8(e, insn);
			switch (op) {
			case U8Operation::AND: a.and_(x86::eax, x86::ecx); break;
			case U8Operation::OR: a.or_(x86::eax, x86::ecx); break;
			default: a.xor_(x86::eax, x86::ecx); break;
			}
			a.xor_(x86::edx, x86::edx);
			ZS(e, false, false);
			e.UpdateFlags(kLogicMask, x86::edx);
			if (insn.Hint() & CPU::H_WB) e.StoreR8(d, x86::eax);
			return true;
		}

		// DAA and DAS. Correction and flags follow OP_DAA and OP_DAS. Both read
		// the PSW on entry (esi). DAA adds the correction, DAS subtracts it.
		bool EmitDecimal(Emitter& e, const Insn& insn, bool das) {
			auto& a = e.a;
			const unsigned d = insn.Operand(0);
			e.LoadR8(x86::eax, d);
			a.movzx(x86::esi, e.PSW());
			a.xor_(x86::ecx, x86::ecx); // correction

			// corr |= 0x06 if (a & 0x0F) > 9 || HC
			auto set6 = a.new_label(), no6 = a.new_label();
			a.mov(x86::edx, x86::eax);
			a.and_(x86::edx, uint32_t(0x0F));
			a.cmp(x86::edx, 9);
			a.ja(set6);
			a.test(x86::esi, uint32_t(0x04));
			a.jz(no6);
			a.bind(set6);
			a.or_(x86::ecx, uint32_t(0x06));
			a.bind(no6);

			// corr |= 0x60 if (a & 0xF0) > 0x90 || C
			auto set60 = a.new_label(), no60 = a.new_label();
			a.mov(x86::edx, x86::eax);
			a.and_(x86::edx, uint32_t(0xF0));
			a.cmp(x86::edx, 0x90);
			a.ja(set60);
			a.test(x86::esi, uint32_t(0x80));
			a.jz(no60);
			a.bind(set60);
			a.or_(x86::ecx, uint32_t(0x60));
			a.bind(no60);

			if (!das) {
				// DAA only: corr |= 0x60 if (a & 0xF0) == 0x90 && (a & 0x0F) > 9 && !HC
				auto no3 = a.new_label();
				a.mov(x86::edx, x86::eax);
				a.and_(x86::edx, uint32_t(0xF0));
				a.cmp(x86::edx, 0x90);
				a.jne(no3);
				a.mov(x86::edx, x86::eax);
				a.and_(x86::edx, uint32_t(0x0F));
				a.cmp(x86::edx, 9);
				a.jbe(no3);
				a.test(x86::esi, uint32_t(0x04));
				a.jnz(no3);
				a.or_(x86::ecx, uint32_t(0x60));
				a.bind(no3);
			}

			a.xor_(x86::edx, x86::edx);
			if (das) Sub8(a);
			else Add8(a);
			// C is the adder's carry, or'ed with the original C.
			a.and_(x86::esi, uint32_t(0x80));
			a.or_(x86::edx, x86::esi);
			ZS(e, false, false);
			e.UpdateFlags(kDecimalMask, x86::edx);
			if (insn.Hint() & CPU::H_WB) e.StoreR8(d, x86::eax);
			return true;
		}

		// EXTBW: Rn+1 = sign of Rn (0x00 or 0xFF). Z and S from the new value.
		bool EmitExtbw(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned src = (insn.opcode & 0x00E0) >> 4;
			a.movsx(x86::eax, e.R(src));
			a.sar(x86::eax, 31);            // 0 or -1
			a.and_(x86::eax, uint32_t(0xFF));
			e.StoreR8(src + 1, x86::eax);
			a.xor_(x86::edx, x86::edx);
			ZS(e, false, false);
			e.UpdateFlags(kLogicMask, x86::edx);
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
			a.mov(x86::eax, x86::ecx);
			a.xor_(x86::edx, x86::edx);
			ZS(e, false, false);
			e.UpdateFlags(kLogicMask, x86::edx);
			if (wb) e.StoreR8(d, x86::eax);
			return true;
		case U8Operation::MOV16:
			if (!two16) return false;
			LoadY16(e, insn);
			a.mov(x86::eax, x86::edi);
			a.xor_(x86::edx, x86::edx);
			ZS(e, true, false);
			e.UpdateFlags(kLogicMask, x86::edx);
			if (wb) e.StoreR16(d, x86::eax);
			return true;
		case U8Operation::ADD16:
			return two16 && EmitArith16(e, insn, false);
		case U8Operation::CMP16:
			return two16 && EmitArith16(e, insn, true);
		case U8Operation::NEG:
			if (!one8) return false;
			// 0 - Rn: Sub8 with x = 0, y = Rn.
			a.xor_(x86::eax, x86::eax);
			e.LoadR8(x86::ecx, d);
			a.xor_(x86::edx, x86::edx);
			Sub8(a);
			ZS(e, false, false);
			e.UpdateFlags(kArithMask, x86::edx);
			if (wb) e.StoreR8(d, x86::eax);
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
} // namespace casioemu::jit
#endif
