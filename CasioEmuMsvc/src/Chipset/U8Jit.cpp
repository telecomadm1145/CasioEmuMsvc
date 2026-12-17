#include "U8Jit.hpp"

#include "CPU.hpp"
#include "Chipset.hpp"
#include "Emulator.hpp"
#include "MMU.hpp"
#include "U8Decoder.hpp"
#include "CoreHooks.hpp"

#include "U8JitInsn.hpp" // defines CASIOEMU_U8JIT_X64 / CASIOEMU_U8JIT_A64
#if defined(CASIOEMU_U8JIT_X64)
#include "U8JitEmitter.hpp"
#elif defined(CASIOEMU_U8JIT_A64)
#include "U8JitEmitterA64.hpp"
#endif

#include <cstddef>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace casioemu {
#ifdef CASIOEMU_U8JIT
	namespace {
		using namespace jit;
		using Fn = uint32_t (*)(U8JitContext*);
		constexpr uint32_t kMaxUnits = 32;
		static_assert(std::is_standard_layout_v<U8JitContext>);
		static_assert(sizeof(MMU::Page) == 32, "Read8/Write8 index pages with a shift by 5");

#if defined(CASIOEMU_U8JIT_X64)
#ifdef _WIN32
		const x86::Gp kArg[4] = {x86::rcx, x86::rdx, x86::r8, x86::r9};
		constexpr bool kArgsUseSiDi = false;
#else
		const x86::Gp kArg[4] = {x86::rdi, x86::rsi, x86::rdx, x86::rcx};
		constexpr bool kArgsUseSiDi = true; // s0/s1 are caller-saved argument registers
#endif
		const x86::Gp kSaved[] = {x86::rbx, x86::rbp, x86::rsi, x86::rdi, x86::r12, x86::r13, x86::r14, x86::r15};
		// After 8 pushes rsp is 8 mod 16; 56 restores alignment and leaves the
		// 32-byte shadow area plus three spill slots at rsp+32/40/48.
		constexpr int kFrame = 56;
#elif defined(CASIOEMU_U8JIT_A64)
		namespace A = asmjit::a64;
		using JitEmitter = jit::a64::Emitter;
		// x29/x30 and the callee-saved x19-x28, in pairs.
		constexpr int kFrame = 96;
#endif

		// Batch tick of unit `index` of the running block.
		uint64_t UnitTick(const U8JitContext* ctx, uint32_t index) {
			return ctx->t0 + (uint64_t(ctx->done) + index) * ctx->step;
		}

		bool BoundaryRequired(const U8JitContext& ctx, Chipset& chip) {
			return chip.BatchDirty() || chip.CodeGeneration() != ctx.generation ||
				chip.CodeMappingBits() != ctx.mapping ||
				int(chip.cpu.GetInterpreter()) != ctx.interpreter ||
				chip.cpu.fetch_addition != 2 || !ctx.owner->Eligible() || ctx.emulator->GetPaused();
		}

		// ---- Helpers called from generated code. They never throw: an
		// exception is parked in the context and rethrown by U8Jit::Run.
		// A slow access ends the block if it synchronized the machine or
		// corrupted the fetch stride (unmapped segments on real hardware).
		uint32_t HelperRead8(U8JitContext* ctx, uint32_t address, uint32_t index) {
			if (ctx->error) return 0;
			try {
				auto& chip = ctx->emulator->chipset;
				chip.SetBatchTick(UnitTick(ctx, index));
				++ctx->stats->slow_accesses;
				const uint8_t value = chip.mmu.ReadData(address);
				if (BoundaryRequired(*ctx, chip)) ctx->exit = 1;
				return value;
			}
			catch (...) {
				ctx->error = std::current_exception();
				ctx->exit = 1;
				return 0;
			}
		}

		void HelperWrite8(U8JitContext* ctx, uint32_t address, uint32_t value, uint32_t index) {
			if (ctx->error) return;
			try {
				auto& chip = ctx->emulator->chipset;
				chip.SetBatchTick(UnitTick(ctx, index));
				++ctx->stats->slow_accesses;
				chip.mmu.WriteData(address, uint8_t(value));
				if (BoundaryRequired(*ctx, chip)) ctx->exit = 1;
			}
			catch (...) {
				ctx->error = std::current_exception();
				ctx->exit = 1;
			}
		}

		// Interprets one instruction unit. Returns nonzero if the block must end
		// after it (control left the expected path, or the machine changed).
		uint32_t HelperInterpret(U8JitContext* ctx, uint32_t index, uint32_t expected_pc, uint32_t csr) {
			if (ctx->error) return 1;
			try {
				auto& emulator = *ctx->emulator;
				auto& chip = emulator.chipset;
				auto& cpu = chip.cpu;
				chip.SetBatchTick(UnitTick(ctx, index));
				++ctx->stats->interpreted;
				cpu.Next();
				return BoundaryRequired(*ctx, chip) || cpu.reg_pc.raw != expected_pc || cpu.reg_csr.raw != csr ||
					!cpu.cpu_run_stat || chip.run_mode != Chipset::RM_RUN ||
					uint8_t(chip.InterruptPending()) != ctx->pending || chip.InterruptAcceptable();
			}
			catch (...) {
				ctx->error = std::current_exception();
				ctx->exit = 1;
				return 1;
			}
		}

		bool IsTerminator(const Insn& insn) {
			switch (insn.Operation()) {
			case U8Operation::B: case U8Operation::BL: case U8Operation::BC:
			case U8Operation::RT: case U8Operation::RTI: case U8Operation::RTICE:
			case U8Operation::SWI: case U8Operation::BRK: case U8Operation::ICESWI:
			case U8Operation::POPL: case U8Operation::PSW_OR: case U8Operation::PSW_AND:
				return true;
			case U8Operation::CTRL: {
				const auto kind = insn.Hint() >> 8;
				return kind == 6 || kind == 7; // writes PSW
			}
			default:
				return false;
			}
		}

		// Terminators that rewrite PSW (MIE, ELEVEL) may make a pending
		// interrupt acceptable.
		bool WritesPsw(const Insn& insn) {
			switch (insn.Operation()) {
			case U8Operation::PSW_OR: case U8Operation::PSW_AND:
				return true;
			case U8Operation::CTRL: {
				const auto kind = insn.Hint() >> 8;
				return kind == 6 || kind == 7;
			}
			default:
				return false;
			}
		}

#if defined(CASIOEMU_U8JIT_X64)
		bool EmitNative(Emitter& e, const Insn& insn) {
			switch (insn.Operation()) {
			case U8Operation::ADD: case U8Operation::ADD16: case U8Operation::ADDC: case U8Operation::AND:
			case U8Operation::MOV16: case U8Operation::MOV: case U8Operation::OR: case U8Operation::XOR:
			case U8Operation::CMP16: case U8Operation::SUB: case U8Operation::SUBC: case U8Operation::NEG:
			case U8Operation::DAA: case U8Operation::DAS: case U8Operation::EXTBW:
				return EmitAlu(e, insn);
			case U8Operation::SLL: case U8Operation::SLLC: case U8Operation::SRA: case U8Operation::SRL:
			case U8Operation::SRLC:
				return EmitShift(e, insn);
			case U8Operation::LS_EA: case U8Operation::LS_R: case U8Operation::LS_I_R: case U8Operation::LS_BP:
			case U8Operation::LS_FP: case U8Operation::LS_I: case U8Operation::LEA: case U8Operation::PUSH:
			case U8Operation::PUSHL: case U8Operation::POP: case U8Operation::ADDSP: case U8Operation::CTRL:
			case U8Operation::INC_EA: case U8Operation::DEC_EA: case U8Operation::BITMOD: case U8Operation::CR_R:
			case U8Operation::CR_EA:
				return EmitMemory(e, insn);
			case U8Operation::B: case U8Operation::BL: case U8Operation::BC: case U8Operation::RT:
			case U8Operation::PSW_OR: case U8Operation::PSW_AND: case U8Operation::CPLC: case U8Operation::MUL:
			case U8Operation::DIV: case U8Operation::NOP:
				return EmitBranch(e, insn);
			default:
				return false; // POPL, RTI, SWI, BRK, DSR, ICE instructions: interpreter only
			}
		}

		// Calls fn(ctx, a1, a2, a3) with arguments taken from arbitrary
		// registers or immediates. Sources are copied to r10/r11/rax first, so
		// argument registers may also be sources.
		struct Arg {
			bool is_reg = false;
			x86::Gp reg;
			uint32_t imm = 0;
			Arg(const x86::Gp& r) : is_reg(true), reg(r.r32()) {}
			Arg(uint32_t v) : imm(v) {}
		};
		void CallHelper(x86::Assembler& a, const void* fn, std::initializer_list<Arg> args, const x86::Gp* result) {
			const x86::Gp stage[3] = {x86::r10d, x86::r11d, x86::eax};
			size_t i = 0;
			for (const auto& arg : args) {
				if (arg.is_reg) a.mov(stage[i], arg.reg);
				else a.mov(stage[i], arg.imm);
				++i;
			}
			if (kArgsUseSiDi) {
				a.mov(x86::qword_ptr(x86::rsp, 32), x86::rsi);
				a.mov(x86::qword_ptr(x86::rsp, 40), x86::rdi);
			}
			for (size_t k = 0; k < i; ++k) a.mov(kArg[k + 1].r32(), stage[k]);
			a.mov(kArg[0], Emitter::kCtx);
			a.mov(x86::rax, uint64_t(reinterpret_cast<uintptr_t>(fn)));
			a.call(x86::rax);
			if (kArgsUseSiDi) {
				a.mov(x86::r10d, x86::eax);
				a.mov(x86::rsi, x86::qword_ptr(x86::rsp, 32));
				a.mov(x86::rdi, x86::qword_ptr(x86::rsp, 40));
				if (result) a.mov(*result, x86::r10d);
			}
			else if (result) {
				a.mov(*result, x86::eax);
			}
		}
#elif defined(CASIOEMU_U8JIT_A64)
		bool EmitNative(JitEmitter& e, const Insn& insn) {
			switch (insn.Operation()) {
			case U8Operation::ADD: case U8Operation::ADD16: case U8Operation::ADDC: case U8Operation::AND:
			case U8Operation::MOV16: case U8Operation::MOV: case U8Operation::OR: case U8Operation::XOR:
			case U8Operation::CMP16: case U8Operation::SUB: case U8Operation::SUBC: case U8Operation::NEG:
			case U8Operation::DAA: case U8Operation::DAS: case U8Operation::EXTBW:
				return jit::a64::EmitAlu(e, insn);
			case U8Operation::SLL: case U8Operation::SLLC: case U8Operation::SRA: case U8Operation::SRL:
			case U8Operation::SRLC:
				return jit::a64::EmitShift(e, insn);
			case U8Operation::LS_EA: case U8Operation::LS_R: case U8Operation::LS_I_R: case U8Operation::LS_BP:
			case U8Operation::LS_FP: case U8Operation::LS_I: case U8Operation::LEA: case U8Operation::PUSH:
			case U8Operation::PUSHL: case U8Operation::POP: case U8Operation::ADDSP: case U8Operation::CTRL:
			case U8Operation::INC_EA: case U8Operation::DEC_EA: case U8Operation::BITMOD: case U8Operation::CR_R:
			case U8Operation::CR_EA:
				return jit::a64::EmitMemory(e, insn);
			case U8Operation::B: case U8Operation::BL: case U8Operation::BC: case U8Operation::RT:
			case U8Operation::PSW_OR: case U8Operation::PSW_AND: case U8Operation::CPLC: case U8Operation::MUL:
			case U8Operation::DIV: case U8Operation::NOP:
				return jit::a64::EmitBranch(e, insn);
			default:
				return false; // POPL, RTI, SWI, BRK, DSR, ICE instructions: interpreter only
			}
		}

		// Calls fn(ctx, a1, a2, a3) with arguments taken from registers or
		// immediates. Sources are copied to w12-w14 first, so argument
		// registers may also be sources; sources must not be w12-w14. Every
		// caller-saved register (x0-x17) is clobbered.
		struct Arg {
			bool is_reg = false;
			A::Gp reg;
			uint32_t imm = 0;
			Arg(const A::Gp& r) : is_reg(true), reg(r.w()) {}
			Arg(uint32_t v) : imm(v) {}
		};
		void CallHelper(JitEmitter& e, const void* fn, std::initializer_list<Arg> args, const A::Gp* result) {
			auto& a = e.a;
			const A::Gp stage[3] = {A::w12, A::w13, A::w14};
			size_t i = 0;
			for (const auto& arg : args) {
				if (arg.is_reg) a.mov(stage[i], arg.reg);
				else e.Mov(stage[i], arg.imm);
				++i;
			}
			for (size_t k = 0; k < i; ++k) a.mov(A::w(uint32_t(k + 1)), stage[k]);
			a.mov(A::x0, JitEmitter::kCtx);
			e.MovPtr(A::x16, fn);
			a.blr(A::x16);
			if (result) a.mov(result->w(), A::w0);
		}

		// Turns asmjit errors (unencodable operands, out-of-range offsets)
		// into an exception: U8Jit::Run reports it like any other failure.
		class ThrowOnError : public asmjit::ErrorHandler {
		public:
			void handle_error(asmjit::Error, const char* message, asmjit::BaseEmitter*) override {
				throw std::logic_error(std::string("U8 JIT (AArch64): ") + message);
			}
		};
#endif
	} // namespace

