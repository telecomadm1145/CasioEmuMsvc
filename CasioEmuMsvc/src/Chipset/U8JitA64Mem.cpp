// U8 JIT AArch64 emitters: see U8JitEmitterA64.hpp for the rules, and
// U8JitMem.cpp (x86-64) for the reference of every form.
// Memory group: load/store, LEA, PUSH/POP/PUSHL, ADDSP, CTRL, INC/DEC EA, BITMOD, CR_R/CR_EA.
#include "U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_A64
#include "U8JitEmitterA64.hpp"

namespace casioemu::jit::a64 {
	namespace {
		// Interpreter-owned scratch registers that survive Read8/Write8.
		const Gp s0 = Emitter::s0, s1 = Emitter::s1, s2 = Emitter::s2, s3 = Emitter::s3;

		constexpr uint32_t Log2(uint32_t v) { return v <= 1 ? 0 : 1 + Log2(v >> 1); }

		// reg <<= shift (nothing for shift 0).
		void ShiftUp(Emitter& e, const Gp& reg, uint32_t shift) {
			if (shift) e.a.lsl(reg, reg, shift);
		}

		// x10 = &array[PSW & PSW_ELEVEL].raw. Clobbers w9, w10.
		template <typename E, size_t N>
		void LevelAddr(Emitter& e, const E (&array)[N]) {
			auto& a = e.a;
			const int32_t base = e.Offset(array[0].raw);
			const int32_t stride = e.Offset(array[1].raw) - base;
			e.LoadPSW(A::w10);
			e.AndImm(A::w10, A::w10, uint32_t(CPU::PSW_ELEVEL));
			e.Mov(A::w9, uint32_t(stride));
			a.mul(A::w10, A::w10, A::w9);
			e.AddImm(A::w10, A::w10, uint32_t(base));
			a.add(A::x10, Emitter::kCpu, A::x10);
		}

		// w8 = (s0 + ix) & 0xFFFF: the 16-bit address of a LoadStore byte.
		void Address16(Emitter& e, int ix) {
			e.AddImm(A::w8, s0, uint32_t(ix));
			e.AndImm(A::w8, A::w8, 0xFFFF);
		}

		// EA = (EA + size) with the post-increment rules of CPU::BumpEA.
		void BumpEA(Emitter& e, unsigned size) {
			e.Load(A::w0, e.cpu.reg_ea.raw);
			e.AddImm(A::w0, A::w0, size);
			if (size != 1) e.AndImm(A::w0, A::w0, 0xFFFE);
			e.Store(e.cpu.reg_ea.raw, A::w0);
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
				e.Load(s0, e.cpu.reg_ea.raw);
				break;
			case U8Operation::LS_R:
				e.LoadR16(s0, insn.Operand(1));
				break;
			case U8Operation::LS_I_R:
				e.LoadR16(s0, insn.Operand(1));
				e.AddImm(s0, s0, uint32_t(insn.long_imm));
				break;
			case U8Operation::LS_BP:
			case U8Operation::LS_FP: {
				uint32_t disp = insn.Operand(1);
				if (disp & 0x20) disp |= 0xFFC0;
				e.LoadR16(s0, insn.Operation() == U8Operation::LS_BP ? 12 : 14);
				e.AddImm(s0, s0, disp);
				break;
			}
			default: // LS_I
				e.Mov(s0, uint32_t(insn.long_imm));
				break;
			}
			e.AndImm(s0, s0, 0xFFFF);
			if (length % 2 == 0) e.AndImm(s0, s0, 0xFFFE);

			if (store) {
				for (int ix = int(length) - 1; ix >= 0; --ix) {
					Address16(e, ix);
					e.LoadR8(A::w9, reg_base + ix);
					e.Write8(A::w8, A::w9, insn);
				}
			}
			else {
				// s1 = OR of the loaded bytes (Z), s2 = last byte (S).
				e.Mov(s1, 0);
				e.Mov(s2, 0);
				for (int ix = 0; ix < int(length); ++ix) {
					Address16(e, ix);
					e.Read8(A::w9, A::w8, insn);
					e.StoreR8(reg_base + ix, A::w9);
					a.orr(s1, s1, A::w9);
					a.mov(s2, A::w9);
				}
				e.CmpImm(s1, 0);
				a.cset(A::w0, A::CondCode::kEQ);
				ShiftUp(e, A::w0, Log2(CPU::PSW_Z));
				e.TstImm(s2, 0x80);
				a.cset(A::w1, A::CondCode::kNE);
				ShiftUp(e, A::w1, Log2(CPU::PSW_S));
				a.orr(A::w0, A::w0, A::w1);
				e.UpdateFlags(uint8_t(CPU::PSW_Z | CPU::PSW_S), A::w0);
			}

