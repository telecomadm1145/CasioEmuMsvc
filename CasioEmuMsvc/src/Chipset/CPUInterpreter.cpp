#include "CPU.hpp"
#include "U8Decoder.hpp"
#include "Chipset.hpp"
#include "Emulator.hpp"
#include "Gui/Hooks.h"

namespace casioemu {
const U8Decoder& U8Decoder::Shared() {
    // The key is the fetched word, not its address. ROM/flash replacement,
    // remapping and unusual fetch strides always go through CPU::Fetch().
    static const U8Decoder decoder(CPU::opcode_sources, CPU::OpcodeSourceCount());
    return decoder;
}

// Prefixes execute in this loop with the final instruction, preserving one
// instruction event and one chipset tick for the whole DSR-prefixed sequence.
// Operand values remain dynamic: earlier prefixes and memory hooks can change
// registers, and a long immediate must be fetched through the live bus.
	void CPU::NextPredecoded() {
		if (!cpu_run_stat)
			return;
		const auto& decoder = U8Decoder::Shared();

		/**
		 * `reg_dsr` only affects the current instruction. The old DSR is stored in
		 * `impl_last_dsr` and is recalled every time a DSR instruction is encountered
		 * that activates DSR addressing without actually changing DSR.
		 */
		reg_dsr = 0;

		emulator.chipset.isMIBlocked = false;

		auto pc_before = reg_csr << 16 | reg_pc;

		while (1) {

			impl_opcode = Fetch();
			
			const DecodedInsn& decoded = decoder.Decode(impl_opcode);

			if (decoded.operation == U8Operation::Invalid) {
				printf("[CPU][Warn] Unknown Inst at 0x%x: %x\n", (uint32_t)pc_before, (uint32_t)impl_opcode);
				continue;
			}

			impl_long_imm = 0;
			if (decoded.hint & H_TI)
				impl_long_imm = Fetch();

			for (size_t ix = 0; ix != sizeof(impl_operands) / sizeof(impl_operands[0]); ++ix) {
				impl_operands[ix].value = decoded.operands[ix].value;
				impl_operands[ix].register_index = impl_operands[ix].value;
				impl_operands[ix].register_size = decoded.operands[ix].register_size;

				if (impl_operands[ix].register_size == 1) {
					impl_operands[ix].value = reg_r[impl_operands[ix].register_index];
				}
				else if (impl_operands[ix].register_size) {
					impl_operands[ix].value = 0;
					for (size_t bx = 0; bx != impl_operands[ix].register_size; ++bx)
						impl_operands[ix].value |= (uint64_t)(reg_r[impl_operands[ix].register_index + bx]) << (bx * 8);
				}
			}
			impl_hint = decoded.hint;

			impl_flags_changed = 0;
			impl_flags_in = reg_psw;
			/**
			 * Yes, Z is always set to 1. While `impl_flags_changed` may not have
			 * PSW_Z set, `impl_flags_out` does as most of the time Z is calculated
			 * by one or more calls to `ZSCheck`. `ZSCheck` only changes Z if the
			 * value it checks is non-zero, otherwise it leaves it alone.
			 */
			impl_flags_out = PSW_Z;
			switch (decoded.operation) {
			case U8Operation::ADD: OP_ADD(); break;
			case U8Operation::ADD16: OP_ADD16(); break;
			case U8Operation::ADDC: OP_ADDC(); break;
			case U8Operation::AND: OP_AND(); break;
			case U8Operation::SUB: OP_SUB(); break;
			case U8Operation::SUBC: OP_SUBC(); break;
			case U8Operation::MOV16: OP_MOV16(); break;
			case U8Operation::MOV: OP_MOV(); break;
			case U8Operation::OR: OP_OR(); break;
			case U8Operation::XOR: OP_XOR(); break;
			case U8Operation::CMP16: OP_CMP16(); break;
			case U8Operation::SLL: OP_SLL(); break;
			case U8Operation::SLLC: OP_SLLC(); break;
			case U8Operation::SRA: OP_SRA(); break;
			case U8Operation::SRL: OP_SRL(); break;
			case U8Operation::SRLC: OP_SRLC(); break;
			case U8Operation::LS_EA: OP_LS_EA(); break;
			case U8Operation::LS_R: OP_LS_R(); break;
			case U8Operation::LS_I_R: OP_LS_I_R(); break;
			case U8Operation::LS_BP: OP_LS_BP(); break;
			case U8Operation::LS_FP: OP_LS_FP(); break;
			case U8Operation::LS_I: OP_LS_I(); break;
			case U8Operation::ADDSP: OP_ADDSP(); break;
			case U8Operation::CTRL: OP_CTRL(); break;
			case U8Operation::PUSH: OP_PUSH(); break;
			case U8Operation::PUSHL: OP_PUSHL(); break;
			case U8Operation::POP: OP_POP(); break;
			case U8Operation::POPL: OP_POPL(); break;
			case U8Operation::CR_R: OP_CR_R(); break;
			case U8Operation::CR_EA: OP_CR_EA(); break;
			case U8Operation::LEA: OP_LEA(); break;
			case U8Operation::DAA: OP_DAA(); break;
			case U8Operation::DAS: OP_DAS(); break;
			case U8Operation::NEG: OP_NEG(); break;
			case U8Operation::BITMOD: OP_BITMOD(); break;
			case U8Operation::PSW_OR: OP_PSW_OR(); break;
			case U8Operation::PSW_AND: OP_PSW_AND(); break;
			case U8Operation::CPLC: OP_CPLC(); break;
			case U8Operation::BC: OP_BC(); break;
			case U8Operation::EXTBW: OP_EXTBW(); break;
			case U8Operation::SWI: OP_SWI(); break;
			case U8Operation::BRK: OP_BRK(); break;
			case U8Operation::B: OP_B(); break;
			case U8Operation::BL: OP_BL(); break;
			case U8Operation::MUL: OP_MUL(); break;
			case U8Operation::DIV: OP_DIV(); break;
			case U8Operation::INC_EA: OP_INC_EA(); break;
			case U8Operation::DEC_EA: OP_DEC_EA(); break;
			case U8Operation::RT: OP_RT(); break;
			case U8Operation::RTI: OP_RTI(); break;
			case U8Operation::NOP: OP_NOP(); break;
			case U8Operation::DSR: OP_DSR(); break;
			case U8Operation::RTICE: OP_RTICE(); break;
			case U8Operation::ICESWI: OP_ICESWI(); break;
			case U8Operation::Invalid: break; // Handled before operand evaluation.
			}

			reg_psw &= ~impl_flags_changed;
			reg_psw |= impl_flags_out & impl_flags_changed;

			if (decoded.hint & H_WB) {
				if (impl_operands[0].register_size == 1)
					reg_r[impl_operands[0].register_index] = (uint8_t)impl_operands[0].value;
				else
					for (size_t bx = 0; bx != impl_operands[0].register_size; ++bx)
						reg_r[impl_operands[0].register_index + bx] = (uint8_t)(impl_operands[0].value >> (bx * 8));
			}

			if (!(decoded.hint & H_DS))
				break;
		}

		CompleteInstruction(pc_before);
	}

} // namespace casioemu
