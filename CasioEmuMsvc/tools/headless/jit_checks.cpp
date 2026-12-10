// Differential fuzzing of the U8 JIT against the interpreter.
//
//   cemu_headless jit-check <u8-model-dir> [--group alu|shift|mem|branch|all]
//                           [--iterations N] [--seed S] [--length N] [--quiet]
//
// Each iteration writes a random instruction sequence of the chosen group into
// a scratch ROM area, picks a random CPU state (in "pointer" iterations every
// ER pair, EA, SP, BP and FP address RAM, sometimes ROM), runs it once as a JIT
// block and once through CPU::Next() for the same number of instructions, and
// compares the complete CPU state, all of RAM and the debugger's instruction
// count. A coverage table lists which instruction forms compile natively.
// About a quarter of the instructions get one or two random DSR prefixes, so
// accesses also reach other data segments; writable pages of every segment are
// restored between the two runs.
#include "Chipset/CPU.hpp"
#include "Chipset/Chipset.hpp"
#include "Chipset/MMU.hpp"
#include "Chipset/U8Decoder.hpp"
#include "Chipset/U8Jit.hpp"
#include "Emulator.hpp"
#include "Ext/Random.hpp"
#include "ModelConfig.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
	using namespace casioemu;
	using Op = U8Operation;

	const char* const kOpNames[] = {
		"Invalid",
		"ADD", "ADD16", "ADDC", "AND", "MOV16", "MOV", "OR", "XOR", "CMP16", "SUB", "SUBC",
		"SLL", "SLLC", "SRA", "SRL", "SRLC",
		"LS_EA", "LS_R", "LS_I_R", "LS_BP", "LS_FP", "LS_I",
		"ADDSP", "CTRL", "PUSH", "PUSHL", "POP", "POPL", "CR_R", "CR_EA", "LEA",
		"DAA", "DAS", "NEG", "BITMOD", "PSW_OR", "PSW_AND", "CPLC", "BC", "EXTBW",
		"SWI", "BRK", "B", "BL", "MUL", "DIV", "INC_EA", "DEC_EA", "RT", "RTI", "NOP", "DSR",
		"ICESWI", "RTICE"};
	static_assert(std::size(kOpNames) == size_t(Op::RTICE) + 1);

	struct Group {
		const char* name;
		std::vector<Op> ops;
	};
	const std::vector<Group> kGroups = {
		{"alu", {Op::ADD, Op::ADD16, Op::ADDC, Op::AND, Op::MOV16, Op::MOV, Op::OR, Op::XOR, Op::CMP16, Op::SUB,
			Op::SUBC, Op::NEG, Op::DAA, Op::DAS, Op::EXTBW}},
		{"shift", {Op::SLL, Op::SLLC, Op::SRA, Op::SRL, Op::SRLC}},
		{"mem", {Op::LS_EA, Op::LS_R, Op::LS_I_R, Op::LS_BP, Op::LS_FP, Op::LS_I, Op::LEA, Op::PUSH, Op::PUSHL,
			Op::POP, Op::ADDSP, Op::CTRL, Op::INC_EA, Op::DEC_EA, Op::BITMOD, Op::CR_R, Op::CR_EA}},
		{"branch", {Op::B, Op::BL, Op::BC, Op::RT, Op::PSW_OR, Op::PSW_AND, Op::CPLC, Op::MUL, Op::DIV, Op::NOP}},
	};

	bool Terminates(Op op, uint16_t hint) {
		switch (op) {
		case Op::B: case Op::BL: case Op::BC: case Op::RT: case Op::RTI: case Op::RTICE: case Op::SWI:
		case Op::BRK: case Op::ICESWI: case Op::POPL: case Op::PSW_OR: case Op::PSW_AND:
			return true;
		case Op::CTRL:
			return (hint >> 8) == 6 || (hint >> 8) == 7;
		default:
			return false;
		}
	}

	struct Form {
		const CPU::OpcodeSource* source;
		Op op;
	};

	struct Fuzzer {
		Emulator& emu;
		Chipset& chip;
		CPU& cpu;
		MMU& mmu;
		std::mt19937_64 rng;
		std::map<Op, std::vector<Form>> forms;
		std::vector<std::pair<uint8_t*, uint32_t>> ram; // writable direct pages of every segment (data, address)
		uint16_t ram_lo = 0, ram_hi = 0;              // largest contiguous RAM run
		static constexpr uint16_t kCsr = 1, kPc = 0x2000;
		static constexpr size_t kCodeOffset = 0x10000 + kPc, kCodeBytes = 0x200;
		std::vector<uint8_t> saved_code;
		size_t verbose_left = 0;

		Fuzzer(Emulator& emu, uint64_t seed)
			: emu(emu), chip(emu.chipset), cpu(emu.chipset.cpu), mmu(emu.chipset.mmu), rng(seed) {
			for (size_t i = 0; i < CPU::OpcodeSourceCount(); ++i) {
				const auto& source = CPU::opcode_sources[i];
				forms[U8Decoder::OperationForHandler(source.handler_function)].push_back({&source, U8Decoder::OperationForHandler(source.handler_function)});
			}
			size_t run_start = 0, run_len = 0, best_start = 0, best_len = 0;
			for (size_t page = MMU::PagesPerSegment; page < 256 * MMU::PagesPerSegment; ++page) {
				const auto* entry = mmu.PageAt(page << MMU::PageBits);
				if (entry && entry->write) ram.push_back({entry->write, uint32_t(page << MMU::PageBits)});
			}
			for (size_t page = 0; page < MMU::PagesPerSegment; ++page) {
				const auto* entry = mmu.PageAt(page << MMU::PageBits);
				if (entry && entry->write) {
					ram.push_back({entry->write, uint32_t(page << MMU::PageBits)});
					if (!run_len) run_start = page;
					if (++run_len > best_len) { best_len = run_len; best_start = run_start; }
				}
				else run_len = 0;
			}
			if (best_len < 2) throw std::runtime_error("model has no RAM in data segment 0");
			ram_lo = uint16_t(best_start << MMU::PageBits);
			ram_hi = uint16_t(((best_start + best_len) << MMU::PageBits) - 1);
			if (chip.rom_data.size() < kCodeOffset + kCodeBytes) throw std::runtime_error("ROM too small for the scratch code area");
			saved_code.assign(chip.rom_data.begin() + kCodeOffset, chip.rom_data.begin() + kCodeOffset + kCodeBytes);
			// Computed addresses (LEA disp16, ER + disp) can reach SFRs, whose
			// reads and writes have side effects that SaveRam/LoadRam cannot
			// undo between the two runs. Disable every callback region: such
			// accesses still take the JIT slow path but read as unmapped (0) and
			// drop writes, identically in both runs. Direct regions refuse.
			for (auto* region : mmu.GetRegions()) {
				if (!mmu.IsRegionEnabled(region)) continue;
				try {
					mmu.SetRegionEnabled(region, false);
					disabled_regions.push_back(region);
				}
				catch (const std::logic_error&) {}
			}
		}
		~Fuzzer() {
			for (auto* region : disabled_regions) mmu.SetRegionEnabled(region, true);
			std::copy(saved_code.begin(), saved_code.end(), chip.rom_data.begin() + kCodeOffset);
		}
		std::vector<MMURegion*> disabled_regions;

		uint32_t Rand(uint32_t n) { return uint32_t(rng() % n); }
		uint16_t RamAddress(uint16_t margin) {
			return uint16_t(ram_lo + margin + Rand(uint32_t(ram_hi - ram_lo - 2 * margin)));
		}
		// Mostly RAM; sometimes ROM (direct reads, callback writes).
		uint16_t DataAddress(uint16_t margin) {
			if (Rand(10) == 0) return uint16_t(0x1000 + Rand(0x6000));
			return RamAddress(margin);
		}

		// Zero to two DSR prefixes: DSR <- #imm (mostly segment 0..7), DSR <- Rd,
		// or the reuse prefix.
		void Prefixes(std::vector<uint16_t>& words) {
			if (Rand(4)) return;
			const auto count = 1 + Rand(4) / 3;
			for (uint32_t k = 0; k < count; ++k) {
				switch (Rand(3)) {
				case 0: words.push_back(uint16_t(0xE300 | (Rand(4) ? Rand(8) : Rand(256)))); break;
				case 1: words.push_back(uint16_t(0x900F | Rand(16) << 4)); break;
				default: words.push_back(0xFE9F); break;
				}
			}
		}

		// A random encoding of one form. Returns false if it decodes differently.
		bool Encode(const Form& form, std::vector<uint16_t>& words, bool pointers) {
			const auto& source = *form.source;
			uint16_t opcode = source.opcode;
			for (const auto& operand : source.operands)
				if (operand.mask) opcode |= uint16_t((rng() & operand.mask) << operand.shift);
			const auto& decoded = U8Decoder::Shared().Decode(opcode);
			if (decoded.operation != form.op || decoded.hint != source.hint) return false;
			words.push_back(opcode);
			if (source.hint & CPU::H_TI) {
				uint16_t imm = uint16_t(rng());
				if (pointers) {
					if (form.op == Op::LS_I_R) imm = uint16_t(Rand(64));
					else if (form.op == Op::LS_I || form.op == Op::LEA || form.op == Op::BITMOD) imm = DataAddress(16);
				}
				words.push_back(imm);
			}
			return true;
		}

		U8State RandomState(bool pointers) {
			U8State s{};
			for (auto& r : s.r) r = uint8_t(rng());
			for (auto& r : s.cr) r = uint8_t(rng());
			for (int i = 0; i < 4; ++i) {
				s.elr[i] = uint16_t(rng());
				s.ecsr[i] = uint16_t(rng() & cpu.impl_csr_mask);
				s.epsw[i] = uint8_t(rng());
			}
			// EA and SP always address RAM (or ROM): INC/DEC_EA, PUSH/POP and
			// fallback instructions must not touch peripherals, whose state is
			// not restored between the two runs.
			s.ea = DataAddress(16);
			s.sp = uint16_t(RamAddress(48) & ~1u);
			if (pointers) {
				for (int pair = 0; pair < 16; pair += 2) {
					if (Rand(8) == 0) continue;
					const auto address = DataAddress(48);
					s.r[pair] = uint8_t(address);
					s.r[pair + 1] = uint8_t(address >> 8);
				}
			}
			s.pc = kPc;
			s.csr = kCsr;
			s.last_dsr = uint8_t(Rand(2) ? 0 : rng());
			// A DSR-prefixed instruction leaves reg_dsr set until the next one.
			s.dsr = Rand(4) ? 0 : uint8_t(s.last_dsr & cpu.dsr_mask);
			s.fetch_addition = 2;
			s.cpu_run_stat = true;
			s.mi_blocked = Rand(2) != 0;
			return s;
		}

		void WriteCode(const std::vector<uint16_t>& words) {
			// Unused space holds BC AL,+0 (0xCE00): a harmless terminator. (BRK
			// would leave an interrupt pending, which ends every later block.)
			for (size_t i = 0; i < kCodeBytes; i += 2) {
				chip.rom_data[kCodeOffset + i] = 0x00;
				chip.rom_data[kCodeOffset + i + 1] = 0xCE;
			}
			for (size_t i = 0; i < words.size(); ++i) {
				chip.rom_data[kCodeOffset + 2 * i] = uint8_t(words[i]);
				chip.rom_data[kCodeOffset + 2 * i + 1] = uint8_t(words[i] >> 8);
			}
		}

		std::vector<uint8_t> SaveRam() const {
			std::vector<uint8_t> bytes;
			for (const auto& [page, base] : ram) bytes.insert(bytes.end(), page, page + MMU::PageSize);
			return bytes;
		}
		void LoadRam(const std::vector<uint8_t>& bytes) {
			size_t at = 0;
			for (const auto& [page, base] : ram) { std::memcpy(page, bytes.data() + at, MMU::PageSize); at += MMU::PageSize; }
		}

		static std::string Diff(const U8State& a, const U8State& b) {
			std::string out;
			char text[96];
			const auto field = [&](const char* name, uint64_t x, uint64_t y) {
				if (x == y) return;
				std::snprintf(text, sizeof text, " %s %llX/%llX", name, (unsigned long long)x, (unsigned long long)y);
				out += text;
			};
			for (int i = 0; i < 16; ++i) {
				std::snprintf(text, sizeof text, "R%d", i); field(text, a.r[i], b.r[i]);
				std::snprintf(text, sizeof text, "CR%d", i); field(text, a.cr[i], b.cr[i]);
			}
			for (int i = 0; i < 4; ++i) {
				std::snprintf(text, sizeof text, "ELR%d", i); field(text, a.elr[i], b.elr[i]);
				std::snprintf(text, sizeof text, "ECSR%d", i); field(text, a.ecsr[i], b.ecsr[i]);
				std::snprintf(text, sizeof text, "EPSW%d", i); field(text, a.epsw[i], b.epsw[i]);
			}
			field("PC", a.pc, b.pc); field("CSR", a.csr, b.csr); field("SP", a.sp, b.sp); field("EA", a.ea, b.ea);
			field("DSR", a.dsr, b.dsr); field("LAST_DSR", a.last_dsr, b.last_dsr);
			field("FETCH_ADD", a.fetch_addition, b.fetch_addition); field("RUN", a.cpu_run_stat, b.cpu_run_stat);
			field("MIBLOCK", a.mi_blocked, b.mi_blocked);
			return out;
		}

		static std::string Words(const std::vector<uint16_t>& words) {
			std::string out;
			char text[8];
			for (auto w : words) { std::snprintf(text, sizeof text, " %04X", w); out += text; }
			return out;
		}

		static std::string Describe(const U8State& s) {
			std::string out = "R:";
			char text[64];
			for (auto r : s.r) { std::snprintf(text, sizeof text, " %02X", r); out += text; }
			std::snprintf(text, sizeof text, " PSW %02X SP %04X EA %04X LR %04X:%04X MIB %d", s.epsw[0], s.sp, s.ea,
				s.ecsr[0], s.elr[0], s.mi_blocked);
			return out + text;
		}

		// Runs code from state s as a block (up to max instructions) and through
		// the interpreter. Returns an error description, or empty if they agree.
		std::string Compare(U8Jit& jit, const std::vector<uint16_t>& words, const U8State& s, uint32_t max,
			uint32_t& ran, uint64_t& native_delta) {
			WriteCode(words);
			jit.Flush();
			const auto ram0 = SaveRam();
			auto& counter = cpu.Debug().InstructionCounter();

			LoadRam(ram0);
			cpu.RestoreState(s);
			const auto count0 = counter;
			const auto native0 = jit.Stats().native_insns;
			U8JitContext ctx;
			ctx.t0 = chip.GetScheduleStats().ticks + 1;
			ran = jit.Run(ctx, max);
			native_delta = jit.Stats().native_insns - native0;
			const auto jit_state = cpu.CaptureState();
			const auto jit_ram = SaveRam();
			const auto jit_count = counter - count0;
			if (!ran) return {};
			if (chip.InterruptPending()) return "an interrupt became pending";
			if (ran > max) return "block ran past its budget";

			LoadRam(ram0);
			cpu.RestoreState(s);
			const auto count1 = counter;
			for (uint32_t i = 0; i < ran; ++i) cpu.Next();
			const auto ref_state = cpu.CaptureState();
			const auto ref_ram = SaveRam();
			const auto ref_count = counter - count1;

			std::string error = Diff(jit_state, ref_state);
			if (jit_count != ref_count) error += " instruction-count " + std::to_string(jit_count) + "/" + std::to_string(ref_count);
			for (size_t i = 0, shown = 0; i < jit_ram.size() && shown < 8; ++i) {
				if (jit_ram[i] == ref_ram[i]) continue;
				char text[64];
				const auto address = ram[i / MMU::PageSize].second + i % MMU::PageSize;
				std::snprintf(text, sizeof text, " [%06zX] %02X/%02X", size_t(address), jit_ram[i], ref_ram[i]);
				error += text;
				++shown;
			}
			return error;
		}
	};
} // namespace

