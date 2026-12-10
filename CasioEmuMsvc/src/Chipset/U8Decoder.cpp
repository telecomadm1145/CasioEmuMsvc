#include "U8Decoder.hpp"

#include <stdexcept>

namespace casioemu {

	U8Operation U8Decoder::OperationForHandler(void (CPU::*handler)()) noexcept {
		struct HandlerOperation {
			void (CPU::*handler)();
			U8Operation operation;
		};
		static const HandlerOperation operations[] = {
			{&CPU::OP_ADD, U8Operation::ADD},
			{&CPU::OP_ADD16, U8Operation::ADD16},
			{&CPU::OP_ADDC, U8Operation::ADDC},
			{&CPU::OP_AND, U8Operation::AND},
			{&CPU::OP_MOV16, U8Operation::MOV16},
			{&CPU::OP_MOV, U8Operation::MOV},
			{&CPU::OP_OR, U8Operation::OR},
			{&CPU::OP_XOR, U8Operation::XOR},
			{&CPU::OP_CMP16, U8Operation::CMP16},
			{&CPU::OP_SUB, U8Operation::SUB},
			{&CPU::OP_SUBC, U8Operation::SUBC},
			{&CPU::OP_SLL, U8Operation::SLL},
			{&CPU::OP_SLLC, U8Operation::SLLC},
			{&CPU::OP_SRA, U8Operation::SRA},
			{&CPU::OP_SRL, U8Operation::SRL},
			{&CPU::OP_SRLC, U8Operation::SRLC},
			{&CPU::OP_LS_EA, U8Operation::LS_EA},
			{&CPU::OP_LS_R, U8Operation::LS_R},
			{&CPU::OP_LS_I_R, U8Operation::LS_I_R},
			{&CPU::OP_LS_BP, U8Operation::LS_BP},
			{&CPU::OP_LS_FP, U8Operation::LS_FP},
			{&CPU::OP_LS_I, U8Operation::LS_I},
			{&CPU::OP_ADDSP, U8Operation::ADDSP},
			{&CPU::OP_CTRL, U8Operation::CTRL},
			{&CPU::OP_PUSH, U8Operation::PUSH},
			{&CPU::OP_PUSHL, U8Operation::PUSHL},
			{&CPU::OP_POP, U8Operation::POP},
			{&CPU::OP_POPL, U8Operation::POPL},
			{&CPU::OP_CR_R, U8Operation::CR_R},
			{&CPU::OP_CR_EA, U8Operation::CR_EA},
			{&CPU::OP_LEA, U8Operation::LEA},
			{&CPU::OP_DAA, U8Operation::DAA},
			{&CPU::OP_DAS, U8Operation::DAS},
			{&CPU::OP_NEG, U8Operation::NEG},
			{&CPU::OP_BITMOD, U8Operation::BITMOD},
			{&CPU::OP_PSW_OR, U8Operation::PSW_OR},
			{&CPU::OP_PSW_AND, U8Operation::PSW_AND},
			{&CPU::OP_CPLC, U8Operation::CPLC},
			{&CPU::OP_BC, U8Operation::BC},
			{&CPU::OP_EXTBW, U8Operation::EXTBW},
			{&CPU::OP_SWI, U8Operation::SWI},
			{&CPU::OP_BRK, U8Operation::BRK},
			{&CPU::OP_B, U8Operation::B},
			{&CPU::OP_BL, U8Operation::BL},
			{&CPU::OP_MUL, U8Operation::MUL},
			{&CPU::OP_DIV, U8Operation::DIV},
			{&CPU::OP_INC_EA, U8Operation::INC_EA},
			{&CPU::OP_DEC_EA, U8Operation::DEC_EA},
			{&CPU::OP_RT, U8Operation::RT},
			{&CPU::OP_RTI, U8Operation::RTI},
			{&CPU::OP_NOP, U8Operation::NOP},
			{&CPU::OP_DSR, U8Operation::DSR},
			{&CPU::OP_ICESWI, U8Operation::ICESWI},
			{&CPU::OP_RTICE, U8Operation::RTICE}
		};
		for (const auto& entry : operations)
			if (handler == entry.handler)
				return entry.operation;
		return U8Operation::Invalid;
	}

	U8Decoder::U8Decoder(const CPU::OpcodeSource* sources, size_t count) {
		for (size_t index = 0; index < count; ++index) {
			const auto& source = sources[index];
			const auto operation = OperationForHandler(source.handler_function);
			if (operation == U8Operation::Invalid)
				throw std::logic_error("U8 opcode source has no operation mapping");
			if (source.hint > 0xFFFF)
				throw std::logic_error("U8 opcode hint exceeds decoded representation");

			uint16_t varying_bits = 0;
			for (const auto& operand : source.operands) {
				if (operand.mask > 0xFF || operand.register_size > 8 || operand.shift > 15)
					throw std::logic_error("U8 operand exceeds decoded representation");
				varying_bits |= static_cast<uint16_t>(operand.mask << operand.shift);
			}
			const uint16_t allowed_bits = source.opcode | varying_bits;

			// The old table enumerates base | subset(varying_bits). Checking the
			// set directly is independent of that permutation algorithm, including
			// the case where a base bit is also marked as varying. Earlier sources
			// retain ownership of every overlap.
			for (size_t word = 0; word < instructions_.size(); ++word) {
				auto& decoded = instructions_[word];
				if (decoded.operation != U8Operation::Invalid ||
					(word & source.opcode) != source.opcode || (word & ~allowed_bits) != 0)
					continue;
				decoded.operation = operation;
				decoded.hint = static_cast<uint16_t>(source.hint);
				for (size_t operand_index = 0; operand_index < 2; ++operand_index) {
					const auto& operand = source.operands[operand_index];
					decoded.operands[operand_index].value =
						static_cast<uint8_t>((word >> operand.shift) & operand.mask);
					decoded.operands[operand_index].register_size =
						static_cast<uint8_t>(operand.register_size);
				}
			}
		}
	}

} // namespace casioemu