#if defined(CASIOEMU_U8JIT_X64)
	namespace jit {
		void Emitter::LookupPage(const x86::Gp& addr, const Insn& insn, bool write, const asmjit::Label& slow) {
			const int32_t field = write ? 8 : 0; // Page::write : Page::read
			// Segment 0: the address as given; above 0xFFFF it is another
			// segment (SP + n), left to the MMU.
			const auto segment0 = [&](const asmjit::Label& to_slow) {
				a.cmp(addr.r32(), 0xFFFF);
				a.ja(to_slow);
				a.mov(x86::eax, addr.r32());
				a.shr(x86::eax, 8);
				a.shl(x86::eax, 5);
				a.mov(x86::rax, x86::qword_ptr(kPages, x86::rax, 0, field));
			};
			// Segment pages in r10: DSR segment, low 16 bits of the address.
			const auto in_segment = [&] {
				a.movzx(x86::eax, addr.r16());
				a.shr(x86::eax, 8);
				a.shl(x86::eax, 5);
				a.mov(x86::rax, x86::qword_ptr(x86::r10, x86::rax, 0, field));
			};
			if (insn.dsr_segment == 0) {
				segment0(slow);
			}
			else if (insn.dsr_segment > 0) {
				const void* pages = seg_pages[insn.dsr_segment];
				if (!pages) {
					a.jmp(slow);
					return;
				}
				a.mov(x86::r10, uint64_t(reinterpret_cast<uintptr_t>(pages)));
				in_segment();
			}
			else {
				auto zero = a.new_label(), found = a.new_label();
				auto dsr = Field(cpu.reg_dsr.raw);
				dsr.set_size(1); // the MMU uses the 8-bit value
				a.movzx(x86::eax, dsr);
				a.test(x86::eax, x86::eax);
				a.jz(zero);
				a.mov(x86::r10, uint64_t(reinterpret_cast<uintptr_t>(seg_pages)));
				a.mov(x86::r10, x86::qword_ptr(x86::r10, x86::rax, 3));
				a.test(x86::r10, x86::r10);
				a.jz(slow);
				in_segment();
				a.jmp(found);
				a.bind(zero);
				segment0(slow);
				a.bind(found);
			}
			a.test(x86::rax, x86::rax);
			a.jz(slow);
		}

		void Emitter::Read8(const x86::Gp& dst, const x86::Gp& addr, const Insn& insn) {
			unit_used_bus = true;
			auto slow = a.new_label(), done = a.new_label();
			LookupPage(addr, insn, false, slow);
			a.movzx(x86::ecx, addr.r8());
			a.movzx(dst.r32(), x86::byte_ptr(x86::rax, x86::rcx));
			a.bind(done);
			const auto d = dst.r32();
			const auto ad = addr.r32();
			const uint16_t next_pc = insn.next_pc;
			const uint32_t index = insn.index;
			Cold([this, slow, done, d, ad, next_pc, index] {
				a.bind(slow);
				a.mov(PC(), uint32_t(next_pc));
				CallHelper(a, reinterpret_cast<const void*>(&HelperRead8), {Arg(ad), Arg(index)}, &d);
				a.jmp(done);
			});
		}

		void Emitter::Write8(const x86::Gp& addr, const x86::Gp& value, const Insn& insn) {
			unit_used_bus = true;
			auto slow = a.new_label(), done = a.new_label();
			LookupPage(addr, insn, true, slow);
			a.movzx(x86::ecx, addr.r8());
			a.mov(x86::edx, value.r32());
			a.mov(x86::byte_ptr(x86::rax, x86::rcx), x86::dl);
			a.bind(done);
			const auto ad = addr.r32();
			const auto v = value.r32();
			const uint16_t next_pc = insn.next_pc;
			const uint32_t index = insn.index;
			Cold([this, slow, done, ad, v, next_pc, index] {
				a.bind(slow);
				a.mov(PC(), uint32_t(next_pc));
				CallHelper(a, reinterpret_cast<const void*>(&HelperWrite8), {Arg(ad), Arg(v), Arg(index)}, nullptr);
				a.jmp(done);
			});
		}

		void Emitter::EndBlock(const Insn& insn) {
			unit_ended_block = true;
			a.jmp(end_block);
		}
	} // namespace jit

