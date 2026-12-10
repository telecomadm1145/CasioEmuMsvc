// U8 JIT emitters: see U8JitEmitter.hpp for the rules.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_X64
#include "U8JitEmitter.hpp"

namespace casioemu::jit {
	namespace {
		// Interpreter-owned scratch registers that survive Read8/Write8.
		const x86::Gp s0 = Emitter::s0, s1 = Emitter::s1, s2 = Emitter::s2, s3 = Emitter::s3;

		constexpr uint32_t Log2(uint32_t v) { return v <= 1 ? 0 : 1 + Log2(v >> 1); }

		template <typename T>
		int32_t OffsetOf(const CPU& cpu, const T& member) {
			return int32_t(reinterpret_cast<const char*>(&member) - reinterpret_cast<const char*>(&cpu));
		}

		// r10 = &array[PSW & PSW_ELEVEL].raw. Clobbers ecx and r10.
		template <typename E, size_t N>
		void LevelAddr(Emitter& e, const E (&array)[N]) {
			auto& a = e.a;
			const int32_t base = OffsetOf(e.cpu, array[0].raw);
			const int32_t stride = OffsetOf(e.cpu, array[1].raw) - base;
			a.movzx(x86::ecx, e.PSW());
			a.and_(x86::ecx, uint32_t(CPU::PSW_ELEVEL));
			a.imul(x86::ecx, x86::ecx, stride);
			a.lea(x86::r10, x86::ptr(Emitter::kCpu, base));
			a.add(x86::r10, x86::rcx);
		}

		// r8d = (s0 + ix) & 0xFFFF: the 16-bit address of a LoadStore byte.
		void Address16(Emitter& e, int ix) {
			auto& a = e.a;
			a.mov(x86::r8d, s0);
			if (ix) a.add(x86::r8d, uint32_t(ix));
			a.and_(x86::r8d, 0xFFFF);
		}

		void LoadCr8(Emitter& e, const x86::Gp& dst, unsigned n) {
			auto m = e.Field(e.cpu.reg_cr[n].raw);
			m.set_size(1);
			e.a.movzx(dst, m);
		}

		// CR(n) = low byte of src, zero-extended into the 16-bit raw value.
		void StoreCr8(Emitter& e, unsigned n, const x86::Gp& src) {
			e.a.movzx(x86::r10d, src.r8());
			e.a.mov(e.Field(e.cpu.reg_cr[n].raw), x86::r10w);
		}

		// EA = (EA + size) with the post-increment rules of CPU::BumpEA.
		void BumpEA(Emitter& e, unsigned size) {
			auto& a = e.a;
			a.movzx(x86::eax, e.EA());
			a.add(x86::eax, uint32_t(size));
			if (size != 1) a.and_(x86::eax, 0xFFFE);
			a.mov(e.EA(), x86::ax);
		}

		// ---- Load/store (LS_*) ---------------------------------------------
		void EmitLoadStore(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const uint32_t length = insn.Hint() >> 8;
			const unsigned reg_base = insn.Operand(0);
			const bool store = insn.Hint() & CPU::H_ST;
			const bool bump = insn.Hint() & CPU::H_IA;

			// Offset (16 bits) into s0, as the interpreter's LoadStore receives it.
			switch (insn.Operation()) {
			case U8Operation::LS_EA:
				a.movzx(s0, e.EA());
				break;
			case U8Operation::LS_R:
				e.LoadR16(s0, insn.Operand(1));
				break;
			case U8Operation::LS_I_R:
				e.LoadR16(s0, insn.Operand(1));
				a.add(s0, uint32_t(insn.long_imm));
				break;
			case U8Operation::LS_BP:
			case U8Operation::LS_FP: {
				uint32_t disp = insn.Operand(1);
				if (disp & 0x20) disp |= 0xFFC0;
				e.LoadR16(s0, insn.Operation() == U8Operation::LS_BP ? 12 : 14);
				a.add(s0, disp);
				break;
			}
			default: // LS_I
				a.mov(s0, uint32_t(insn.long_imm));
				break;
			}
			a.and_(s0, 0xFFFF);
			if (length % 2 == 0) a.and_(s0, 0xFFFE);

			if (store) {
				for (int ix = int(length) - 1; ix >= 0; --ix) {
					Address16(e, ix);
					e.LoadR8(x86::r9d, reg_base + ix);
					e.Write8(x86::r8d, x86::r9d, insn);
				}
			}
			else {
				// s1 = OR of the loaded bytes (Z), s2 = last byte (S).
				a.mov(s1, 0);
				a.mov(s2, 0);
				for (int ix = 0; ix < int(length); ++ix) {
					Address16(e, ix);
					e.Read8(x86::r9d, x86::r8d, insn);
					e.StoreR8(reg_base + ix, x86::r9d);
					a.or_(s1, x86::r9d);
					a.mov(s2, x86::r9d);
				}
				a.mov(x86::eax, 0);
				a.mov(x86::ecx, 0);
				a.test(s1, s1);
				a.sete(x86::al);
				a.test(s2, 0x80);
				a.setne(x86::cl);
				a.shl(x86::eax, Log2(CPU::PSW_Z));
				a.shl(x86::ecx, Log2(CPU::PSW_S));
				a.or_(x86::eax, x86::ecx);
				e.UpdateFlags(uint8_t(CPU::PSW_Z | CPU::PSW_S), x86::eax);
			}

			if (bump) BumpEA(e, length);
		}

