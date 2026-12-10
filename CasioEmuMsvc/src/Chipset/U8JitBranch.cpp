// U8 JIT emitters: see U8JitEmitter.hpp for the rules.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_X64
#include "U8JitEmitter.hpp"

namespace casioemu::jit {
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
			auto& a = e.a;
			if (insn.Hint() & CPU::H_TI) {
				a.mov(e.CSR(), uint32_t(insn.Operand(1)));
				a.mov(e.PC(), uint32_t(insn.long_imm));
			}
			else {
				e.LoadR16(x86::eax, insn.Operand(1));
				a.mov(e.PC(), x86::ax);
			}
		}

		// eax = PSW; ecx = 1 if the condition code of BC holds (before the
		// negation for even codes). Clobbers ecx and edx only.
		void EvaluateCondition(Emitter& e, unsigned cond) {
			auto& a = e.a;
			auto bit = [&](const x86::Gp& dst, unsigned mask) {
				a.mov(dst, x86::eax);
				a.shr(dst, BitPos(mask));
				a.and_(dst, 1);
			};
			switch (cond) {
			case 0: case 1: // C
				bit(x86::ecx, kC);
				break;
			case 2: case 3: // le = Z || C
				bit(x86::ecx, kZ);
				bit(x86::edx, kC);
				a.or_(x86::ecx, x86::edx);
				break;
			case 4: case 5: // lts = OV ^ S
				bit(x86::ecx, kOV);
				bit(x86::edx, kS);
				a.xor_(x86::ecx, x86::edx);
				break;
			case 6: case 7: // les = lts || Z
				bit(x86::ecx, kOV);
				bit(x86::edx, kS);
				a.xor_(x86::ecx, x86::edx);
				bit(x86::edx, kZ);
				a.or_(x86::ecx, x86::edx);
				break;
			case 8: case 9: // Z
				bit(x86::ecx, kZ);
				break;
			case 10: case 11: // OV
				bit(x86::ecx, kOV);
				break;
			default: // 12, 13: S
				bit(x86::ecx, kS);
				break;
			}
			if (!(cond & 1)) a.xor_(x86::ecx, 1); // even codes are the negations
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
			a.mov(e.LR(), uint32_t(insn.next_pc));
			a.mov(e.LCSR(), uint32_t(e.csr));
			LoadBranchTarget(e, insn);
			e.EndBlock(insn);
			return true;

		case U8Operation::RT:
			a.mov(x86::ax, e.LCSR());
			a.mov(e.CSR(), x86::ax);
			a.mov(x86::ax, e.LR());
			a.mov(e.PC(), x86::ax);
			e.EndBlock(insn);
			return true;

		case U8Operation::BC: {
			const unsigned cond = (insn.opcode >> 8) & 0x0F;
			const uint16_t next = insn.next_pc;
			// Displacement is relative to the sequential successor, in words.
			const uint16_t target = uint16_t(int(insn.next_pc) + int(int8_t(insn.Operand(0))) * 2);
			if (cond == 14) { // always
				a.mov(e.PC(), uint32_t(target));
				e.EndBlock(insn);
				return true;
			}
			if (cond == 15) { // never
				a.mov(e.PC(), uint32_t(next));
				e.EndBlock(insn);
				return true;
			}
			a.movzx(x86::eax, e.PSW());
			EvaluateCondition(e, cond);
			auto taken = a.new_label();
			a.test(x86::ecx, x86::ecx);
			a.jnz(taken);
			a.mov(e.PC(), uint32_t(next));
			e.EndBlock(insn);
			a.bind(taken);
			a.mov(e.PC(), uint32_t(target));
			e.EndBlock(insn);
			return true;
		}

		case U8Operation::PSW_OR:
			a.or_(e.PSW(), uint32_t(insn.opcode & 0xFF));
			if (insn.opcode & 0x0008) { // EI: OP_PSW_OR sets isMIBlocked
				a.mov(x86::rax, uint64_t(reinterpret_cast<uintptr_t>(e.mi_blocked)));
				a.mov(x86::byte_ptr(x86::rax), 1);
			}
			a.mov(e.PC(), uint32_t(insn.next_pc));
			e.EndBlock(insn);
			return true;

		case U8Operation::PSW_AND:
			a.and_(e.PSW(), uint32_t(insn.opcode & 0xFF));
			a.mov(e.PC(), uint32_t(insn.next_pc));
			e.EndBlock(insn);
			return true;

		case U8Operation::CPLC:
			a.xor_(e.PSW(), uint32_t(kC));
			return true;

		case U8Operation::MUL: {
			// Rn+1:Rn = Rn(low byte) * Rm; Z = result is zero; C unchanged.
			e.LoadR8(x86::eax, insn.Operand(0));
			e.LoadR8(x86::ecx, insn.Operand(1));
			a.imul(x86::eax, x86::ecx);
			e.StoreR16(insn.Operand(0), x86::eax);
			a.test(x86::eax, x86::eax);
			a.sete(x86::dl);
			a.movzx(x86::edx, x86::dl);
			a.shl(x86::edx, BitPos(kZ));
			e.UpdateFlags(uint8_t(kZ), x86::edx);
			return true;
		}

		case U8Operation::DIV: {
			// Rn+1:Rn / Rm: quotient to Rn+1:Rn, remainder to Rm (stored first,
			// so the quotient wins if Rm overlaps the pair). Divisor zero: no
			// register change, Z = C = 1. Otherwise C = 0 and Z = quotient zero.
			const unsigned pair = insn.Operand(0), divisor = insn.Operand(1);
			auto zero = a.new_label(), done = a.new_label();
			e.LoadR16(x86::eax, pair);
			e.LoadR8(x86::ecx, divisor);
			a.test(x86::ecx, x86::ecx);
			a.jz(zero);
			a.xor_(x86::edx, x86::edx);
			a.div(x86::ecx); // eax = quotient, edx = remainder
			e.StoreR8(divisor, x86::edx);
			e.StoreR16(pair, x86::eax);
			a.test(x86::eax, x86::eax);
			a.sete(x86::dl);
			a.movzx(x86::edx, x86::dl);
			a.shl(x86::edx, BitPos(kZ));
			e.UpdateFlags(uint8_t(kZ | kC), x86::edx);
			a.jmp(done);
			a.bind(zero);
			a.mov(x86::edx, uint32_t(kZ | kC));
			e.UpdateFlags(uint8_t(kZ | kC), x86::edx);
			a.bind(done);
			return true;
		}

		default:
			return false;
		}
	}
} // namespace casioemu::jit
#endif