#elif defined(CASIOEMU_U8JIT_A64)
	namespace jit::a64 {
		void Emitter::LookupPage(const Gp& addr, const Insn& insn, bool write, const asmjit::Label& slow) {
			const int32_t field = write ? 8 : 0; // Page::write : Page::read
			const Gp ad = addr.w();
			// Segment 0: the address as given; above 0xFFFF it is another
			// segment (SP + n), left to the MMU.
			const auto segment0 = [&] {
				a.tst(ad, 0xFFFF0000u);
				a.b_ne(slow);
				a.lsr(A::w16, ad, 8);
				a.add(A::x16, kPages, A::x16, A::lsl(5));
				a.ldr(A::x16, A::ptr(A::x16, field));
			};
			// Segment pages in x16: DSR segment, low 16 bits of the address.
			const auto in_segment = [&] {
				a.ubfx(A::w17, ad, 8, 8);
				a.add(A::x16, A::x16, A::x17, A::lsl(5));
				a.ldr(A::x16, A::ptr(A::x16, field));
			};
			if (insn.dsr_segment == 0) {
				segment0();
			}
			else if (insn.dsr_segment > 0) {
				const void* pages = seg_pages[insn.dsr_segment];
				if (!pages) {
					a.b(slow);
					return;
				}
				MovPtr(A::x16, pages);
				in_segment();
			}
			else {
				auto zero = a.new_label(), found = a.new_label();
				LoadAt(A::w17, Offset(cpu.reg_dsr.raw), 1); // the MMU uses the 8-bit value
				a.cbz(A::w17, zero);
				MovPtr(A::x16, seg_pages);
				a.ldr(A::x16, A::ptr(A::x16, A::x17, A::lsl(3)));
				a.cbz(A::x16, slow);
				in_segment();
				a.b(found);
				a.bind(zero);
				segment0();
				a.bind(found);
			}
			a.cbz(A::x16, slow);
		}

		void Emitter::Read8(const Gp& dst, const Gp& addr, const Insn& insn) {
			unit_used_bus = true;
			auto slow = a.new_label(), done = a.new_label();
			LookupPage(addr, insn, false, slow);
			a.and_(A::w17, addr.w(), 0xFF);
			a.ldrb(dst.w(), A::ptr(A::x16, A::x17));
			a.bind(done);
			const Gp d = dst.w(), ad = addr.w();
			const uint16_t next_pc = insn.next_pc;
			const uint32_t index = insn.index;
			Cold([this, slow, done, d, ad, next_pc, index] {
				a.bind(slow);
				Mov(kTemp2.w(), next_pc);
				Store(cpu.reg_pc.raw, kTemp2);
				CallHelper(*this, reinterpret_cast<const void*>(&HelperRead8), {Arg(ad), Arg(index)}, &d);
				a.b(done);
			});
		}

		void Emitter::Write8(const Gp& addr, const Gp& value, const Insn& insn) {
			unit_used_bus = true;
			auto slow = a.new_label(), done = a.new_label();
			LookupPage(addr, insn, true, slow);
			a.and_(A::w17, addr.w(), 0xFF);
			a.strb(value.w(), A::ptr(A::x16, A::x17));
			a.bind(done);
			const Gp ad = addr.w(), v = value.w();
			const uint16_t next_pc = insn.next_pc;
			const uint32_t index = insn.index;
			Cold([this, slow, done, ad, v, next_pc, index] {
				a.bind(slow);
				Mov(kTemp2.w(), next_pc);
				Store(cpu.reg_pc.raw, kTemp2);
				CallHelper(*this, reinterpret_cast<const void*>(&HelperWrite8), {Arg(ad), Arg(v), Arg(index)}, nullptr);
				a.b(done);
			});
		}

		void Emitter::EndBlock(const Insn&) {
			unit_ended_block = true;
			a.b(end_block);
		}
	} // namespace jit::a64