		// ---- EA register transfer ------------------------------------------
		void EmitLea(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			if (insn.RegisterSize(1)) e.LoadR16(s0, insn.Operand(1));
			else a.mov(s0, 0);
			if (insn.Hint() & CPU::H_TI) a.add(s0, uint32_t(insn.long_imm));
			a.mov(e.EA(), s0.r16());
		}

		// ---- Stack ----------------------------------------------------------
		void EmitPush(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned n = insn.RegisterSize(1);
			const unsigned index = insn.Operand(1);
			const unsigned push_size = n == 1 ? 2 : n;
			a.movzx(s0, e.SP());
			a.sub(s0, push_size);
			a.and_(s0, 0xFFFF);
			a.mov(e.SP(), s0.r16());
			// Addresses are reg_sp + ix without 16-bit truncation.
			for (int ix = int(n) - 1; ix >= 0; --ix) {
				a.mov(x86::r8d, s0);
				if (ix) a.add(x86::r8d, uint32_t(ix));
				e.LoadR8(x86::r9d, index + ix);
				e.Write8(x86::r8d, x86::r9d, insn);
			}
		}

		void EmitPop(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned n = insn.RegisterSize(0);
			const unsigned index = insn.Operand(0);
			const unsigned pop_size = n == 1 ? 2 : n;
			a.movzx(s0, e.SP());
			for (int ix = 0; ix < int(n); ++ix) {
				a.mov(x86::r8d, s0);
				if (ix) a.add(x86::r8d, uint32_t(ix));
				e.Read8(x86::r9d, x86::r8d, insn);
				e.StoreR8(index + ix, x86::r9d);
			}
			a.add(s0, pop_size);
			a.mov(e.SP(), s0.r16());
		}

		// Pushes the 16-bit value in s3 (Push16 of the interpreter).
		void PushS3(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			a.movzx(s0, e.SP());
			a.sub(s0, 2);
			a.and_(s0, 0xFFFF);
			a.mov(e.SP(), s0.r16());
			a.mov(x86::r8d, s0);
			a.add(x86::r8d, 1);
			a.mov(x86::r9d, s3);
			a.shr(x86::r9d, 8);
			e.Write8(x86::r8d, x86::r9d, insn);
			a.mov(x86::r8d, s0);
			a.movzx(x86::r9d, s3.r8());
			e.Write8(x86::r8d, x86::r9d, insn);
		}

		void EmitPushl(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned mask = insn.Operand(1);
			const bool large = e.cpu.memory_model == CPU::MM_LARGE;
			if (mask & 2) {
				if (large) {
					LevelAddr(e, e.cpu.reg_ecsr);
					a.movzx(s3, x86::word_ptr(x86::r10));
					PushS3(e, insn);
				}
				LevelAddr(e, e.cpu.reg_elr);
				a.movzx(s3, x86::word_ptr(x86::r10));
				PushS3(e, insn);
			}
			if (mask & 4) {
				LevelAddr(e, e.cpu.reg_epsw);
				a.movzx(s3, x86::byte_ptr(x86::r10));
				PushS3(e, insn);
			}
			if (mask & 8) {
				if (large) {
					a.movzx(s3, e.LCSR());
					PushS3(e, insn);
				}
				a.movzx(s3, e.LR());
				PushS3(e, insn);
			}
			if (mask & 1) {
				a.movzx(s3, e.EA());
				PushS3(e, insn);
			}
		}

		void EmitAddsp(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			uint32_t delta = insn.Operand(0);
			if (delta & 0x80) delta |= 0xFF00;
			a.movzx(x86::eax, e.SP());
			a.add(x86::eax, delta);
			if (e.cpu.cpu_model == CPU::CM_NX_U16) a.and_(x86::eax, 0xFFFE);
			a.mov(e.SP(), x86::ax);
		}

