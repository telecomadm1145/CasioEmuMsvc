#include "Chipset/CPU.hpp"
#include "Chipset/U8Jit.hpp"
#include "Chipset/Chipset.hpp"
#include "Chipset/MMU.hpp"
#include "Emulator.hpp"
#include "Ext/AbsLoader.h"
#include "Ext/Random.hpp"
#include "ModelConfig.h"

#include <algorithm>
#include <array>
#include <optional>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
	using namespace casioemu;

	void Require(bool cond, const std::string& msg) {
		if (!cond)
			throw std::runtime_error("abs-check failed: " + msg);
	}

	std::vector<uint8_t> ReadFileBytes(const std::string& path) {
		std::ifstream in(path, std::ios::binary);
		if (!in)
			throw std::runtime_error("abs-check: cannot open " + path);
		return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	}

	void AppendU16LE(std::vector<uint8_t>& out, uint16_t v) {
		out.push_back(static_cast<uint8_t>(v & 0xFF));
		out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	}

	void AppendU32LE(std::vector<uint8_t>& out, uint32_t v) {
		out.push_back(static_cast<uint8_t>(v & 0xFF));
		out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
		out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
		out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
	}

	void AppendOmfRecord(std::vector<uint8_t>& out, uint8_t type, const std::vector<uint8_t>& payload) {
		const uint16_t rec_len = static_cast<uint16_t>(payload.size() + 1);
		out.push_back(type);
		AppendU16LE(out, rec_len);
		out.insert(out.end(), payload.begin(), payload.end());
		uint8_t sum = static_cast<uint8_t>(type + (rec_len & 0xFF) + (rec_len >> 8));
		for (uint8_t b : payload)
			sum = static_cast<uint8_t>(sum + b);
		out.push_back(static_cast<uint8_t>((0x100u - sum) & 0xFFu));
	}

	std::vector<uint8_t> MakeOmfModHdr(const std::string& mod, const std::string& target) {
		std::vector<uint8_t> p;
		p.push_back(static_cast<uint8_t>(mod.size()));
		p.insert(p.end(), mod.begin(), mod.end());
		p.push_back(0x04); // nX-U8/U16 family
		p.push_back(0x01);
		p.push_back(static_cast<uint8_t>(target.size()));
		p.insert(p.end(), target.begin(), target.end());
		p.push_back(0x02); // RLU8
		p.push_back(0x04); // ver
		p.push_back(0x00); // subver
		return p;
	}

	std::vector<uint8_t> MakeOmfContent(uint8_t seg, uint32_t off, uint16_t seg_id, uint8_t seg_type, const std::vector<uint8_t>& data) {
		std::vector<uint8_t> p;
		p.push_back(seg);
		AppendU32LE(p, off);
		AppendU16LE(p, seg_id);
		p.push_back(seg_type);
		p.insert(p.end(), data.begin(), data.end());
		return p;
	}

	std::vector<uint8_t> MakeOmfPubEntry(uint16_t seg_id, uint8_t seg_type, uint8_t addr_mode, uint8_t seg, uint32_t off, const std::string& name) {
		std::vector<uint8_t> p;
		AppendU16LE(p, seg_id);
		p.push_back(0);
		p.push_back(seg_type);
		p.push_back(0);
		p.push_back(0);
		p.push_back(0);
		p.push_back(addr_mode);
		p.push_back(seg);
		AppendU32LE(p, off);
		p.push_back(static_cast<uint8_t>(name.size()));
		p.insert(p.end(), name.begin(), name.end());
		return p;
	}

	std::vector<uint8_t> MakeOmfComEntry(uint16_t seg_id, uint8_t seg_type, uint8_t addr_mode, uint8_t seg, uint32_t off, uint32_t size, const std::string& name) {
		std::vector<uint8_t> p;
		AppendU16LE(p, seg_id);
		p.push_back(0);
		p.push_back(seg_type);
		p.push_back(0);
		p.push_back(0);
		p.push_back(addr_mode);
		p.push_back(seg);
		AppendU32LE(p, off);
		AppendU32LE(p, size);
		p.push_back(static_cast<uint8_t>(name.size()));
		p.insert(p.end(), name.begin(), name.end());
		return p;
	}

	std::vector<uint8_t> MakeOmfDbgLocal(uint16_t seg_id, uint8_t seg_type, uint8_t addr_mode, uint8_t seg, uint32_t off, const std::string& name) {
		std::vector<uint8_t> p;
		p.push_back(0); // local subtype
		AppendU16LE(p, seg_id);
		p.push_back(seg_type);
		p.push_back(0);
		p.push_back(0);
		p.push_back(0);
		p.push_back(addr_mode);
		p.push_back(seg);
		AppendU32LE(p, off);
		p.push_back(static_cast<uint8_t>(name.size()));
		p.insert(p.end(), name.begin(), name.end());
		return p;
	}

	std::vector<uint8_t> MakeOmfSegDef(uint16_t seg_id, uint8_t seg_type, uint8_t addr_mode, uint8_t seg, uint32_t off, const std::string& name) {
		std::vector<uint8_t> p;
		AppendU16LE(p, seg_id);
		p.push_back(0);
		p.push_back(seg_type);
		p.push_back(0);
		p.push_back(0);
		p.push_back(addr_mode);
		p.push_back(seg);
		AppendU32LE(p, off);
		p.push_back(addr_mode);
		p.push_back(seg);
		AppendU32LE(p, off);
		AppendU32LE(p, 0x10);
		p.push_back(0);
		p.push_back(0);
		p.push_back(0);
		p.push_back(static_cast<uint8_t>(name.size()));
		p.insert(p.end(), name.begin(), name.end());
		return p;
	}

	const AbsSymbol* FindSymbol(const std::vector<AbsSymbol>& syms, const std::string& name) {
		for (const auto& s : syms)
			if (s.name == name) return &s;
		return nullptr;
	}

	std::map<uint32_t, uint8_t> ParseSrec(const std::string& path) {
		std::ifstream in(path);
		if (!in)
			throw std::runtime_error("abs-check: cannot open SREC " + path);
		std::map<uint32_t, uint8_t> mem;
		std::string line;
		auto hexByte = [](const std::string& s, size_t i) -> uint8_t {
			return static_cast<uint8_t>(std::stoul(s.substr(i, 2), nullptr, 16));
		};
		while (std::getline(in, line)) {
			while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
				line.pop_back();
			if (line.size() < 4 || line[0] != 'S') continue;
			const char t = line[1];
			int addr_bytes = 0;
			if (t == '1') addr_bytes = 2;
			else if (t == '2') addr_bytes = 3;
			else if (t == '3') addr_bytes = 4;
			else continue;
			const size_t count = hexByte(line, 2);
			uint32_t addr = 0;
			for (int i = 0; i < addr_bytes; ++i)
				addr = (addr << 8) | hexByte(line, 4 + i * 2);
			const size_t data_bytes = count - static_cast<size_t>(addr_bytes) - 1;
			for (size_t i = 0; i < data_bytes; ++i)
				mem[addr + static_cast<uint32_t>(i)] = hexByte(line, 4 + (addr_bytes + i) * 2);
		}
		return mem;
	}

	std::vector<uint8_t> LiveWords(uint8_t marker) {
		std::vector<uint8_t> rom(0x104, 0);
		rom[1] = 0x90;
		for (size_t i = 2; i < 0x100; i += 2) rom[i + 1] = 1;
		rom[0x100] = marker; // MOV R0,#marker
		rom[0x102] = 0xFE;
		rom[0x103] = 0xCE; // BC AL,-2 words
		return rom;
	}

	std::vector<uint8_t> LiveOmf(uint8_t marker) {
		std::vector<uint8_t> omf;
		AppendOmfRecord(omf, 0x02, MakeOmfModHdr("live", "ML621748"));
		AppendOmfRecord(omf, 0x06, MakeOmfContent(0, 0, 0, 0, LiveWords(marker)));
		AppendOmfRecord(omf, 0x16, MakeOmfPubEntry(0, 0, 2, 0, 0x100, "_live_omf"));
		AppendOmfRecord(omf, 0x04, {4, 'l', 'i', 'v', 'e'});
		return omf;
	}

	std::vector<uint8_t> LiveElf(uint8_t marker) {
		constexpr uint16_t shoff = 52, textoff = shoff + 4 * 40;
		constexpr uint16_t symoff = textoff + 0x104, stroff = symoff + 32;
		std::vector<uint8_t> elf(stroff);
		auto w = [&](size_t at, uint32_t value, unsigned bytes = 4) {
			for (unsigned i = 0; i < bytes; ++i) elf.at(at + i) = uint8_t(value >> (8 * i));
		};
		elf[0] = 0x7F; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
		elf[4] = elf[5] = elf[6] = 1;
		w(16, 2, 2); w(18, 0x104, 2); w(20, 1);
		// Intentionally different from the CPU reset vector.
		w(24, 0x200); w(32, shoff); w(40, 52, 2); w(46, 40, 2); w(48, 4, 2);
		w(shoff + 40 + 4, 1); w(shoff + 40 + 8, 6); w(shoff + 40 + 16, textoff);
		w(shoff + 40 + 20, 0x104); w(shoff + 40 + 32, 2);
		w(shoff + 80 + 4, 2); w(shoff + 80 + 16, symoff); w(shoff + 80 + 20, 32);
		w(shoff + 80 + 24, 3); w(shoff + 80 + 28, 1); w(shoff + 80 + 32, 4); w(shoff + 80 + 36, 16);
		const char names[] = "\0live_elf";
		w(shoff + 120 + 4, 3); w(shoff + 120 + 16, stroff); w(shoff + 120 + 20, sizeof names);
		w(symoff + 16, 1); w(symoff + 20, 0x100); w(symoff + 24, 4);
		elf[symoff + 28] = 0x12; w(symoff + 30, 1, 2);
		const auto rom = LiveWords(marker);
		std::copy(rom.begin(), rom.end(), elf.begin() + textoff);
		elf.insert(elf.end(), names, names + sizeof names);
		return elf;
	}

	void AppendHexRecord(std::vector<uint8_t>& out, uint8_t type, uint16_t addr,
		std::span<const uint8_t> payload = {}) {
		out.push_back(':');
		const char digits[] = "0123456789ABCDEF";
		uint8_t sum = 0;
		const auto hex = [&](uint8_t byte) {
			out.push_back(digits[byte >> 4]);
			out.push_back(digits[byte & 15]);
			sum = uint8_t(sum + byte);
		};
		hex(uint8_t(payload.size())); hex(uint8_t(addr >> 8)); hex(uint8_t(addr)); hex(type);
		for (auto byte : payload) hex(byte);
		hex(uint8_t(-sum));
		out.push_back('\r'); out.push_back('\n');
	}

	std::vector<uint8_t> LiveHex(uint8_t marker, bool eof = true, bool segment = false, bool high_bank = true) {
		std::vector<uint8_t> hex;
		const auto rom = LiveWords(marker);
		for (size_t i = 0; i < rom.size(); i += 16)
			AppendHexRecord(hex, 0, uint16_t(i), std::span<const uint8_t>(rom).subspan(i, std::min(size_t(16), rom.size() - i)));
		const uint8_t upper[] = {uint8_t(!segment ? 0 : high_bank ? 0x10 : 8), uint8_t(!segment && high_bank ? 1 : 0)};
		const uint8_t far[] = {0x58, 0xA3}, entry[] = {0, uint8_t(segment ? 0x20 : 0), uint8_t(segment ? 0 : 2), 0};
		AppendHexRecord(hex, segment ? 2 : 4, 0, upper);
		AppendHexRecord(hex, 0, !segment && !high_bank ? 0x8010 : 0x10, far);
		AppendHexRecord(hex, segment ? 3 : 5, 0, entry);
		if (eof) AppendHexRecord(hex, 1, 0);
		return hex;
	}

	void RunSyntheticLiveTests(const std::string& model_dir) {
		ModelInfo model{};
		std::string error;
		Require(LoadModelInfoFromFolder(model_dir, model, nullptr, &error), "synthetic live model: " + error);
		Require(!IsEpsFamily(model.hardware_id) && model.hardware_id != HW_TI_MULTI_VIEW,
			"abs-check expects an nX model");
		struct Stage {
			const char* file;
			AbsFormat format;
			uint8_t marker;
			std::vector<uint8_t> bytes;
			const char* symbol = nullptr;
			std::optional<uint32_t> entry{};
		};
		auto raw = LiveWords(0x79);
		raw.resize(std::max(raw.size(), ExpectedHardwareRomSize(model.hardware_id)), 0);
		const bool high_bank = ExpectedHardwareRomSize(model.hardware_id) > 0x10012;
		const size_t far = high_bank ? 0x10010 : 0x8010;
		const Stage stages[] = {
			{"live.omf.abs", AbsFormat::OmfU8, 0x24, LiveOmf(0x24), "_live_omf"},
			{"live.elf", AbsFormat::Elf32, 0x3A, LiveElf(0x3A), "live_elf", 0x200},
			{"live.hex", AbsFormat::IntelHex, 0x52, LiveHex(0x52, true, false, high_bank), nullptr, 0x200},
			{"live-seg.hex", AbsFormat::IntelHex, 0x65, LiveHex(0x65, true, true, high_bank), nullptr, 0x200},
			{"live.bin", AbsFormat::Unknown, 0x79, raw},
		};
		using State = std::array<uint32_t, 20>;
		std::vector<State> expected;
		for (const bool native : {false, true}) {
			util::Random::seed(0x41425331);
			Emulator emu(model, false, true, model_dir);
			auto& chip = emu.chipset;
			chip.SetScheduler(Chipset::Scheduler::Events);
			emu.SetJitEnabled(native);
			// Power-on general registers are not reset by the hardware model.
			for (auto& reg : chip.cpu.reg_r) reg.raw = 0;
			chip.cpu.reg_pc.raw = 0;
			chip.cpu.reg_csr.raw = 0;
			const uint8_t* original_mapping = chip.rom_data.data();
			int code_updates = 0;
			chip.on_rom_changed = [&]() { ++code_updates; };
			const auto state = [&]() {
				const auto& cpu = chip.cpu;
				State out{};
				for (unsigned i = 0; i < 16; ++i) out[i] = cpu.reg_r[i].raw;
				out[16] = cpu.reg_pc.raw; out[17] = cpu.reg_csr.raw;
				out[18] = cpu.reg_psw.raw; out[19] = cpu.reg_sp.raw;
				return out;
			};
			uint64_t prior_runs = 0, prior_flushes = 0;
			for (const auto& stage : stages) {
				Require(chip.ReloadRomFromBytes(stage.bytes, error, stage.file), std::string(stage.file) + ": " + error);
				Require(chip.rom_data.data() == original_mapping && chip.rom_format == stage.format,
					"publication changed mapping pointer or lost format metadata");
				if (stage.format != AbsFormat::OmfU8)
					Require(chip.rom_entry == stage.entry, "declared entry not kept as metadata");
				if (stage.symbol) {
					const auto labels = BuildCodeLabelsFromAbs(chip.abs_symbols);
					Require(lookup_symbol(0x100, labels) == stage.symbol, "new symbols were not published");
				} else Require(chip.abs_symbols.empty(), "old symbols survived reload");
				if (stage.format == AbsFormat::IntelHex)
					Require(chip.rom_data.at(far) == 0x58 && chip.rom_data.at(far + 1) == 0xA3 &&
						chip.rom_data.at(far + 2) == 0xFF, "HEX extended address or sparse fill mismatch");
				Require(chip.RunSlice(16384) == 16384, "scheduled execution stopped during synthetic reset loop");
				Require(chip.cpu.reg_r[0].raw == stage.marker && chip.cpu.reg_csr.raw == 0 &&
					(chip.cpu.reg_pc.raw == 0x100 || chip.cpu.reg_pc.raw == 0x102),
					"reset did not execute new program at vector (metadata entry is not the boot PC)");
				if (native && U8Jit::Supported() && model.hardware_id == HW_CLASSWIZ_II) {
					Require(chip.Jit() && chip.Jit()->Stats().runs > prior_runs, "native reload test never ran JIT");
					const auto& stats = chip.Jit()->Stats();
					if (prior_runs) Require(stats.flushes > prior_flushes, "hot reload never flushed the native cache");
					prior_runs = stats.runs;
					prior_flushes = stats.flushes;
				}
				if (!native) expected.push_back(state());
				else {
					const auto actual = state();
					const auto& reference = expected.at(size_t(code_updates - 1));
					for (size_t i = 0; i < actual.size(); ++i)
						Require(actual[i] == reference[i], std::string(stage.file) + " CPU slot " +
							std::to_string(i) + ": expected " + std::to_string(reference[i]) + ", got " + std::to_string(actual[i]));
				}
				if (stage.format == AbsFormat::IntelHex) {
					auto bad_checksum = LiveHex(stage.marker, true, false, high_bank);
					bad_checksum[bad_checksum.size() - 3] = '0';
					auto wrong_machine = LiveElf(stage.marker);
					wrong_machine[18] = 3; wrong_machine[19] = 0;
					auto short_elf = LiveElf(stage.marker);
					short_elf.resize(52);
					const auto saved = state();
					const auto saved_rom = chip.rom_data;
					const auto changes = code_updates;
					for (const auto& invalid : {bad_checksum, LiveHex(stage.marker, false, false, high_bank), wrong_machine, short_elf}) {
						Require(!chip.ReloadRomFromBytes(invalid, error) && !error.empty(), "invalid structured ROM accepted");
						Require(code_updates == changes && state() == saved && chip.rom_data == saved_rom &&
							chip.rom_format == AbsFormat::IntelHex && chip.rom_entry == stage.entry,
							"failed decode published part of an image");
					}
				}
			}
			Require(code_updates == int(sizeof stages / sizeof *stages), "ROM update callback count mismatched");
		}
		// Exercise the normal cold model resource loader, not just direct byte reload.
		namespace fs = std::filesystem;
		auto scratch = fs::temp_directory_path() / ("cem-abs-check-" +
			std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		Require(fs::create_directory(scratch), "could not reserve isolated ABS test directory");
		struct Temp {
			fs::path directory;
			~Temp() { std::error_code ignored; fs::remove_all(directory, ignored); }
		} temp{scratch};
		for (const auto& stage : stages) {
			const auto file = scratch / stage.file;
			{
				std::ofstream stream(file, std::ios::binary);
				stream.write(reinterpret_cast<const char*>(stage.bytes.data()), stage.bytes.size());
				Require(bool(stream), "writing synthetic ROM fixture failed");
			}
			model.rom_path = file.string();
			util::Random::seed(0x41425331);
			Emulator emu(model, false, true, model_dir);
			Require(emu.chipset.rom_format == stage.format, "cold format detection failed");
			Require(emu.chipset.RunSlice(16384) == 16384 && emu.chipset.cpu.reg_r[0].raw == stage.marker,
				"cold program did not boot from its reset vector");
			Require(emu.chipset.ReloadRomFromFile(file, error), "explicit file reload failed: " + error);
			Require(emu.chipset.ReloadRom(error), "reload of selected file failed: " + error);
			Require(emu.chipset.rom_source == file.string() && emu.chipset.rom_format == stage.format,
				"selected file provenance or format lost after repeat reload");
		}
		std::printf("  [PASS] OMFU8/ELF32/HEX/raw cold boot through the model resource loader\n");
		std::printf("  [PASS] synthetic OMFU8/ELF32/HEX/raw hot reload, label/entry metadata, preserved failed publication, and JIT/reference state\n");
	}

	void RunSyntheticUnitTests() {
		// 1. Raw binary must NOT be detected as .abs
		std::vector<uint8_t> raw_bin(0x100, 0xFF);
		raw_bin[0] = 0x00;
		raw_bin[1] = 0xF0;
		raw_bin[2] = 0x08;
		raw_bin[3] = 0x00;
		Require(!IsAbsImage(raw_bin), "raw .bin falsely detected as ABS");

		// 2. Synthetic OMFU8 with seg0, seg1, CWII seg7, NVDATA seg0 (ignored), PUBDEF, COMDEF, DBGDEF, SEGDEF fallback
		std::vector<uint8_t> omf;
		AppendOmfRecord(omf, 0x02, MakeOmfModHdr("synth", "ML621748"));
		AppendOmfRecord(omf, 0x06, MakeOmfContent(0, 0x0000, 0, 0x00, {0xFE, 0xEF, 0x10, 0x00}));
		AppendOmfRecord(omf, 0x06, MakeOmfContent(1, 0x0004, 0, 0x05, {0xDE, 0xAD, 0xBE, 0xEF}));
		AppendOmfRecord(omf, 0x06, MakeOmfContent(7, 0x0010, 0, 0x00, {0xAA, 0xBB}));
		AppendOmfRecord(omf, 0x06, MakeOmfContent(0, 0x0020, 0, 0x03, {0x11, 0x22})); // seg0 NVDATA -> not ROM
		AppendOmfRecord(omf, 0x0E, MakeOmfSegDef(0, 0x00, 2, 0, 0x0040, "$$static_only$mod"));
		AppendOmfRecord(omf, 0x16, MakeOmfPubEntry(0, 0x00, 2, 0, 0x0010, "_entry"));
		AppendOmfRecord(omf, 0x16, MakeOmfPubEntry(0, 0x07, 1, 0, 0x1234, "EQU_CONST")); // NUMBER -> skipped
		AppendOmfRecord(omf, 0x17, MakeOmfComEntry(0, 0x01, 2, 0, 0xD100, 4, "_g_bss"));
		AppendOmfRecord(omf, 0x12, MakeOmfDbgLocal(0, 0x00, 2, 0, 0x0024, "local_lbl"));
		AppendOmfRecord(omf, 0x04, {5, 's', 'y', 'n', 't', 'h'});

		Require(IsAbsImage(omf), "synthetic OMFU8 not detected");

		AbsImage img{};
		std::string err;
		Require(ParseAbsImage(omf, img, err, HW_CLASSWIZ_II, true), "synthetic OMFU8 parse failed: " + err);
		Require(img.format == AbsFormat::OmfU8, "expected OmfU8 format");
		Require(img.target_name == "ML621748", "expected ML621748 target");
		Require(img.rom.size() == 0x60000, "expected CWII 0x60000 ROM size");
		Require(img.rom[0] == 0xFE && img.rom[1] == 0xEF && img.rom[2] == 0x10 && img.rom[3] == 0x00, "seg0 vectors mismatch");
		Require(img.rom[0x10004] == 0xDE && img.rom[0x10007] == 0xEF, "seg1 table mismatch");
		Require(img.rom[0x5E010] == 0xAA && img.rom[0x5E011] == 0xBB, "CWII seg7 -> 0x5E000 remap mismatch");
		Require(img.rom[0x0020] == 0xFF && img.rom[0x0021] == 0xFF, "seg0 NVDATA should not land in program ROM");

		const auto* s_entry = FindSymbol(img.symbols, "_entry");
		const auto* s_bss = FindSymbol(img.symbols, "_g_bss");
		const auto* s_local = FindSymbol(img.symbols, "local_lbl");
		const auto* s_static = FindSymbol(img.symbols, "_static_only");
		Require(s_entry && s_entry->address == 0x10 && s_entry->space == AbsSymbolSpace::Code && !s_entry->is_local, "_entry symbol mismatch");
		Require(s_bss && s_bss->address == 0xD100 && s_bss->space == AbsSymbolSpace::Data && s_bss->size == 4, "_g_bss symbol mismatch");
		Require(s_local && s_local->address == 0x24 && s_local->space == AbsSymbolSpace::Code && s_local->is_local, "local_lbl symbol mismatch");
		Require(s_static && s_static->address == 0x40 && s_static->space == AbsSymbolSpace::Code && s_static->is_local, "_static_only fallback mismatch");
		Require(FindSymbol(img.symbols, "EQU_CONST") == nullptr, "NUMBER symbol should be skipped");

		// 3. Negative OMFU8 tests
		auto bad_chk = omf;
		bad_chk[bad_chk.size() - 1] ^= 0x01;
		Require(!ParseAbsImage(bad_chk, img, err), "bad OMFU8 checksum should fail");

		auto truncated = std::vector<uint8_t>(omf.begin(), omf.end() - 3);
		Require(!ParseAbsImage(truncated, img, err), "truncated OMFU8 should fail");

		std::vector<uint8_t> reloc_omf;
		AppendOmfRecord(reloc_omf, 0x02, MakeOmfModHdr("rel", "STANDARD"));
		AppendOmfRecord(reloc_omf, 0x04, {3, 'r', 'e', 'l'});
		Require(!ParseAbsImage(reloc_omf, img, err), "STANDARD relocatable OMFU8 should fail");

		std::vector<uint8_t> fixup_omf;
		AppendOmfRecord(fixup_omf, 0x02, MakeOmfModHdr("fx", "ML621748"));
		std::vector<uint8_t> fix_payload(16, 0);
		fix_payload[6] = 1; // unresolved fixup
		AppendOmfRecord(fixup_omf, 0x08, fix_payload);
		AppendOmfRecord(fixup_omf, 0x04, {2, 'f', 'x'});
		Require(!ParseAbsImage(fixup_omf, img, err), "unresolved 0x08 fixup should fail");

		// 4. Negative ELF32 test (ET_REL)
		std::vector<uint8_t> rel_elf(52, 0);
		rel_elf[0] = 0x7F; rel_elf[1] = 'E'; rel_elf[2] = 'L'; rel_elf[3] = 'F';
		rel_elf[4] = 1; rel_elf[5] = 1; rel_elf[6] = 1;
		rel_elf[16] = 1; // ET_REL
		rel_elf[18] = 0x04; rel_elf[19] = 0x01; // 0x104 (EM_U16_U8CORE)
		Require(IsAbsImage(rel_elf), "ELF32 magic should be detected");
		Require(!ParseAbsImage(rel_elf, img, err), "ELF ET_REL should be rejected");


		for (const auto hardware : {HW_EPS6800, HW_EPS6009, HW_EPS9500, HW_EPS6800_W192, HW_TI_MULTI_VIEW}) {
			const auto raw = DecodeRomImage(raw_bin, hardware, true, "raw.bin", err);
			Require(raw && raw->format == AbsFormat::Raw && raw->rom == raw_bin, "standalone raw decode changed");
			Require(!DecodeRomImage(omf, hardware, true, "test.abs", err), "standalone accepted OMFU8");
			Require(!DecodeRomImage(LiveElf(7), hardware, true, "test.elf", err), "standalone accepted LAPIS ELF");
			Require(!DecodeRomImage(LiveHex(7), hardware, true, "test.hex", err), "standalone accepted nX HEX");
		}

		std::printf("  [PASS] synthetic OMFU8/ELF32 & negative tests\n");
	}

	uint16_t ReadRam16(MMU& mmu, uint32_t addr) {
		return static_cast<uint16_t>(mmu.ReadData(addr, false)) |
			(static_cast<uint16_t>(mmu.ReadData(addr + 1, false)) << 8);
	}
} // namespace