#endif
	struct U8Jit::Impl {
		asmjit::JitRuntime runtime;
		// Generated dispatch code indexes entries by offset: body first.
		struct Entry {
			const void* body = nullptr; // linked blocks jump here
			Fn fn = nullptr;
			bool compiled = false;
		};
		std::unique_ptr<Entry[]> table[16]; // [CSR][PC / 2]
		Entry* segments[16] = {};           // table[csr].get(), read by generated code
		const void* seg_pages[256] = {};     // MMU page table of each data segment, or null

		Entry& Slot(uint16_t csr, uint16_t pc) {
			auto& segment = table[csr & 15];
			if (!segment) {
				segment.reset(new Entry[0x8000]);
				segments[csr & 15] = segment.get();
			}
			return segment[pc >> 1];
		}

		void MapSegments(Emulator& emulator) {
			auto& mmu = emulator.chipset.mmu;
			// ReadData/WriteData remap these on real ClassWiz II hardware, and the
			// fx-5800P answers one address in segment 0x10 itself: MMU only.
			const bool remapped = emulator.hardware_id == HW_CLASSWIZ_II && emulator.ModelDefinition.real_hardware;
			for (size_t s = 0; s < 256; ++s) {
				seg_pages[s] = mmu.PageAt(s << 16);
				if ((remapped && s >= 0x10) || (emulator.hardware_id == HW_FX_5800P && s == 0x10)) seg_pages[s] = nullptr;
			}
		}
	};

	namespace {
		// Collects the units of the block starting at CSR:PC.
		std::vector<Insn> Discover(MMU& mmu, uint16_t csr, uint16_t pc) {
			const auto& decoder = U8Decoder::Shared();
			std::vector<Insn> units;
			uint16_t p = pc;
			const auto read = [&](uint16_t at) { return mmu.ReadCode((size_t(csr) << 16) | at); };
			while (units.size() < kMaxUnits) {
				Insn unit;
				unit.index = uint32_t(units.size());
				unit.pc = p;
				uint16_t at = p;
				uint16_t word = read(at);
				at = uint16_t(at + 2);
				const DecodedInsn* decoded = &decoder.Decode(word);
				bool too_many = false;
				while (decoded->operation != U8Operation::Invalid && (decoded->hint & CPU::H_DS)) {
					if (unit.dsr_count == Insn::kMaxPrefixes) {
						too_many = true;
						break;
					}
					unit.dsr_prefixed = true;
					unit.dsr_decoded[unit.dsr_count++] = decoded;
					word = read(at);
					at = uint16_t(at + 2);
					decoded = &decoder.Decode(word);
				}
				// Invalid words are reported and skipped by the interpreter.
				if (too_many || decoded->operation == U8Operation::Invalid) break;
				if (decoded->hint & CPU::H_TI) {
					unit.long_imm = read(at);
					at = uint16_t(at + 2);
				}
				unit.opcode = word;
				unit.decoded = decoded;
				unit.next_pc = at;
				units.push_back(unit);
				if (IsTerminator(unit) || at < p) break; // branch, or PC wrapped
				p = at;
			}
			return units;
		}

#if defined(CASIOEMU_U8JIT_X64)
		// Emits the DSR prefixes of a unit (OP_DSR for each, then reg_dsr =
		// impl_last_dsr). known_last is impl_last_dsr if known at compile time,
		// else -1. Returns the data segment of the unit (-1: run time).
		int EmitPrefixes(Emitter& e, const Insn& unit, int& known_last) {
			auto& a = e.a;
			auto& cpu = e.cpu;
			const uint8_t mask = cpu.dsr_mask;
			const auto last = e.Field(cpu.impl_last_dsr);
			for (int k = 0; k < unit.dsr_count; ++k) {
				const auto& prefix = *unit.dsr_decoded[k];
				if (prefix.hint & CPU::H_DW) {
					if (prefix.operands[0].register_size) {
						a.movzx(x86::eax, e.R(prefix.operands[0].value));
						a.and_(x86::eax, uint32_t(mask));
						a.mov(last, x86::al);
						known_last = -1;
					}
					else {
						known_last = prefix.operands[0].value & mask;
						a.mov(last, uint32_t(known_last));
					}
				}
				else if (known_last < 0) {
					a.and_(last, uint32_t(mask)); // already masked when known
				}
			}
			if (known_last >= 0) {
				a.mov(e.Field(cpu.reg_dsr.raw), uint32_t(known_last));
			}
			else {
				a.movzx(x86::eax, last);
				a.mov(e.Field(cpu.reg_dsr.raw), x86::ax);
			}
			return known_last;
		}
#elif defined(CASIOEMU_U8JIT_A64)
		// Emits the DSR prefixes of a unit (OP_DSR for each, then reg_dsr =
		// impl_last_dsr). known_last is impl_last_dsr if known at compile time,
		// else -1. Returns the data segment of the unit (-1: run time).
		int EmitPrefixes(JitEmitter& e, const Insn& unit, int& known_last) {
			auto& cpu = e.cpu;
			const uint8_t mask = cpu.dsr_mask;
			for (int k = 0; k < unit.dsr_count; ++k) {
				const auto& prefix = *unit.dsr_decoded[k];
				if (prefix.hint & CPU::H_DW) {
					if (prefix.operands[0].register_size) {
						e.LoadR8(A::w0, prefix.operands[0].value);
						e.AndImm(A::w0, A::w0, mask);
						e.Store(cpu.impl_last_dsr, A::w0);
						known_last = -1;
					}
					else {
						known_last = prefix.operands[0].value & mask;
						e.Mov(A::w0, uint32_t(known_last));
						e.Store(cpu.impl_last_dsr, A::w0);
					}
				}
				else if (known_last < 0) {
					e.Load(A::w0, cpu.impl_last_dsr); // already masked when known
					e.AndImm(A::w0, A::w0, mask);
					e.Store(cpu.impl_last_dsr, A::w0);
				}
			}
			if (known_last >= 0) e.Mov(A::w0, uint32_t(known_last));
			else e.Load(A::w0, cpu.impl_last_dsr);
			e.Store(cpu.reg_dsr.raw, A::w0);
			return known_last;
		}
#endif
	}

	U8Jit::U8Jit(Emulator& emulator) : emulator(emulator), impl(std::make_unique<Impl>()) {
		impl->MapSegments(emulator);
		mapping = emulator.chipset.CodeMappingBits();
		generation = emulator.chipset.CodeGeneration();
	}
	U8Jit::~U8Jit() = default;

	bool U8Jit::Supported() { return true; }

	bool U8Jit::Eligible() const {
		auto& chip = emulator.chipset;
		auto& cpu = chip.cpu;
		return !chip.HasLegacyRomView() && !cpu.Debug().NeedsBoundaryChecks() && !cpu.Debug().StackTracking() && !HasCoreFunctionHooks() &&
			!chip.mmu.HasDebugMemory() && !on_instruction && !on_core_instruction &&
			!on_memory_read && !on_memory_write && !on_core_memory_read && !on_core_memory_write;
	}

	void U8Jit::Flush() {
		for (auto& segment : impl->table) segment.reset();
		for (auto& segment : impl->segments) segment = nullptr;
		impl->runtime.reset();
		impl->MapSegments(emulator);
		mapping = emulator.chipset.CodeMappingBits();
		generation = emulator.chipset.CodeGeneration();
		++stats.flushes;
	}

	uint32_t U8Jit::Run(U8JitContext& ctx, uint32_t max_insns) {
		auto& chip = emulator.chipset;
		auto& cpu = chip.cpu;
		if (!max_insns || !Eligible()) return 0;
		if (generation != chip.CodeGeneration() || mapping != chip.CodeMappingBits()) Flush();
		const uint16_t csr = cpu.reg_csr.raw, pc = cpu.reg_pc.raw;
		// Fetch would normalize these first; leave the rare cases to it.
		if ((csr & ~cpu.impl_csr_mask) || (pc & 1) || csr > 15 || cpu.fetch_addition != 2)
			return 0;
		// Blocks assume DSR 0 between instructions; the interpreter clears it
		// at the start of every instruction as well.
		cpu.reg_dsr.raw = 0;
		auto& slot = impl->Slot(csr, pc);
		if (!slot.compiled) {
			slot.compiled = true;
			const void* body = nullptr;
			slot.fn = Compile(csr, pc, body);
			slot.body = body;
		}
		if (!slot.fn) return 0;
		ctx.emulator = &emulator;
		ctx.stats = &stats;
		ctx.owner = this;
		ctx.generation = generation;
		ctx.mapping = mapping;
		ctx.interpreter = int(cpu.GetInterpreter());
		ctx.max_insns = max_insns;
		ctx.done = 0;
		ctx.exit = 0;
		// Interrupts become pending only through a synchronizing access or an
		// interpreted instruction, both of which end the chain. A pending
		// interrupt that cannot be accepted yet stays so until PSW changes:
		// blocks that rewrite PSW then return to the batch loop.
		ctx.pending = chip.InterruptPending();
		ctx.chain = !chip.InterruptAcceptable();
		const uint32_t executed = slot.fn(&ctx);
		if (ctx.error) {
			auto error = ctx.error;
			ctx.error = nullptr;
			std::rethrow_exception(error);
		}
		++stats.runs;
		stats.executed += executed;
		return executed;
	}