		// ---- Control registers (CTRL) ----------------------------------------
		bool EmitCtrl(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned kind = insn.Hint() >> 8;
			switch (kind) {
			case 1: // ECSR[level] = Rn
				a.movzx(x86::eax, e.R(insn.Operand(1)));
				LevelAddr(e, e.cpu.reg_ecsr);
				a.mov(x86::word_ptr(x86::r10), x86::ax);
				return true;
			case 2: // ELR[level] = Rn+1:Rn
				e.LoadR16(x86::eax, insn.Operand(1));
				LevelAddr(e, e.cpu.reg_elr);
				a.mov(x86::word_ptr(x86::r10), x86::ax);
				return true;
			case 3: { // if level: EPSW[level] = Rn
				auto skip = a.new_label();
				a.movzx(x86::ecx, e.PSW());
				a.and_(x86::ecx, uint32_t(CPU::PSW_ELEVEL));
				a.jz(skip);
				LevelAddr(e, e.cpu.reg_epsw);
				a.movzx(x86::eax, e.R(insn.Operand(1)));
				a.mov(x86::word_ptr(x86::r10), x86::ax);
				a.bind(skip);
				return true;
			}
			case 4: // Rn+1:Rn = ELR[level]
				LevelAddr(e, e.cpu.reg_elr);
				a.movzx(x86::eax, x86::word_ptr(x86::r10));
				e.StoreR16(insn.Operand(0), x86::eax);
				return true;
			case 5: // Rn+1:Rn = SP
				a.movzx(x86::eax, e.SP());
				e.StoreR16(insn.Operand(0), x86::eax);
				return true;
			case 8: // Rn = low byte of ECSR[level]
				LevelAddr(e, e.cpu.reg_ecsr);
				a.movzx(x86::eax, x86::word_ptr(x86::r10));
				e.StoreR8(insn.Operand(0), x86::eax);
				return true;
			case 9: { // Rn = EPSW[level], else 0xFF (U16) or Rn unchanged
				auto zero = a.new_label(), done = a.new_label();
				a.movzx(x86::ecx, e.PSW());
				a.and_(x86::ecx, uint32_t(CPU::PSW_ELEVEL));
				a.jz(zero);
				LevelAddr(e, e.cpu.reg_epsw);
				a.movzx(x86::eax, x86::word_ptr(x86::r10));
				a.jmp(done);
				a.bind(zero);
				if (e.cpu.cpu_model == CPU::CM_NX_U16) a.mov(x86::eax, 0xFF);
				else e.LoadR8(x86::eax, insn.Operand(0));
				a.bind(done);
				e.StoreR8(insn.Operand(0), x86::eax);
				return true;
			}
			case 10: // Rn = PSW
				a.movzx(x86::eax, e.PSW());
				e.StoreR8(insn.Operand(0), x86::eax);
				return true;
			case 11: // SP = Rn+1:Rn (U16: bit 0 cleared)
				e.LoadR16(x86::eax, insn.Operand(1));
				if (e.cpu.cpu_model == CPU::CM_NX_U16) a.and_(x86::eax, 0xFFFE);
				a.mov(e.SP(), x86::ax);
				return true;
			case 6: // PSW = Rn (8-bit write, zero-extended into the raw value)
				a.movzx(x86::eax, e.R(insn.Operand(1)));
				a.mov(e.Field(e.cpu.reg_psw.raw), x86::ax);
				a.mov(e.PC(), uint32_t(insn.next_pc));
				e.EndBlock(insn);
				return true;
			case 7: // PSW = imm8
				a.mov(e.Field(e.cpu.reg_psw.raw), uint32_t(insn.Operand(1)));
				a.mov(e.PC(), uint32_t(insn.next_pc));
				e.EndBlock(insn);
				return true;
			default:
				return false;
			}
		}

		// ---- INC_EA / DEC_EA -------------------------------------------------
		void EmitIncDec(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const bool dec = insn.Operation() == U8Operation::DEC_EA;
			a.movzx(x86::r8d, e.EA());
			e.Read8(s0, x86::r8d, insn); // s0 = v
			// x86 OF/ZF/SF of v +/- 1 equal the 8-bit OV/Z/S of the handler;
			// HC is tested directly. C is not changed.
			a.mov(x86::eax, s0);
			a.mov(x86::ecx, 0);
			a.mov(x86::edx, 0);
			a.mov(x86::r8d, 0);
			if (dec) a.sub(x86::al, 1);
			else a.add(x86::al, 1);
			a.seto(x86::cl);
			a.sete(x86::dl);
			a.sets(x86::r8b);
			a.mov(s1, x86::eax); // result
			a.shl(x86::ecx, Log2(CPU::PSW_OV));
			a.shl(x86::edx, Log2(CPU::PSW_Z));
			a.shl(x86::r8d, Log2(CPU::PSW_S));
			a.or_(x86::ecx, x86::edx);
			a.or_(x86::ecx, x86::r8d);
			a.mov(x86::edx, s0);
			a.and_(x86::edx, 0xF);
			a.mov(x86::r8d, 0);
			a.cmp(x86::edx, dec ? 0 : 0xF);
			a.sete(x86::r8b);
			a.shl(x86::r8d, Log2(CPU::PSW_HC));
			a.or_(x86::ecx, x86::r8d);
			a.mov(s2, x86::ecx);
			a.movzx(x86::r8d, e.EA());
			e.Write8(x86::r8d, s1, insn);
			e.UpdateFlags(uint8_t(CPU::PSW_Z | CPU::PSW_S | CPU::PSW_OV | CPU::PSW_HC), s2);
		}

