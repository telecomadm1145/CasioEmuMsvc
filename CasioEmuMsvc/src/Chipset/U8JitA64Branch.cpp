// U8 JIT AArch64 emitters: see U8JitEmitterA64.hpp for the rules, and
// U8JitBranch.cpp (x86-64) for the reference of every form.
// Branch group: B, BL, BC, RT, PSW_OR/AND, CPLC, MUL, DIV, NOP.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_A64
#include "U8JitEmitterA64.hpp"

namespace casioemu::jit::a64 {
	namespace {
		// Index of the single set bit in a PSW mask.
		constexpr int BitPos(unsigned mask) {
			int pos = 0;
			while (!((mask >> pos) & 1)) ++pos;
			return pos;
		}

		constexpr unsigned kC = CPU::PSW_C, kZ = CPU::PSW_Z, kS = CPU::PSW_S, kOV = CPU::PSW_OV;

		// PC (and CSR, for the long form) from the branch operand, as OP_B.
		void LoadBranchTarget(Emitter& e, const Insn& insn) {
			if (insn.Hint() & CPU::H_TI) {
				e.Mov(A::w0, uint32_t(insn.Operand(1)));
				e.Store(e.cpu.reg_csr.raw, A::w0);
				e.Mov(A::w0, uint32_t(insn.long_imm));
				e.Store(e.cpu.reg_pc.raw, A::w0);
			}
			else {
				e.LoadR16(A::w0, insn.Operand(1));
				e.Store(e.cpu.reg_pc.raw, A::w0);
			}
		}

		// w0 = PSW on entry; w1 = 1 if the condition code of BC holds (before
		// the negation for even codes). Clobbers w1 and w2 only.
		void EvaluateCondition(Emitter& e, unsigned cond) {
			auto& a = e.a;
			auto bit = [&](const A::Gp& dst, unsigned mask) {
				a.ubfx(dst, A::w0, BitPos(mask), 1);
			};
			switch (cond) {
			case 0: case 1: // C
				bit(A::w1, kC);
				break;
			case 2: case 3: // le = Z || C
				bit(A::w1, kZ);
				bit(A::w2, kC);
				a.orr(A::w1, A::w1, A::w2);
				break;
			case 4: case 5: // lts = OV ^ S
				bit(A::w1, kOV);
				bit(A::w2, kS);
				a.eor(A::w1, A::w1, A::w2);
				break;
			case 6: case 7: // les = lts || Z
				bit(A::w1, kOV);
				bit(A::w2, kS);
				a.eor(A::w1, A::w1, A::w2);
				bit(A::w2, kZ);
				a.orr(A::w1, A::w1, A::w2);
				break;
			case 8: case 9: // Z
				bit(A::w1, kZ);
				break;
			case 10: case 11: // OV
				bit(A::w1, kOV);
				break;
			default: // 12, 13: S
				bit(A::w1, kS);
				break;
			}
			if (!(cond & 1)) a.eor(A::w1, A::w1, 1u); // even codes are the negations
		}
	} // namespace