			if (bump) BumpEA(e, length);
		}

		// ---- EA register transfer ------------------------------------------
		void EmitLea(Emitter& e, const Insn& insn) {
			if (insn.RegisterSize(1)) e.LoadR16(s0, insn.Operand(1));
			else e.Mov(s0, 0);
			if (insn.Hint() & CPU::H_TI) e.AddImm(s0, s0, uint32_t(insn.long_imm));
			e.Store(e.cpu.reg_ea.raw, s0);
		}

		// ---- Stack ----------------------------------------------------------
		void EmitPush(Emitter& e, const Insn& insn) {
			const unsigned n = insn.RegisterSize(1);
			const unsigned index = insn.Operand(1);
			const unsigned push_size = n == 1 ? 2 : n;
			e.Load(s0, e.cpu.reg_sp.raw);
			e.SubImm(s0, s0, push_size);
			e.AndImm(s0, s0, 0xFFFF);
			e.Store(e.cpu.reg_sp.raw, s0);
			// Addresses are reg_sp + ix without 16-bit truncation.
			for (int ix = int(n) - 1; ix >= 0; --ix) {
				e.AddImm(A::w8, s0, uint32_t(ix));
				e.LoadR8(A::w9, index + ix);
				e.Write8(A::w8, A::w9, insn);
			}
		}

		void EmitPop(Emitter& e, const Insn& insn) {
			const unsigned n = insn.RegisterSize(0);
			const unsigned index = insn.Operand(0);
			const unsigned pop_size = n == 1 ? 2 : n;
			e.Load(s0, e.cpu.reg_sp.raw);
			for (int ix = 0; ix < int(n); ++ix) {
				e.AddImm(A::w8, s0, uint32_t(ix));
				e.Read8(A::w9, A::w8, insn);
				e.StoreR8(index + ix, A::w9);
			}
			e.AddImm(s0, s0, pop_size);
			e.Store(e.cpu.reg_sp.raw, s0);
		}

		// Pushes the 16-bit value in s3 (Push16 of the interpreter).
		void PushS3(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			e.Load(s0, e.cpu.reg_sp.raw);
			e.SubImm(s0, s0, 2);
			e.AndImm(s0, s0, 0xFFFF);
			e.Store(e.cpu.reg_sp.raw, s0);
			e.AddImm(A::w8, s0, 1);
			a.lsr(A::w9, s3, 8);
			e.Write8(A::w8, A::w9, insn);
			a.mov(A::w8, s0);
			e.AndImm(A::w9, s3, 0xFF);
			e.Write8(A::w8, A::w9, insn);
		}

		void EmitPushl(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned mask = insn.Operand(1);
			const bool large = e.cpu.memory_model == CPU::MM_LARGE;
			if (mask & 2) {
				if (large) {
					LevelAddr(e, e.cpu.reg_ecsr);
					a.ldrh(s3, A::ptr(A::x10));
					PushS3(e, insn);
				}
				LevelAddr(e, e.cpu.reg_elr);
				a.ldrh(s3, A::ptr(A::x10));
				PushS3(e, insn);
			}
			if (mask & 4) {
				LevelAddr(e, e.cpu.reg_epsw);
				a.ldrb(s3, A::ptr(A::x10));
				PushS3(e, insn);
			}
			if (mask & 8) {
				if (large) {
					e.Load(s3, e.cpu.reg_lcsr.raw);
					PushS3(e, insn);
				}
				e.Load(s3, e.cpu.reg_lr.raw);
				PushS3(e, insn);
			}
			if (mask & 1) {
				e.Load(s3, e.cpu.reg_ea.raw);
				PushS3(e, insn);
			}
		}

		void EmitAddsp(Emitter& e, const Insn& insn) {
			uint32_t delta = insn.Operand(0);
			if (delta & 0x80) delta |= 0xFF00;
			e.Load(A::w0, e.cpu.reg_sp.raw);
			e.AddImm(A::w0, A::w0, delta);
			if (e.cpu.cpu_model == CPU::CM_NX_U16) e.AndImm(A::w0, A::w0, 0xFFFE);
			e.Store(e.cpu.reg_sp.raw, A::w0);
		}