int CheckAbsSupport(const std::vector<std::string>& args) {
	if (args.empty())
		throw std::runtime_error("abs-check expects <u8-model-dir> [--omf <file.abs>] [--omf-nodbg <file.abs>] [--srec <file.srec>] [--elf <file.abs>]");

	const std::string model_dir = args[0];
	std::string omf_path;
	std::string omf_nodbg_path;
	std::string srec_path;
	std::string elf_path;
	for (size_t i = 1; i < args.size(); ++i) {
		auto next = [&]() -> std::string {
			if (i + 1 >= args.size())
				throw std::runtime_error("missing value for " + args[i]);
			return args[++i];
		};
		if (args[i] == "--omf") omf_path = next();
		else if (args[i] == "--omf-nodbg") omf_nodbg_path = next();
		else if (args[i] == "--srec") srec_path = next();
		else if (args[i] == "--elf") elf_path = next();
		else throw std::runtime_error("unknown abs-check option: " + args[i]);
	}

	std::printf("[abs-check] Running unit & integration checks...\n");
	RunSyntheticUnitTests();
	RunSyntheticLiveTests(model_dir);

	// Official OMFU8 .abs verification
	if (!omf_path.empty()) {
		const auto bytes = ReadFileBytes(omf_path);
		Require(IsAbsImage(bytes), "official OMFU8 .abs not detected");
		AbsImage img{};
		std::string err;
		Require(ParseAbsImage(bytes, img, err), "official OMFU8 parse failed: " + err);
		Require(img.format == AbsFormat::OmfU8, "official OMFU8 wrong format");
		Require(img.target_name == "ML621748", "official OMFU8 target mismatch: " + img.target_name);

		if (!srec_path.empty()) {
			const auto srec = ParseSrec(srec_path);
			Require(!srec.empty(), "parsed empty SREC");
			for (const auto& [addr, expected] : srec) {
				Require(addr < img.rom.size(), "OMFU8 ROM missing SREC addr");
				if (img.rom[addr] != expected) {
					char buf[128];
					std::snprintf(buf, sizeof(buf), "OMFU8 byte mismatch at 0x%05X: got 0x%02X expected 0x%02X",
						addr, img.rom[addr], expected);
					throw std::runtime_error(buf);
				}
			}
			std::printf("  [PASS] official OMFU8 ROM matches SREC (%zu bytes verified)\n", srec.size());
		}

		const auto* s_start = FindSymbol(img.symbols, "$$start_up");
		const auto* s_main = FindSymbol(img.symbols, "_main");
		const auto* s_far = FindSymbol(img.symbols, "far_helper_seg1");
		const auto* s_tab = FindSymbol(img.symbols, "asm_table_seg1");
		const auto* s_cnt = FindSymbol(img.symbols, "_g_counter");
		const auto* s_bss = FindSymbol(img.symbols, "_g_bss_val");
		const auto* s_static = FindSymbol(img.symbols, "_helper_static");
		const auto* s_loop = FindSymbol(img.symbols, "startup_loop");
		Require(s_start && s_start->address == 0x00008 && s_start->space == AbsSymbolSpace::Code, "$$start_up missing");
		Require(s_main && s_main->address == 0x00024 && s_main->space == AbsSymbolSpace::Code, "_main missing");
		Require(s_far && s_far->address == 0x10000 && s_far->space == AbsSymbolSpace::Code, "far_helper_seg1 missing");
		Require(s_tab && s_tab->address == 0x10004 && s_tab->space == AbsSymbolSpace::Table, "asm_table_seg1 missing");
		Require(s_cnt && s_cnt->address == 0x0EFFC && s_cnt->space == AbsSymbolSpace::Data, "_g_counter missing");
		Require(s_bss && s_bss->address == 0x0EFFE && s_bss->space == AbsSymbolSpace::Data, "_g_bss_val missing");
		Require(s_static && s_static->address == 0x00014 && s_static->space == AbsSymbolSpace::Code && s_static->is_local, "_helper_static local missing");
		Require(s_loop && s_loop->space == AbsSymbolSpace::Code && s_loop->is_local, "startup_loop local missing");
		std::printf("  [PASS] official OMFU8 symbols verified (%zu symbols)\n", img.symbols.size());
	}

	if (!omf_nodbg_path.empty()) {
		const auto bytes = ReadFileBytes(omf_nodbg_path);
		AbsImage img{};
		std::string err;
		Require(ParseAbsImage(bytes, img, err), "official OMFU8 (no /D) parse failed: " + err);
		const auto* s_static = FindSymbol(img.symbols, "_helper_static");
		Require(s_static && s_static->address == 0x00014 && s_static->space == AbsSymbolSpace::Code, "SEGDEF fallback _helper_static missing");
		std::printf("  [PASS] official OMFU8 without /D recovers static C function (%zu symbols)\n", img.symbols.size());
	}

	// Official ELF32 Harvard .abs verification
	if (!elf_path.empty()) {
		const auto bytes = ReadFileBytes(elf_path);
		Require(IsAbsImage(bytes), "official ELF32 .abs not detected");
		AbsImage img{};
		std::string err;
		Require(ParseAbsImage(bytes, img, err, HW_CLASSWIZ_II, true), "official ELF32 parse failed: " + err);
		Require(img.format == AbsFormat::Elf32, "official ELF32 wrong format");
		Require(img.target_name == "U16_U8CORE", "official ELF32 target mismatch: " + img.target_name);
		Require(img.has_entry && img.entry_address == 0x100, "official ELF32 entry mismatch");
		// Vectors: SP = 0xEFFE, Reset PC = 0x0100
		Require(img.rom[0] == 0xFE && img.rom[1] == 0xEF && img.rom[2] == 0x00 && img.rom[3] == 0x01, "ELF32 vectors mismatch");
		// .data LMA at 0x19E: g_counter=0x1234, s_local_var=0x0055
		Require(img.rom[0x19E] == 0x34 && img.rom[0x19F] == 0x12 && img.rom[0x1A0] == 0x55 && img.rom[0x1A1] == 0x00, "ELF32 .data LMA mismatch");
		// .seg1_text at 0x10000 is non-0xFF
		Require(img.rom[0x10000] != 0xFF || img.rom[0x10001] != 0xFF, "ELF32 seg1_text not loaded");

		const auto* s_start = FindSymbol(img.symbols, "_start");
		const auto* s_main = FindSymbol(img.symbols, "main_entry");
		const auto* s_far = FindSymbol(img.symbols, "far_seg1_func");
		const auto* s_helper = FindSymbol(img.symbols, "helper_static");
		const auto* s_ro = FindSymbol(img.symbols, "g_ro_table");
		const auto* s_cnt = FindSymbol(img.symbols, "g_counter");
		const auto* s_loc = FindSymbol(img.symbols, "s_local_var");
		const auto* s_res = FindSymbol(img.symbols, "g_bss_result");
		Require(s_start && s_start->address == 0x00100 && s_start->space == AbsSymbolSpace::Code, "ELF _start mismatch");
		Require(s_main && s_main->space == AbsSymbolSpace::Code, "ELF main_entry missing");
		Require(s_far && s_far->address == 0x10000 && s_far->space == AbsSymbolSpace::Code, "ELF far_seg1_func mismatch");
		Require(s_helper && s_helper->space == AbsSymbolSpace::Code && s_helper->is_local, "ELF helper_static mismatch");
		Require(s_ro && s_ro->space == AbsSymbolSpace::Table, "ELF g_ro_table mismatch");
		Require(s_cnt && s_cnt->address == 0x0D000 && s_cnt->space == AbsSymbolSpace::Data, "ELF g_counter mismatch");
		Require(s_loc && s_loc->address == 0x0D002 && s_loc->space == AbsSymbolSpace::Data && s_loc->is_local, "ELF s_local_var mismatch");
		Require(s_res && s_res->address == 0x0D004 && s_res->space == AbsSymbolSpace::Data, "ELF g_bss_result mismatch");
		Require(FindSymbol(img.symbols, "CONST_SHOULD_BE_SKIPPED") == nullptr, "ELF SHN_ABS symbol leaked");
		std::printf("  [PASS] official ELF32 Harvard ROM & symbols verified (%zu symbols)\n", img.symbols.size());
	}

	// End-to-end Emulator execution & hot-reload verification
	if (!elf_path.empty() || !omf_path.empty()) {
		ModelInfo model{};
		std::string error;
		Require(LoadModelInfoFromFolder(model_dir, model, nullptr, &error), "cannot load model: " + error);
		const std::string orig_rom_path = model.rom_path;
		if (!elf_path.empty())
			model.rom_path = elf_path;
		else
			model.rom_path = omf_path;

		util::Random::seed(0x41425331);
		Emulator emu(model, false, true, model_dir);
		Chipset& chip = emu.chipset;
		const uint8_t* orig_rom_ptr = chip.rom_data.data();
		int rom_changed_events = 0;
		chip.on_rom_changed = [&]() { ++rom_changed_events; };

		if (!elf_path.empty()) {
			Require(chip.rom_format == AbsFormat::Elf32, "Emulator did not load ELF32 .abs");
			const auto labels = BuildCodeLabelsFromAbs(chip.abs_symbols);
			Require(lookup_symbol(0x10000, labels) == "far_seg1_func", "lookup_symbol(0x10000) failed");
			Require(lookup_symbol(0x00100, labels) == "_start", "lookup_symbol(0x100) failed");

			// Step enough ticks for startup + far_seg1_func + helper_static + add_global + halt loop.
			for (int i = 0; i < 4000; ++i)
				chip.Tick();
			const uint16_t counter = ReadRam16(chip.mmu, 0xD000);
			const uint16_t result = ReadRam16(chip.mmu, 0xD004);
			// Expected: far_seg1_func(10, 20)=37, helper_static(37)=37+0x2222+0x55=0x229C,
			// g_counter = 0x1234 + 0x229C + 3 = 0x34D3, g_bss_result = 0x34D3.
			if (counter != 0x34D3 || result != 0x34D3) {
				char buf[128];
				std::snprintf(buf, sizeof(buf), "ELF32 execution result mismatch: g_counter=0x%04X g_bss_result=0x%04X (expected 0x34D3)", counter, result);
				throw std::runtime_error(buf);
			}
			std::printf("  [PASS] live Emulator executed ELF32 .abs (g_counter=0x%04X, g_bss_result=0x%04X)\n", counter, result);
		}

		if (!omf_path.empty()) {
			std::string reload_err;
			Require(chip.ReloadRomFromFile(omf_path, reload_err), "ReloadRomFromFile(OMFU8) failed: " + reload_err);
			Require(chip.rom_data.data() == orig_rom_ptr, "rom_data buffer reallocated during ReloadRom (would invalidate MMU pointers)");
			Require(rom_changed_events == 1, "on_rom_changed did not fire on ReloadRomFromFile");
			Require(chip.rom_format == AbsFormat::OmfU8, "rom_format not updated to OmfU8 after reload");
			const auto labels = BuildCodeLabelsFromAbs(chip.abs_symbols);
			Require(lookup_symbol(0x10000, labels) == "far_helper_seg1", "lookup_symbol after reload failed");
			Require(lookup_symbol(0x00024, labels) == "_main", "lookup_symbol(_main) after reload failed");

			// Clear target RAM before stepping OMFU8 firmware (startup writes _g_counter at 0xEFFC, _g_bss_val at 0xEFFE).
			chip.mmu.WriteData(0xEFFC, 0x34, false);
			chip.mmu.WriteData(0xEFFD, 0x12, false);
			chip.mmu.WriteData(0xEFFE, 0x00, false);
			chip.mmu.WriteData(0xEFFF, 0x00, false);
			for (int i = 0; i < 4000; ++i)
				chip.Tick();
			// Verify CPU actually reached the halt loop at 0x0030 and updated _g_bss_val at 0xEFFE
			const uint32_t final_pc = (static_cast<uint32_t>(chip.cpu.reg_csr.raw) << 16) | chip.cpu.reg_pc.raw;
			const uint16_t bss_val = ReadRam16(chip.mmu, 0xEFFE);
			Require(final_pc == 0x00030, "OMFU8 firmware did not reach expected halt loop at 0x00030");
			Require(bss_val != 0x0000, "OMFU8 firmware did not write _g_bss_val");
			std::printf("  [PASS] hot-reloaded & executed OMFU8 .abs (PC=0x%05X, _g_bss_val=0x%04X, rom_data ptr preserved)\n", final_pc, bss_val);
		}

		// Verify malformed .abs reload leaves active state untouched
		std::string bad_err;
		const AbsFormat saved_fmt = chip.rom_format;
		const size_t saved_syms = chip.abs_symbols.size();
		std::vector<uint8_t> corrupt_abs = {0x7F, 'E', 'L', 'F', 1, 1, 1, 0};
		corrupt_abs.resize(52, 0);
		corrupt_abs[16] = 1; // ET_REL
		Require(!chip.ReloadRomFromBytes(corrupt_abs, bad_err, "bad.abs"), "corrupt .abs reload should fail");
		Require(chip.rom_format == saved_fmt && chip.abs_symbols.size() == saved_syms, "failed reload mutated active state");

		// Verify switching back to original raw .bin clears abs_symbols cleanly
		std::string bin_err;
		const auto orig_rom_file = std::filesystem::path(model_dir) / orig_rom_path;
		if (std::filesystem::exists(orig_rom_file)) {
			Require(chip.ReloadRomFromFile(orig_rom_file, bin_err), "reload back to raw .bin failed: " + bin_err);
			Require(chip.rom_data.data() == orig_rom_ptr, "rom_data reallocated when reloading raw .bin");
			Require(chip.rom_format == AbsFormat::Unknown && chip.abs_symbols.empty(), "raw .bin reload should clear abs_symbols");
			std::printf("  [PASS] reload back to raw .bin clears ABS metadata cleanly\n");
		}
	}

	std::printf("[abs-check] ALL CHECKS PASSED\n");
	return 0;
}