#if defined(CASIOEMU_U8JIT_X64)
	// Generated block layout:
	//   prolog; clear isMIBlocked
	//   body: unit 0 .. unit n-1, each followed by its exit checks
	//   exits: store PC / count native instructions / return done + count
	//   links: count, charge the budget, jump to the block at CSR:PC (dispatch)
	//   cold slow paths
	//   common exit (eax += done) and epilog
	U8Jit::Fn U8Jit::Compile(uint16_t csr, uint16_t pc, const void*& body_address) {
		auto& chip = emulator.chipset;
		auto& cpu = chip.cpu;
		auto units = Discover(chip.mmu, csr, pc);
		if (units.empty()) {
			++stats.uncompilable;
			return nullptr;
		}

		asmjit::CodeHolder code;
		code.init(impl->runtime.environment(), impl->runtime.cpu_features());
		x86::Assembler a(&code);
		Emitter e(a, cpu, csr);
		e.mi_blocked = &chip.isMIBlocked;
		e.seg_pages = impl->seg_pages;
		auto epilog = a.new_label(), common_exit = a.new_label(), body = a.new_label();
		auto dispatch = a.new_label(), stop = a.new_label();
		const auto ctx_field = [](size_t offset, uint32_t size) {
			return x86::Mem(Emitter::kCtx, int32_t(offset), size);
		};
		const auto mi_blocked = uint64_t(reinterpret_cast<uintptr_t>(&chip.isMIBlocked));

		for (const auto& reg : kSaved) a.push(reg);
		a.sub(x86::rsp, kFrame);
		a.mov(Emitter::kCtx, kArg[0]);
		a.mov(Emitter::kCpu, uint64_t(reinterpret_cast<uintptr_t>(&cpu)));
		a.mov(Emitter::kPages, uint64_t(reinterpret_cast<uintptr_t>(chip.mmu.PageAt(0))));
		a.mov(Emitter::kBudget.r32(), ctx_field(offsetof(U8JitContext, max_insns), 4));
		// Each instruction starts by clearing it. Instructions that set it end
		// the block, and a link clears it before entering the next block.
		a.mov(x86::rax, mi_blocked);
		a.mov(x86::byte_ptr(x86::rax), 0);
		// Linked blocks enter here. rbx, r12, r13 hold the same values for
		// every block; r14 is the budget left.
		a.bind(body);

		const size_t n = units.size();
		// exit_store[k]: k instructions ran sequentially; write PC = successor.
		// exit_ret[k]: k instructions ran; PC already written.
		// link[k]: k instructions ran, PC/CSR written; continue at CSR:PC.
		// psw_exit[k]: as link, but returns if an interrupt is pending.
		std::vector<asmjit::Label> exit_store(n + 1), exit_ret(n + 1), link(n + 1), psw_exit(n + 1);
		for (size_t k = 1; k <= n; ++k) {
			exit_store[k] = a.new_label();
			exit_ret[k] = a.new_label();
			link[k] = a.new_label();
		}
		std::vector<uint32_t> native_before(n + 1, 0); // native units among the first k
		uint32_t native = 0;
		// reg_dsr is 0 between instructions (CPU::CompleteInstruction clears
		// it); a prefixed unit sets it for its own accesses and clears it after.
		int known_last = -1;

		for (size_t i = 0; i < n; ++i) {
			auto& unit = units[i];
			native_before[i] = native;
			e.unit_used_bus = false;
			e.unit_ended_block = false;
			const bool terminator = IsTerminator(unit);
			if (WritesPsw(unit)) {
				psw_exit[i + 1] = a.new_label();
				e.end_block = psw_exit[i + 1];
			}
			else {
				e.end_block = link[i + 1];
			}
			unit.dsr_segment = 0;
			if (unit.dsr_count) {
				unit.dsr_segment = int16_t(EmitPrefixes(e, unit, known_last));
				// Terminators never access data; others clear it after the unit.
				if (terminator && unit.dsr_segment) a.mov(e.Field(cpu.reg_dsr.raw), 0);
			}
			const auto mark = code.text_section()->buffer_size();
			bool emitted = EmitNative(e, unit);
			if (!emitted && code.text_section()->buffer_size() != mark)
				throw std::logic_error("U8 JIT emitter emitted code for an unhandled instruction");
			if (emitted) ++native;
			native_before[i + 1] = native;
			if (emitted) {
				if (terminator && !e.unit_ended_block)
					throw std::logic_error("U8 JIT branch emitter did not end the block");
				if (e.unit_ended_block) break;
				if (unit.dsr_segment) a.mov(e.Field(cpu.reg_dsr.raw), 0);
				if (e.unit_used_bus) {
					a.cmp(ctx_field(offsetof(U8JitContext, exit), 1), 0);
					a.jne(exit_store[i + 1]);
				}
			}
			else {
				// The interpreter runs the unit from its first prefix again;
				// prefixes emitted above recompute the same DSR.
				a.mov(e.PC(), uint32_t(unit.pc));
				const x86::Gp result = x86::eax;
				CallHelper(a, reinterpret_cast<const void*>(&HelperInterpret),
					{Arg(uint32_t(i)), Arg(uint32_t(unit.next_pc)), Arg(uint32_t(csr))}, &result);
				if (terminator) {
					a.jmp(exit_ret[i + 1]);
					break;
				}
				a.test(x86::eax, x86::eax);
				a.jnz(exit_ret[i + 1]);
			}
			if (i + 1 < n) {
				a.cmp(Emitter::kBudget.r32(), uint32_t(i + 1));
				a.je(exit_store[i + 1]);
			}
			else {
				// Ran off the unit limit (or the next word does not decode):
				// continue at the successor.
				a.mov(e.PC(), uint32_t(unit.next_pc));
				a.jmp(link[i + 1]);
			}
		}
		// Native instructions count toward the debugger's instruction counter;
		// interpreted ones counted themselves.
		const auto counter = uint64_t(reinterpret_cast<uintptr_t>(&cpu.Debug().InstructionCounter()));
		const auto count_native = [&](uint32_t count) {
			if (!count) return;
			a.mov(x86::rax, counter);
			a.add(x86::qword_ptr(x86::rax), count);
		};
		for (size_t k = 1; k <= n; ++k) {
			a.bind(exit_store[k]);
			a.mov(e.PC(), uint32_t(units[k - 1].next_pc));
			a.bind(exit_ret[k]);
			count_native(native_before[k]);
			a.mov(x86::eax, uint32_t(k));
			a.jmp(common_exit);

			if (psw_exit[k].is_valid()) {
				a.bind(psw_exit[k]);
				a.cmp(ctx_field(offsetof(U8JitContext, pending), 1), 0);
				a.jne(exit_ret[k]);
			}
			a.bind(link[k]);
			count_native(native_before[k]);
			a.add(ctx_field(offsetof(U8JitContext, done), 4), uint32_t(k));
			a.sub(Emitter::kBudget.r32(), uint32_t(k));
			a.jnz(dispatch);
			a.xor_(x86::eax, x86::eax);
			a.jmp(common_exit);
		}

		// Dispatch to the compiled block at CSR:PC, under the same conditions
		// as U8Jit::Run; otherwise return to the batch loop.
		a.bind(dispatch);
		a.cmp(ctx_field(offsetof(U8JitContext, chain), 1), 0);
		a.je(stop);
		a.movzx(x86::ecx, e.CSR());
		a.test(x86::ecx, uint32_t(~cpu.impl_csr_mask & 0xFFFF) | 0xFFF0u);
		a.jnz(stop);
		a.movzx(x86::edx, e.PC());
		a.test(x86::edx, 1);
		a.jnz(stop);
		a.mov(x86::rax, uint64_t(reinterpret_cast<uintptr_t>(impl->segments)));
		a.mov(x86::rax, x86::qword_ptr(x86::rax, x86::rcx, 3));
		a.test(x86::rax, x86::rax);
		a.jz(stop);
		a.shr(x86::edx, 1);
		a.imul(x86::edx, x86::edx, int32_t(sizeof(Impl::Entry)));
		a.mov(x86::rax, x86::qword_ptr(x86::rax, x86::rdx, 0, int32_t(offsetof(Impl::Entry, body))));
		a.test(x86::rax, x86::rax);
		a.jz(stop);
		a.mov(x86::r10, mi_blocked);
		a.mov(x86::byte_ptr(x86::r10), 0);
		a.jmp(x86::rax);
		a.bind(stop);
		a.xor_(x86::eax, x86::eax);
		a.jmp(common_exit);

		for (auto& cold_body : e.cold) cold_body();
		a.bind(common_exit);
		a.add(x86::eax, ctx_field(offsetof(U8JitContext, done), 4));
		a.bind(epilog);
		a.add(x86::rsp, kFrame);
		for (size_t k = std::size(kSaved); k-- > 0;) a.pop(kSaved[k]);
		a.ret();

		Fn fn = nullptr;
		if (impl->runtime.add(&fn, &code) != asmjit::kErrorOk)
			throw std::runtime_error("U8 JIT: cannot add code");
		body_address = reinterpret_cast<const char*>(fn) + code.label_offset_from_base(body);
		++stats.blocks;
		stats.block_insns += n;
		stats.native_insns += native;
		stats.code_bytes += code.code_size();
		return fn;
	}