	bool EmitBranch(Emitter& e, const Insn& insn) {
		auto& a = e.a;
		switch (insn.Operation()) {
		case U8Operation::NOP:
			return true;

		case U8Operation::B:
			LoadBranchTarget(e, insn);
			e.EndBlock(insn);
			return true;

		case U8Operation::BL:
			e.Mov(A::w0, uint32_t(insn.next_pc));
			e.Store(e.cpu.reg_lr.raw, A::w0);
			e.Mov(A::w0, uint32_t(e.csr));
			e.Store(e.cpu.reg_lcsr.raw, A::w0);
			LoadBranchTarget(e, insn);
			e.EndBlock(insn);
			return true;

		case U8Operation::RT:
			e.Load(A::w0, e.cpu.reg_lcsr.raw);
			e.Store(e.cpu.reg_csr.raw, A::w0);
			e.Load(A::w0, e.cpu.reg_lr.raw);
			e.Store(e.cpu.reg_pc.raw, A::w0);
			e.EndBlock(insn);
			return true;

		case U8Operation::BC: {
			const unsigned cond = (insn.opcode >> 8) & 0x0F;
			const uint16_t next = insn.next_pc;
			// Displacement is relative to the sequential successor, in words.
			const uint16_t target = uint16_t(int(insn.next_pc) + int(int8_t(insn.Operand(0))) * 2);
			if (cond == 14) { // always
				e.Mov(A::w0, uint32_t(target));
				e.Store(e.cpu.reg_pc.raw, A::w0);
				e.EndBlock(insn);
				return true;
			}
			if (cond == 15) { // never
				e.Mov(A::w0, uint32_t(next));
				e.Store(e.cpu.reg_pc.raw, A::w0);
				e.EndBlock(insn);
				return true;
			}
			e.LoadPSW(A::w0);
			EvaluateCondition(e, cond);
			auto taken = a.new_label();
			a.cbnz(A::w1, taken);
			e.Mov(A::w0, uint32_t(next));
			e.Store(e.cpu.reg_pc.raw, A::w0);
			e.EndBlock(insn);
			a.bind(taken);
			e.Mov(A::w0, uint32_t(target));
			e.Store(e.cpu.reg_pc.raw, A::w0);
			e.EndBlock(insn);
			return true;
		}

		case U8Operation::PSW_OR:
			e.LoadPSW(A::w0);
			e.OrrImm(A::w0, A::w0, uint32_t(insn.opcode & 0xFF));
			e.StorePSW(A::w0);
			if (insn.opcode & 0x0008) { // EI: OP_PSW_OR sets isMIBlocked
				e.Mov(A::w0, 1);
				e.MovPtr(A::x9, e.mi_blocked);
				a.strb(A::w0, A::ptr(A::x9));
			}
			e.Mov(A::w0, uint32_t(insn.next_pc));
			e.Store(e.cpu.reg_pc.raw, A::w0);
			e.EndBlock(insn);
			return true;

		case U8Operation::PSW_AND:
			e.LoadPSW(A::w0);
			e.AndImm(A::w0, A::w0, uint32_t(insn.opcode & 0xFF));
			e.StorePSW(A::w0);
			e.Mov(A::w0, uint32_t(insn.next_pc));
			e.Store(e.cpu.reg_pc.raw, A::w0);
			e.EndBlock(insn);
			return true;

		case U8Operation::CPLC:
			e.LoadPSW(A::w0);
			e.EorImm(A::w0, A::w0, kC);
			e.StorePSW(A::w0);
			return true;

		case U8Operation::MUL: {
			// Rn+1:Rn = Rn(low byte) * Rm; Z = result is zero; C unchanged.
			e.LoadR8(A::w0, insn.Operand(0));
			e.LoadR8(A::w1, insn.Operand(1));
			a.mul(A::w0, A::w0, A::w1);
			e.StoreR16(insn.Operand(0), A::w0);
			e.CmpImm(A::w0, 0);
			a.cset(A::w2, A::CondCode::kEQ);
			a.lsl(A::w2, A::w2, BitPos(kZ));
			e.UpdateFlags(uint8_t(kZ), A::w2);
			return true;
		}

		case U8Operation::DIV: {
			// Rn+1:Rn / Rm: quotient to Rn+1:Rn, remainder to Rm (stored first,
			// so the quotient wins if Rm overlaps the pair). Divisor zero: no
			// register change, Z = C = 1. Otherwise C = 0 and Z = quotient zero.
			const unsigned pair = insn.Operand(0), divisor = insn.Operand(1);
			auto zero = a.new_label(), done = a.new_label();
			e.LoadR16(A::w0, pair);
			e.LoadR8(A::w1, divisor);
			a.cbz(A::w1, zero);
			a.udiv(A::w2, A::w0, A::w1);       // w2 = quotient
			a.msub(A::w3, A::w2, A::w1, A::w0); // w3 = dividend - quotient * divisor
			e.StoreR8(divisor, A::w3);
			e.StoreR16(pair, A::w2);
			e.CmpImm(A::w2, 0);
			a.cset(A::w3, A::CondCode::kEQ);
			a.lsl(A::w3, A::w3, BitPos(kZ));
			e.UpdateFlags(uint8_t(kZ | kC), A::w3);
			a.b(done);
			a.bind(zero);
			e.Mov(A::w3, uint32_t(kZ | kC));
			e.UpdateFlags(uint8_t(kZ | kC), A::w3);
			a.bind(done);
			return true;
		}

		default:
			return false;
		}
	}
} // namespace casioemu::jit::a64
#endif