		// ---- Control registers (CTRL) ----------------------------------------
		bool EmitCtrl(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned kind = insn.Hint() >> 8;
			switch (kind) {
			case 1: // ECSR[level] = Rn
				e.LoadR8(A::w0, insn.Operand(1));
				LevelAddr(e, e.cpu.reg_ecsr);
				a.strh(A::w0, A::ptr(A::x10));
				return true;
			case 2: // ELR[level] = Rn+1:Rn
				e.LoadR16(A::w0, insn.Operand(1));
				LevelAddr(e, e.cpu.reg_elr);
				a.strh(A::w0, A::ptr(A::x10));
				return true;
			case 3: { // if level: EPSW[level] = Rn
				auto skip = a.new_label();
				e.LoadPSW(A::w0);
				e.AndImm(A::w0, A::w0, uint32_t(CPU::PSW_ELEVEL));
				a.cbz(A::w0, skip);
				LevelAddr(e, e.cpu.reg_epsw);
				e.LoadR8(A::w0, insn.Operand(1));
				a.strh(A::w0, A::ptr(A::x10));
				a.bind(skip);
				return true;
			}
			case 4: // Rn+1:Rn = ELR[level]
				LevelAddr(e, e.cpu.reg_elr);
				a.ldrh(A::w0, A::ptr(A::x10));
				e.StoreR16(insn.Operand(0), A::w0);
				return true;
			case 5: // Rn+1:Rn = SP
				e.Load(A::w0, e.cpu.reg_sp.raw);
				e.StoreR16(insn.Operand(0), A::w0);
				return true;
			case 8: // Rn = low byte of ECSR[level]
				LevelAddr(e, e.cpu.reg_ecsr);
				a.ldrh(A::w0, A::ptr(A::x10));
				e.StoreR8(insn.Operand(0), A::w0);
				return true;
			case 9: { // Rn = EPSW[level], else 0xFF (U16) or Rn unchanged
				auto zero = a.new_label(), done = a.new_label();
				e.LoadPSW(A::w0);
				e.AndImm(A::w0, A::w0, uint32_t(CPU::PSW_ELEVEL));
				a.cbz(A::w0, zero);
				LevelAddr(e, e.cpu.reg_epsw);
				a.ldrh(A::w0, A::ptr(A::x10));
				a.b(done);
				a.bind(zero);
				if (e.cpu.cpu_model == CPU::CM_NX_U16) e.Mov(A::w0, 0xFF);
				else e.LoadR8(A::w0, insn.Operand(0));
				a.bind(done);
				e.StoreR8(insn.Operand(0), A::w0);
				return true;
			}
			case 10: // Rn = PSW
				e.LoadPSW(A::w0);
				e.StoreR8(insn.Operand(0), A::w0);
				return true;
			case 11: // SP = Rn+1:Rn (U16: bit 0 cleared)
				e.LoadR16(A::w0, insn.Operand(1));
				if (e.cpu.cpu_model == CPU::CM_NX_U16) e.AndImm(A::w0, A::w0, 0xFFFE);
				e.Store(e.cpu.reg_sp.raw, A::w0);
				return true;
			case 6: // PSW = Rn (8-bit write, zero-extended into the raw value)
				e.LoadR8(A::w0, insn.Operand(1));
				e.Store(e.cpu.reg_psw.raw, A::w0);
				e.Mov(A::w1, uint32_t(insn.next_pc));
				e.Store(e.cpu.reg_pc.raw, A::w1);
				e.EndBlock(insn);
				return true;
			case 7: // PSW = imm8
				e.Mov(A::w0, uint32_t(insn.Operand(1)));
				e.Store(e.cpu.reg_psw.raw, A::w0);
				e.Mov(A::w1, uint32_t(insn.next_pc));
				e.Store(e.cpu.reg_pc.raw, A::w1);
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
			e.Load(A::w8, e.cpu.reg_ea.raw);
			e.Read8(s0, A::w8, insn); // s0 = v
			// The 8-bit OV/Z/S of v +/- 1 and HC, computed explicitly (as the
			// x86 code derives them from host flags). C is not changed.
			if (dec) e.SubImm(s1, s0, 1);
			else e.AddImm(s1, s0, 1);
			e.AndImm(s1, s1, 0xFF); // s1 = result
			// OV: v == 0x80 for -1, v == 0x7F for +1.
			e.CmpImm(s0, dec ? 0x80u : 0x7Fu);
			a.cset(A::w0, A::CondCode::kEQ);
			ShiftUp(e, A::w0, Log2(CPU::PSW_OV));
			// Z: result == 0.
			e.CmpImm(s1, 0);
			a.cset(A::w1, A::CondCode::kEQ);
			ShiftUp(e, A::w1, Log2(CPU::PSW_Z));
			a.orr(A::w0, A::w0, A::w1);
			// S: bit 7 of the result.
			e.TstImm(s1, 0x80);
			a.cset(A::w1, A::CondCode::kNE);
			ShiftUp(e, A::w1, Log2(CPU::PSW_S));
			a.orr(A::w0, A::w0, A::w1);
			// HC: low nibble of v is 0 (-1) or 0xF (+1).
			e.AndImm(A::w1, s0, 0xF);
			e.CmpImm(A::w1, dec ? 0u : 0xFu);
			a.cset(A::w1, A::CondCode::kEQ);
			ShiftUp(e, A::w1, Log2(CPU::PSW_HC));
			a.orr(A::w0, A::w0, A::w1);
			a.mov(s2, A::w0);
			e.Load(A::w8, e.cpu.reg_ea.raw);
			e.Write8(A::w8, s1, insn);
			e.UpdateFlags(uint8_t(CPU::PSW_Z | CPU::PSW_S | CPU::PSW_OV | CPU::PSW_HC), s2);
		}

		// ---- Bit access (BITMOD) ---------------------------------------------
		void EmitBitmod(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const uint32_t bit = 1u << insn.Operand(1);
			const uint16_t op = insn.opcode & 0x000F;
			const bool memory = insn.Hint() & CPU::H_TI;
			if (memory) {
				e.Mov(A::w8, uint32_t(insn.long_imm));
				e.Read8(s0, A::w8, insn);
			}
			else {
				e.LoadR8(s0, insn.Operand(0));
			}
			// Z = bit clear (set by the handler; S, C, OV, HC unchanged).
			e.TstImm(s0, bit);
			a.cset(s1, A::CondCode::kEQ);
			ShiftUp(e, s1, Log2(CPU::PSW_Z));
			if (op == 0) e.OrrImm(s0, s0, bit);
			else if (op == 2) e.AndImm(s0, s0, 0xFF & ~bit);
			if (op != 1) {
				if (memory) {
					e.Mov(A::w8, uint32_t(insn.long_imm));
					e.Write8(A::w8, s0, insn);
				}
				else {
					e.StoreR8(insn.Operand(0), s0);
				}
			}
			e.UpdateFlags(uint8_t(CPU::PSW_Z), s1);
		}

		// ---- Coprocessor (CR_R, CR_EA) ---------------------------------------
		void EmitCrR(Emitter& e, const Insn& insn) {
			const unsigned op0 = (insn.opcode >> 8) & 0xF;
			const unsigned op1 = (insn.opcode >> 4) & 0xF;
			// Whole 16-bit raw values are copied (implicit Register copy).
			if (insn.Hint() & CPU::H_ST) {
				e.Load(A::w0, e.cpu.reg_cr[op1].raw);
				e.Store(e.cpu.reg_r[op0].raw, A::w0);
			}
			else {
				e.Load(A::w0, e.cpu.reg_r[op1].raw);
				e.Store(e.cpu.reg_cr[op0].raw, A::w0);
			}
		}

		void EmitCrEa(Emitter& e, const Insn& insn) {
			auto& a = e.a;
			const unsigned size = insn.Hint() >> 8;
			const unsigned op0 = (insn.opcode >> 8) & 0xF;
			const bool store = insn.Hint() & CPU::H_ST;
			const bool bump = insn.Hint() & CPU::H_IA;
			e.Load(s0, e.cpu.reg_ea.raw);
			if (store) {
				for (int ix = int(size) - 1; ix >= 0; --ix) {
					Address16(e, ix);
					// Low byte of CR(op0 + ix), zero-extended.
					e.LoadAt(A::w9, e.Offset(e.cpu.reg_cr[op0 + ix].raw), 1);
					e.Write8(A::w8, A::w9, insn);
				}
			}
			else {
				for (int ix = 0; ix < int(size); ++ix) {
					Address16(e, ix);
					e.Read8(A::w9, A::w8, insn);
					// CR(op0 + ix) = byte, zero-extended into the 16-bit raw value.
					a.uxtb(A::w10, A::w9);
					e.Store(e.cpu.reg_cr[op0 + ix].raw, A::w10);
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
} // namespace casioemu::jit::a64
#endif