#elif defined(CASIOEMU_U8JIT_A64)
	// Generated block layout (AArch64), as on x86-64:
	//   prolog; clear isMIBlocked
	//   body: unit 0 .. unit n-1, each followed by its exit checks
	//   exits: store PC / count native instructions / return done + count
	//   links: count, charge the budget, branch to the block at CSR:PC (dispatch)
	//   cold slow paths
	//   common exit (w0 += done) and epilog
	// Every block has the same frame (x29/x30 and x19-x28), so linked blocks
	// branch past the prolog and return through the epilog of any block.
	U8Jit::Fn U8Jit::Compile(uint16_t csr, uint16_t pc, const void*& body_address) {
		auto& chip = emulator.chipset;
		auto& cpu = chip.cpu;
		auto units = Discover(chip.mmu, csr, pc);
		if (units.empty()) {
			++stats.uncompilable;
			return nullptr;
		}

		ThrowOnError on_error; // declared before code: CodeHolder refers to it
		asmjit::CodeHolder code;
		code.init(impl->runtime.environment(), impl->runtime.cpu_features());
		code.set_error_handler(&on_error);
		A::Assembler a(&code);
		JitEmitter e(a, cpu, csr);
		e.mi_blocked = &chip.isMIBlocked;
		e.seg_pages = impl->seg_pages;
		auto epilog = a.new_label(), common_exit = a.new_label(), body = a.new_label();
		auto dispatch = a.new_label(), stop = a.new_label();
		const auto ctx_field = [](size_t offset) { return A::ptr(JitEmitter::kCtx, int32_t(offset)); };
		const A::Gp budget = JitEmitter::kBudget;

		a.stp(A::x29, A::x30, A::ptr_pre(A::sp, -kFrame));
		a.mov(A::x29, A::sp);
		a.stp(A::x19, A::x20, A::ptr(A::sp, 16));
		a.stp(A::x21, A::x22, A::ptr(A::sp, 32));
		a.stp(A::x23, A::x24, A::ptr(A::sp, 48));
		a.stp(A::x25, A::x26, A::ptr(A::sp, 64));
		a.stp(A::x27, A::x28, A::ptr(A::sp, 80));
		a.mov(JitEmitter::kCtx, A::x0);
		e.MovPtr(JitEmitter::kCpu, &cpu);
		e.MovPtr(JitEmitter::kPages, chip.mmu.PageAt(0));
		a.ldr(budget, ctx_field(offsetof(U8JitContext, max_insns)));
		// Each instruction starts by clearing it. Instructions that set it end
		// the block, and a link clears it before entering the next block.
		e.MovPtr(A::x16, &chip.isMIBlocked);
		a.strb(A::wzr, A::ptr(A::x16));
		// Linked blocks enter here. x19-x21 hold the same values for every
		// block; w22 is the budget left.
		a.bind(body);

		const size_t n = units.size();
		// exit_store[k]: k instructions ran sequentially; write PC = successor.
		// exit_ret[k]: k instructions ran; PC already written.
		// link[k]: k instructions ran, PC/CSR written; continue at CSR:PC.
		// psw_exit[k]: as link, but returns if an interrupt is pending.
		std::vector<asmjit::Label> exit_store(n + 1), exit_ret(n + 1), link(n + 1), psw_exit(n + 1);
		for (size_t k = 1; k <= n; ++k) {
			exit_store[k] = a.new_label();
			exit_ret[k] = a.new_label();
			link[k] = a.new_label();
		}
		std::vector<uint32_t> native_before(n + 1, 0); // native units among the first k
		uint32_t native = 0;
		// reg_dsr is 0 between instructions (CPU::CompleteInstruction clears
		// it); a prefixed unit sets it for its own accesses and clears it after.
		int known_last = -1;
		const auto store_pc = [&](uint16_t value) {
			e.Mov(A::w16, value);
			e.Store(cpu.reg_pc.raw, A::w16);
		};

		for (size_t i = 0; i < n; ++i) {
			auto& unit = units[i];
			native_before[i] = native;
			e.unit_used_bus = false;
			e.unit_ended_block = false;
			const bool terminator = IsTerminator(unit);
			if (WritesPsw(unit)) {
				psw_exit[i + 1] = a.new_label();
				e.end_block = psw_exit[i + 1];
			}
			else {
				e.end_block = link[i + 1];
			}
			unit.dsr_segment = 0;
			if (unit.dsr_count) {
				unit.dsr_segment = int16_t(EmitPrefixes(e, unit, known_last));
				// Terminators never access data; others clear it after the unit.
				if (terminator && unit.dsr_segment) e.Store(cpu.reg_dsr.raw, A::wzr);
			}
			const auto mark = code.text_section()->buffer_size();
			const auto cold_mark = e.cold.size();
			bool emitted = EmitNative(e, unit);
			if (!emitted && (code.text_section()->buffer_size() != mark || e.cold.size() != cold_mark))
				throw std::logic_error("U8 JIT emitter emitted code for an unhandled instruction");
			if (emitted) ++native;
			native_before[i + 1] = native;
			if (emitted) {
				if (terminator && !e.unit_ended_block)
					throw std::logic_error("U8 JIT branch emitter did not end the block");
				if (e.unit_ended_block) break;
				if (unit.dsr_segment) e.Store(cpu.reg_dsr.raw, A::wzr);
				if (e.unit_used_bus) {
					a.ldrb(A::w0, ctx_field(offsetof(U8JitContext, exit)));
					a.cbnz(A::w0, exit_store[i + 1]);
				}
			}
			else {
				// The interpreter runs the unit from its first prefix again;
				// prefixes emitted above recompute the same DSR.
				store_pc(unit.pc);
				const A::Gp result = A::w0;
				CallHelper(e, reinterpret_cast<const void*>(&HelperInterpret),
					{Arg(uint32_t(i)), Arg(uint32_t(unit.next_pc)), Arg(uint32_t(csr))}, &result);
				if (terminator) {
					a.b(exit_ret[i + 1]);
					break;
				}
				a.cbnz(A::w0, exit_ret[i + 1]);
			}
			if (i + 1 < n) {
				a.cmp(budget, uint32_t(i + 1));
				a.b_eq(exit_store[i + 1]);
			}
			else {
				// Ran off the unit limit (or the next word does not decode):
				// continue at the successor.
				store_pc(unit.next_pc);
				a.b(link[i + 1]);
			}
		}
		// Native instructions count toward the debugger's instruction counter;
		// interpreted ones counted themselves.
		const void* counter = &cpu.Debug().InstructionCounter();
		const auto count_native = [&](uint32_t count) {
			if (!count) return;
			e.MovPtr(A::x16, counter);
			a.ldr(A::x17, A::ptr(A::x16));
			a.add(A::x17, A::x17, count);
			a.str(A::x17, A::ptr(A::x16));
		};
		for (size_t k = 1; k <= n; ++k) {
			a.bind(exit_store[k]);
			store_pc(units[k - 1].next_pc);
			a.bind(exit_ret[k]);
			count_native(native_before[k]);
			e.Mov(A::w0, uint32_t(k));
			a.b(common_exit);

			if (psw_exit[k].is_valid()) {
				a.bind(psw_exit[k]);
				a.ldrb(A::w0, ctx_field(offsetof(U8JitContext, pending)));
				a.cbnz(A::w0, exit_ret[k]);
			}
			a.bind(link[k]);
			count_native(native_before[k]);
			a.ldr(A::w0, ctx_field(offsetof(U8JitContext, done)));
			a.add(A::w0, A::w0, uint32_t(k));
			a.str(A::w0, ctx_field(offsetof(U8JitContext, done)));
			a.subs(budget, budget, uint32_t(k));
			a.b_ne(dispatch);
			a.mov(A::w0, A::wzr);
			a.b(common_exit);
		}

		// Dispatch to the compiled block at CSR:PC, under the same conditions
		// as U8Jit::Run; otherwise return to the batch loop.
		a.bind(dispatch);
		a.ldrb(A::w0, ctx_field(offsetof(U8JitContext, chain)));
		a.cbz(A::w0, stop);
		e.Load(A::w1, cpu.reg_csr.raw);
		e.TstImm(A::w1, uint32_t(~cpu.impl_csr_mask & 0xFFFF) | 0xFFF0u);
		a.b_ne(stop);
		e.Load(A::w2, cpu.reg_pc.raw);
		a.tst(A::w2, 1);
		a.b_ne(stop);
		e.MovPtr(A::x16, impl->segments);
		a.ldr(A::x16, A::ptr(A::x16, A::x1, A::lsl(3)));
		a.cbz(A::x16, stop);
		a.lsr(A::w2, A::w2, 1);
		e.Mov(A::w3, uint32_t(sizeof(Impl::Entry)));
		a.madd(A::x16, A::x2, A::x3, A::x16);
		a.ldr(A::x16, A::ptr(A::x16, int32_t(offsetof(Impl::Entry, body))));
		a.cbz(A::x16, stop);
		e.MovPtr(A::x17, &chip.isMIBlocked);
		a.strb(A::wzr, A::ptr(A::x17));
		a.br(A::x16);
		a.bind(stop);
		a.mov(A::w0, A::wzr);
		a.b(common_exit);

		for (auto& cold_body : e.cold) cold_body();
		a.bind(common_exit);
		a.ldr(A::w1, ctx_field(offsetof(U8JitContext, done)));
		a.add(A::w0, A::w0, A::w1);
		a.bind(epilog);
		a.ldp(A::x19, A::x20, A::ptr(A::sp, 16));
		a.ldp(A::x21, A::x22, A::ptr(A::sp, 32));
		a.ldp(A::x23, A::x24, A::ptr(A::sp, 48));
		a.ldp(A::x25, A::x26, A::ptr(A::sp, 64));
		a.ldp(A::x27, A::x28, A::ptr(A::sp, 80));
		a.ldp(A::x29, A::x30, A::ptr_post(A::sp, kFrame));
		a.ret(A::x30);

		Fn fn = nullptr;
		if (impl->runtime.add(&fn, &code) != asmjit::kErrorOk)
			throw std::runtime_error("U8 JIT: cannot add code");
		body_address = reinterpret_cast<const char*>(fn) + code.label_offset_from_base(body);
		++stats.blocks;
		stats.block_insns += n;
		stats.native_insns += native;
		stats.code_bytes += code.code_size();
		return fn;
	}
#endif
#else
	struct U8Jit::Impl {};
	U8Jit::U8Jit(Emulator& emulator) : emulator(emulator) {}
	U8Jit::~U8Jit() = default;
	bool U8Jit::Supported() { return false; }
	bool U8Jit::Eligible() const { return false; }
	void U8Jit::Flush() {}
	uint32_t U8Jit::Run(U8JitContext&, uint32_t) { return 0; }
#endif
} // namespace casioemu