		// ---- Bit access (BITMOD) ---------------------------------------------
		void EmitBitmod(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const uint32_t bit = 1u << insn.Operand(1);
			const uint16_t op = insn.opcode & 0x000F;
			const bool memory = insn.Hint() & CPU::H_TI;
			if (memory) {
				a.mov(x86::r8d, uint32_t(insn.long_imm));
				e.Read8(s0, x86::r8d, insn);
			}
			else {
				e.LoadR8(s0, insn.Operand(0));
			}
			// Z = bit clear (set by the handler; S, C, OV, HC unchanged).
			a.mov(s1, 0);
			a.test(s0, bit);
			a.sete(s1.r8());
			a.shl(s1, Log2(CPU::PSW_Z));
			if (op == 0) a.or_(s0, bit);
			else if (op == 2) a.and_(s0, 0xFF & ~bit);
			if (op != 1) {
				if (memory) {
					a.mov(x86::r8d, uint32_t(insn.long_imm));
					e.Write8(x86::r8d, s0, insn);
				}
				else {
					e.StoreR8(insn.Operand(0), s0);
				}
			}
			e.UpdateFlags(uint8_t(CPU::PSW_Z), s1);
		}

		// ---- Coprocessor (CR_R, CR_EA) ---------------------------------------
		void EmitCrR(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned op0 = (insn.opcode >> 8) & 0xF;
			const unsigned op1 = (insn.opcode >> 4) & 0xF;
			// Whole 16-bit raw values are copied (implicit Register copy).
			if (insn.Hint() & CPU::H_ST) {
				a.movzx(x86::eax, e.Field(e.cpu.reg_cr[op1].raw));
				a.mov(e.Field(e.cpu.reg_r[op0].raw), x86::ax);
			}
			else {
				a.movzx(x86::eax, e.Field(e.cpu.reg_r[op1].raw));
				a.mov(e.Field(e.cpu.reg_cr[op0].raw), x86::ax);
			}
		}

		void EmitCrEa(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned size = insn.Hint() >> 8;
			const unsigned op0 = (insn.opcode >> 8) & 0xF;
			const bool store = insn.Hint() & CPU::H_ST;
			const bool bump = insn.Hint() & CPU::H_IA;
			a.movzx(s0, e.EA());
			if (store) {
				for (int ix = int(size) - 1; ix >= 0; --ix) {
					Address16(e, ix);
					LoadCr8(e, x86::r9d, op0 + ix);
					e.Write8(x86::r8d, x86::r9d, insn);
				}
			}
			else {
				for (int ix = 0; ix < int(size); ++ix) {
					Address16(e, ix);
					e.Read8(x86::r9d, x86::r8d, insn);
					StoreCr8(e, op0 + ix, x86::r9d);
				}
			}
			if (bump) BumpEA(e, size);
		}
	} // namespace

	bool EmitMemory(Emitter& e, const Insn& insn) {
		switch (insn.Operation()) {
		case U8Operation::LS_EA: case U8Operation::LS_R: case U8Operation::LS_I_R:
		case U8Operation::LS_BP: case U8Operation::LS_FP: case U8Operation::LS_I:
			EmitLoadStore(e, insn);
			return true;
		case U8Operation::LEA:
			EmitLea(e, insn);
			return true;
		case U8Operation::PUSH:
			EmitPush(e, insn);
			return true;
		case U8Operation::PUSHL:
			EmitPushl(e, insn);
			return true;
		case U8Operation::POP:
			EmitPop(e, insn);
			return true;
		case U8Operation::ADDSP:
			EmitAddsp(e, insn);
			return true;
		case U8Operation::CTRL:
			return EmitCtrl(e, insn);
		case U8Operation::INC_EA: case U8Operation::DEC_EA:
			EmitIncDec(e, insn);
			return true;
		case U8Operation::BITMOD:
			EmitBitmod(e, insn);
			return true;
		case U8Operation::CR_R:
			EmitCrR(e, insn);
			return true;
		case U8Operation::CR_EA:
			EmitCrEa(e, insn);
			return true;
		default:
			return false;
		}
	}
} // namespace casioemu::jit
#endif