int CheckU8Jit(const std::vector<std::string>& args) {
	if (args.empty()) throw std::runtime_error("jit-check expects a model directory");
	std::string group_name = "all";
	uint64_t iterations = 20000, seed = 0x55AA1234, length = 8;
	bool quiet = false;
	for (size_t i = 1; i < args.size(); ++i) {
		const auto next = [&]() -> const std::string& {
			if (i + 1 >= args.size()) throw std::runtime_error("missing value for " + args[i]);
			return args[++i];
		};
		if (args[i] == "--group") group_name = next();
		else if (args[i] == "--iterations") iterations = std::stoull(next());
		else if (args[i] == "--seed") seed = std::stoull(next(), nullptr, 0);
		else if (args[i] == "--length") length = std::max<uint64_t>(1, std::stoull(next()));
		else if (args[i] == "--quiet") quiet = true;
		else throw std::runtime_error("unknown jit-check option " + args[i]);
	}
	if (!U8Jit::Supported()) {
		std::printf("U8 JIT not supported on this host\n");
		return 0;
	}
	std::vector<const Group*> groups;
	for (const auto& group : kGroups)
		if (group_name == "all" || group_name == group.name) groups.push_back(&group);
	if (groups.empty()) throw std::runtime_error("unknown group " + group_name);

	ModelInfo model{};
	std::string error;
	if (!LoadModelInfoFromFolder(args[0], model, nullptr, &error)) throw std::runtime_error("cannot load model: " + error);
	util::Random::seed(0x4A4954);
	Emulator emu(model, false, true, args[0]);
	emu.chipset.cpu.SetInterpreter(CPU::Interpreter::Predecoded);
	// Boot until no interrupt is pending: blocks end at any pending interrupt.
	for (int i = 0; i < 100 && (i < 20 || emu.chipset.InterruptPending()); ++i) emu.chipset.RunSlice(100000);
	if (emu.chipset.InterruptPending()) throw std::runtime_error("an interrupt stays pending after boot");
	emu.chipset.run_mode = Chipset::RM_RUN;
	Fuzzer fuzz(emu, seed);
	U8Jit jit(emu);

	// Coverage: one block per form, the form followed by the filler branch.
	size_t forms_total = 0, forms_native = 0;
	for (const auto* group : groups) {
		std::printf("%s:", group->name);
		for (auto op : group->ops) {
			size_t native = 0, total = 0;
			for (const auto& form : fuzz.forms[op]) {
				std::vector<uint16_t> words;
				for (int attempt = 0; attempt < 64 && words.empty(); ++attempt) fuzz.Encode(form, words, true);
				if (words.empty()) continue;
				uint32_t ran = 0;
				uint64_t delta = 0;
				const auto s = fuzz.RandomState(true);
				const auto problem = fuzz.Compare(jit, words, s, 1, ran, delta);
				if (!problem.empty()) {
					std::printf("\nFAIL coverage %s code%s: %s\n  state %s\n", kOpNames[size_t(op)], Fuzzer::Words(words).c_str(),
						problem.c_str(), Fuzzer::Describe(s).c_str());
					return 1;
				}
				++total;
				native += delta != 0;
			}
			forms_total += total;
			forms_native += native;
			std::printf(" %s %zu/%zu", kOpNames[size_t(op)], native, total);
		}
		std::printf("\n");
	}

	// Random sequences.
	uint64_t compared = 0, instructions = 0, native_total = 0;
	for (uint64_t it = 0; it < iterations; ++it) {
		const auto* group = groups[fuzz.Rand(uint32_t(groups.size()))];
		const bool pointers = group->name == std::string("mem") || fuzz.Rand(2);
		const auto count = 1 + fuzz.Rand(uint32_t(length));
		std::vector<uint16_t> words;
		for (uint32_t k = 0; k < count; ++k) {
			// Occasionally mix in other groups' instructions; memory instructions
			// only when every pointer register addresses memory.
			const auto* from = fuzz.Rand(8) == 0 ? &kGroups[fuzz.Rand(uint32_t(kGroups.size()))] : group;
			if (!pointers && from->name == std::string("mem")) continue;
			const auto op = from->ops[fuzz.Rand(uint32_t(from->ops.size()))];
			const auto& candidates = fuzz.forms[op];
			if (candidates.empty()) continue;
			const auto& form = candidates[fuzz.Rand(uint32_t(candidates.size()))];
			if (Terminates(op, form.source->hint) && k + 1 < count) continue;
			const auto before = words.size();
			fuzz.Prefixes(words);
			bool encoded = false;
			for (int attempt = 0; attempt < 16 && !encoded; ++attempt)
				encoded = fuzz.Encode(form, words, pointers);
			if (!encoded) words.resize(before);
		}
		if (words.empty()) continue;
		const auto s = fuzz.RandomState(pointers);
		const uint32_t max = 1 + fuzz.Rand(count + 2);
		uint32_t ran = 0;
		uint64_t delta = 0;
		const auto problem = fuzz.Compare(jit, words, s, max, ran, delta);
		if (!problem.empty()) {
			std::printf("FAIL iteration %llu (seed %llu, group %s, budget %u, ran %u)\n  code%s\n  state %s\n  jit/interpreter:%s\n",
				(unsigned long long)it, (unsigned long long)seed, group->name, max, ran, Fuzzer::Words(words).c_str(),
				Fuzzer::Describe(s).c_str(), problem.c_str());
			return 1;
		}
		++compared;
		instructions += ran;
		native_total += delta;
		if (!quiet && (it + 1) % 5000 == 0)
			std::printf("  %llu iterations, %llu instructions\n", (unsigned long long)(it + 1), (unsigned long long)instructions);
	}
	std::printf("U8 JIT checks passed: %zu/%zu forms native, %llu sequences, %llu instructions (%llu compiled natively)\n",
		forms_native, forms_total, (unsigned long long)compared, (unsigned long long)instructions,
		(unsigned long long)native_total);
	return 0;
}
