#include "AbsLoader.h"
#include "ModelInfo.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string_view>
#include <tuple>

namespace casioemu {
	namespace {
		constexpr size_t kMaxAbsRomSize = 0x1000000u; // 16 MiB (24-bit U8/U16 space)
		constexpr uint32_t kElfDataSpaceBase = 0x80000000u;

		constexpr uint8_t kOmfModHdr = 0x02;
		constexpr uint8_t kOmfModEnd = 0x04;
		constexpr uint8_t kOmfContent = 0x06;
		constexpr uint8_t kOmfFixup = 0x08;
		constexpr uint8_t kOmfSegDef = 0x0E;
		constexpr uint8_t kOmfDbgDef = 0x12;
		constexpr uint8_t kOmfPubDef = 0x16;
		constexpr uint8_t kOmfComDef = 0x17;
		constexpr uint8_t kOmfFamilyNxU8 = 0x04;

		constexpr uint16_t kElfTypeExec = 2;
		constexpr uint16_t kElfTypeRel = 1;
		constexpr uint16_t kElfMachineLapisU16 = 0x104u; // 260 (EM_U16_U8CORE)

		constexpr uint32_t kElfPtLoad = 1;
		constexpr uint32_t kElfShtProgbits = 1;
		constexpr uint32_t kElfShtSymtab = 2;
		constexpr uint32_t kElfShtStrtab = 3;
		constexpr uint32_t kElfShtDynsym = 11;

		constexpr uint32_t kElfShfWrite = 0x1;
		constexpr uint32_t kElfShfAlloc = 0x2;
		constexpr uint32_t kElfShfExecInstr = 0x4;

		constexpr uint16_t kElfShnUndef = 0;
		constexpr uint16_t kElfShnAbs = 0xFFF1;
		constexpr uint16_t kElfShnCommon = 0xFFF2;
		constexpr uint16_t kElfShnLoReserve = 0xFF00;

		constexpr uint8_t kElfStbLocal = 0;
		constexpr uint8_t kElfSttFunc = 2;
		constexpr uint8_t kElfSttSection = 3;
		constexpr uint8_t kElfSttFile = 4;

		inline uint16_t ReadU16LE(std::span<const uint8_t> b, size_t off) {
			return static_cast<uint16_t>(b[off]) | (static_cast<uint16_t>(b[off + 1]) << 8);
		}

		inline uint32_t ReadU32LE(std::span<const uint8_t> b, size_t off) {
			return static_cast<uint32_t>(b[off]) |
				(static_cast<uint32_t>(b[off + 1]) << 8) |
				(static_cast<uint32_t>(b[off + 2]) << 16) |
				(static_cast<uint32_t>(b[off + 3]) << 24);
		}

		bool VerifyOmfChecksum(std::span<const uint8_t> rec) {
			uint8_t sum = 0;
			for (uint8_t byte : rec)
				sum = static_cast<uint8_t>(sum + byte);
			return sum == 0;
		}

		bool MapOmfSegType(uint8_t raw_type, AbsSymbolSpace& space) {
			switch (raw_type & 0x7Fu) {
			case 0: space = AbsSymbolSpace::Code; return true;
			case 1: space = AbsSymbolSpace::Data; return true;
			case 2: space = AbsSymbolSpace::Bit; return true;
			case 3: space = AbsSymbolSpace::NvData; return true;
			case 4: space = AbsSymbolSpace::NvBit; return true;
			case 5: space = AbsSymbolSpace::Table; return true;
			case 6: space = AbsSymbolSpace::TableBit; return true;
			default: return false; // 7 = NUMBER (EQU constant), 8 = NO
			}
		}

		bool MapRomAddress(uint32_t linear_addr, uint16_t hardware_id, bool real_hardware, size_t& out_offset) {
			if (hardware_id == HW_CLASSWIZ_II || (hardware_id == HW_TI_MATH_PRINT && real_hardware)) {
				// CWII maps segment 7 [0x70000..0x71FFF] onto rom_data[0x5E000..0x5FFFF].
				if (linear_addr >= 0x70000u && linear_addr < 0x72000u) {
					out_offset = 0x5E000u + (linear_addr - 0x70000u);
					return true;
				}
			}
			if (linear_addr >= kMaxAbsRomSize)
				return false;
			out_offset = linear_addr;
			return true;
		}

		bool WriteRomBytes(std::vector<uint8_t>& rom,
			uint32_t base_addr,
			std::span<const uint8_t> data,
			uint16_t hardware_id,
			bool real_hardware,
			std::string& error) {
			for (size_t i = 0; i < data.size(); ++i) {
				if (base_addr > kMaxAbsRomSize || i > kMaxAbsRomSize - base_addr) {
					error = "ABS ROM address exceeds 24-bit nX-U8/U16 address space";
					return false;
				}
				size_t mapped = 0;
				if (!MapRomAddress(base_addr + static_cast<uint32_t>(i), hardware_id, real_hardware, mapped)) {
					error = "ABS ROM address out of range";
					return false;
				}
				if (mapped >= rom.size()) {
					if (mapped >= kMaxAbsRomSize) {
						error = "ABS ROM image exceeds maximum size";
						return false;
					}
					rom.resize(mapped + 1, 0xFF);
				}
				rom[mapped] = data[i];
			}
			return true;
		}

		bool IsElf32LEMagic(std::span<const uint8_t> bytes) {
			return bytes.size() >= 52 &&
				bytes[0] == 0x7Fu && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F' &&
				bytes[4] == 1u && // ELFCLASS32
				bytes[5] == 1u;   // ELFDATA2LSB
		}

		inline uint32_t CombineOmfAddress(uint8_t seg, uint32_t offset) {
			return seg == 0 ? offset : ((static_cast<uint32_t>(seg) << 16) | (offset & 0xFFFFu));
		}

		bool ProbeOmfU8Header(std::span<const uint8_t> bytes, std::string* target_out = nullptr) {
			if (bytes.size() < 10 || bytes[0] != kOmfModHdr)
				return false;
			const uint16_t rec_len = ReadU16LE(bytes, 1);
			if (rec_len < 6 || 3u + rec_len > bytes.size())
				return false;
			if (!VerifyOmfChecksum(bytes.subspan(0, 3u + rec_len)))
				return false;

			const auto payload = bytes.subspan(3, rec_len - 1u);
			const size_t mod_len = payload[0];
			const size_t p = 1u + mod_len;
			if (p + 3u > payload.size())
				return false;
			if (payload[p] != kOmfFamilyNxU8)
				return false;
			const size_t target_len = payload[p + 2u];
			const size_t q = p + 3u + target_len;
			if (q + 3u > payload.size())
				return false;
			const uint8_t creator = payload[q];
			const uint8_t ver = payload[q + 1u];
			const uint8_t subver = payload[q + 2u];
			if (creator < 1u || creator > 4u || ver > 99u || subver > 99u)
				return false;

			if (target_out)
				target_out->assign(reinterpret_cast<const char*>(payload.data() + p + 3u), target_len);
			return true;
		}

		bool IsMappingSymbol(std::string_view name) {
			if (name.size() < 2 || name[0] != '$')
				return false;
			const char c = name[1];
			if (c != 'a' && c != 'd' && c != 't' && c != 'x')
				return false;
			return name.size() == 2 || name[2] == '.';
		}

		void DeduplicateAndSortSymbols(std::vector<AbsSymbol>& symbols) {
			std::sort(symbols.begin(), symbols.end(), [](const AbsSymbol& a, const AbsSymbol& b) {
				if (a.space != b.space) return static_cast<int>(a.space) < static_cast<int>(b.space);
				if (a.address != b.address) return a.address < b.address;
				if (a.is_local != b.is_local) return !a.is_local && b.is_local;
				if (a.name != b.name) return a.name < b.name;
				return a.size > b.size;
			});

			std::vector<AbsSymbol> unique;
			unique.reserve(symbols.size());
			std::set<std::tuple<int, uint32_t, std::string>> seen;
			for (auto& sym : symbols) {
				auto key = std::make_tuple(static_cast<int>(sym.space), sym.address, sym.name);
				if (seen.insert(std::move(key)).second)
					unique.push_back(std::move(sym));
			}
			symbols = std::move(unique);
		}

		bool ParseOmfU8(std::span<const uint8_t> bytes,
			AbsImage& out,
			std::string& error,
			uint16_t hardware_id,
			bool real_hardware) {
			std::string target_name;
			if (!ProbeOmfU8Header(bytes, &target_name)) {
				error = "Invalid OMFU8 .abs header";
				return false;
			}
			if (target_name == "STANDARD") {
				error = "OMFU8 file is a relocatable object (target STANDARD), not an absolute .abs";
				return false;
			}

			out = AbsImage{};
			out.format = AbsFormat::OmfU8;
			out.target_name = std::move(target_name);
			const size_t min_rom = ExpectedHardwareRomSize(hardware_id);
			if (min_rom > 0)
				out.rom.assign(min_rom, 0xFF);

			std::vector<std::pair<uint32_t, std::string>> segdef_fallback_funcs;
			bool saw_modend = false, loaded_rom = false;
			size_t pos = 0;

			while (pos < bytes.size()) {
				if (pos + 3u > bytes.size()) {
					error = "Truncated OMFU8 record header";
					return false;
				}
				const uint8_t rec_type = bytes[pos];
				const uint16_t rec_len = ReadU16LE(bytes, pos + 1u);
				if (rec_len < 1u || pos + 3u + rec_len > bytes.size()) {
					error = "Truncated OMFU8 record payload";
					return false;
				}
				const auto full_rec = bytes.subspan(pos, 3u + rec_len);
				if (!VerifyOmfChecksum(full_rec)) {
					error = "OMFU8 record checksum mismatch";
					return false;
				}
				const auto p = bytes.subspan(pos + 3u, rec_len - 1u);
				pos += 3u + rec_len;

				switch (rec_type) {
				case kOmfModEnd:
					saw_modend = true;
					pos = bytes.size(); // stop cleanly at MODEND
					break;

				case kOmfFixup: {
					// OHU8.EXE (0x401C30): 16-byte entries, entry[6] must equal 4 in absolute files.
					for (size_t o = 0; o + 16u <= p.size(); o += 16u) {
						if (p[o + 6u] != 4u) {
							error = "OMFU8 file contains unresolved fixups (relocatable .obj, not .abs)";
							return false;
						}
					}
					break;
				}

				case kOmfContent: {
					if (p.size() < 8u) {
						error = "Malformed OMFU8 content record (0x06)";
						return false;
					}
					const uint8_t seg = p[0];
					const uint32_t offset = ReadU32LE(p, 1u);
					const uint16_t seg_id = ReadU16LE(p, 5u);
					const uint8_t seg_type = p[7] & 0x7Fu;
					if (seg_id != 0) {
						error = "OMFU8 content record is relocatable (non-zero segment id)";
						return false;
					}
					const auto data = p.subspan(8u);
					if (offset > 0xFFFFu || data.size() > 0x10000u - offset) {
						error = "OMFU8 content record exceeds 64 KiB segment bounds";
						return false;
					}
					// CODE (0), TABLE (5), and non-seg0 NVDATA (3) belong in program ROM.
					// Seg-0 NVDATA is separate data-flash (matching OHU8.EXE 0x40253D).
					const bool is_rom = (seg_type == 0u) || (seg_type == 5u) || (seg_type == 3u && seg != 0u);
					if (is_rom && !data.empty()) {
						loaded_rom = true;
						const uint32_t linear = (static_cast<uint32_t>(seg) << 16) | offset;
						if (!WriteRomBytes(out.rom, linear, data, hardware_id, real_hardware, error))
							return false;
					}
					break;
				}

				case kOmfSegDef: {
					// 25-byte fixed header + 1-byte name_len + name (OHU8.EXE 0x4025AF).
					size_t o = 0;
					while (o < p.size()) {
						if (o + 26u > p.size()) {
							error = "Malformed OMFU8 SEGDEF record (0x0E)";
							return false;
						}
						const uint16_t seg_id = ReadU16LE(p, o);
						if (seg_id != 0) {
							error = "OMFU8 SEGDEF record is relocatable (non-zero segment id)";
							return false;
						}
						const uint8_t seg_type = p[o + 3u] & 0x7Fu;
						const uint8_t addr_mode = p[o + 6u];
						const uint8_t seg = (addr_mode == 1u || addr_mode == 3u) ? 0u : p[o + 7u];
						const uint32_t offset = ReadU32LE(p, o + 8u);
						const size_t name_len = p[o + 25u];
						if (o + 26u + name_len > p.size()) {
							error = "Truncated OMFU8 SEGDEF name";
							return false;
						}
						// CCU8 emits per-function CODE segments named "$$<func>$<module>".
						// Keep them as low-priority fallback names for static C functions when
						// the file was linked without assembly debug symbols (/D).
						if (seg_type == 0u && addr_mode != 0u && name_len > 3u) {
							std::string_view seg_name(reinterpret_cast<const char*>(p.data() + o + 26u), name_len);
							if (seg_name.starts_with("$$")) {
								const size_t sep = seg_name.find('$', 2u);
								if (sep != std::string_view::npos && sep > 2u) {
									std::string_view fn = seg_name.substr(2u, sep - 2u);
									if (!fn.starts_with("TAB") && !fn.starts_with("NINIT")) {
										const uint32_t linear = CombineOmfAddress(seg, offset);
										segdef_fallback_funcs.emplace_back(linear, "_" + std::string(fn));
									}
								}
							}
						}
						o += 26u + name_len;
					}
					break;
				}

				case kOmfPubDef: {
					// 14-byte fixed header + name (OHU8.EXE 0x402600).
					size_t o = 0;
					while (o < p.size()) {
						if (o + 14u > p.size()) {
							error = "Malformed OMFU8 PUBDEF record (0x16)";
							return false;
						}
						const uint16_t seg_id = ReadU16LE(p, o);
						if (seg_id != 0) {
							error = "OMFU8 PUBDEF record is relocatable (non-zero segment id)";
							return false;
						}
						const uint8_t seg_type = p[o + 3u];
						const uint8_t addr_mode = p[o + 7u];
						const uint8_t seg = (addr_mode == 1u || addr_mode == 3u) ? 0u : p[o + 8u];
						const uint32_t offset = ReadU32LE(p, o + 9u);
						const size_t name_len = p[o + 13u];
						if (o + 14u + name_len > p.size()) {
							error = "Truncated OMFU8 PUBDEF symbol name";
							return false;
						}
						AbsSymbolSpace space{};
						if (addr_mode != 0u && name_len > 0u && MapOmfSegType(seg_type, space)) {
							const uint32_t linear = CombineOmfAddress(seg, offset);
							std::string name(reinterpret_cast<const char*>(p.data() + o + 14u), name_len);
							out.symbols.push_back(AbsSymbol{linear, std::move(name), space, false, 0});
						}
						o += 14u + name_len;
					}
					break;
				}

				case kOmfComDef: {
					// 17-byte fixed header + name (communal/BSS symbols).
					size_t o = 0;
					while (o < p.size()) {
						if (o + 17u > p.size()) {
							error = "Malformed OMFU8 COMDEF record (0x17)";
							return false;
						}
						const uint16_t seg_id = ReadU16LE(p, o);
						if (seg_id != 0) {
							error = "OMFU8 COMDEF record is relocatable (non-zero segment id)";
							return false;
						}
						const uint8_t seg_type = p[o + 3u];
						const uint8_t addr_mode = p[o + 6u];
						const uint8_t seg = (addr_mode == 1u || addr_mode == 3u) ? 0u : p[o + 7u];
						const uint32_t offset = ReadU32LE(p, o + 8u);
						const uint32_t size = ReadU32LE(p, o + 12u);
						const size_t name_len = p[o + 16u];
						if (o + 17u + name_len > p.size()) {
							error = "Truncated OMFU8 COMDEF symbol name";
							return false;
						}
						AbsSymbolSpace space{};
						if (addr_mode != 0u && name_len > 0u && MapOmfSegType(seg_type, space)) {
							const uint32_t linear = CombineOmfAddress(seg, offset);
							std::string name(reinterpret_cast<const char*>(p.data() + o + 17u), name_len);
							out.symbols.push_back(AbsSymbol{linear, std::move(name), space, false, size});
						}
						o += 17u + name_len;
					}
					break;
				}

				case kOmfDbgDef: {
					// Subtype 0 = local symbols, 1 = public symbols (OHU8.EXE 0x4019B0, 0x403080).
					if (p.size() >= 1u && (p[0] == 0u || p[0] == 1u)) {
						const bool is_local = (p[0] == 0u);
						size_t o = 1u;
						while (o < p.size()) {
							if (o + 13u > p.size()) {
								error = "Malformed OMFU8 DBGDEF record (0x12)";
								return false;
							}
							const uint16_t seg_id = ReadU16LE(p, o);
							if (seg_id != 0) {
								error = "OMFU8 DBGDEF record is relocatable (non-zero segment id)";
								return false;
							}
							const uint8_t seg_type = p[o + 2u];
							const uint8_t addr_mode = p[o + 6u];
							const uint8_t seg = (addr_mode == 1u || addr_mode == 3u) ? 0u : p[o + 7u];
							const uint32_t offset = ReadU32LE(p, o + 8u);
							const size_t name_len = p[o + 12u];
							if (o + 13u + name_len > p.size()) {
								error = "Truncated OMFU8 DBGDEF symbol name";
								return false;
							}
							AbsSymbolSpace space{};
							if (addr_mode != 0u && name_len > 0u && MapOmfSegType(seg_type, space)) {
								const uint32_t linear = CombineOmfAddress(seg, offset);
								std::string name(reinterpret_cast<const char*>(p.data() + o + 13u), name_len);
								out.symbols.push_back(AbsSymbol{linear, std::move(name), space, is_local, 0});
							}
							o += 13u + name_len;
						}
					}
					break;
				}

				default:
					// Other valid records (0x02, 0x10, 0x11, 0x13, 0x18, 0x20, 0x22, 0x80, ...).
					break;
				}
			}

			if (!saw_modend) {
				error = "OMFU8 .abs missing MODEND (0x04) record";
				return false;
			}

			if (!loaded_rom) {
				error = "OMFU8 image has no ROM content";
				return false;
			}

			// Add SEGDEF fallback static-function names only at Code addresses that
			// do not already have an explicit symbol from PUBDEF/DBGDEF.
			if (!segdef_fallback_funcs.empty()) {
				std::set<uint32_t> occupied_code_addrs;
				for (const auto& sym : out.symbols) {
					if (sym.space == AbsSymbolSpace::Code)
						occupied_code_addrs.insert(sym.address);
				}
				for (auto& [addr, name] : segdef_fallback_funcs) {
					if (occupied_code_addrs.insert(addr).second)
						out.symbols.push_back(AbsSymbol{addr, std::move(name), AbsSymbolSpace::Code, true, 0});
				}
			}

			DeduplicateAndSortSymbols(out.symbols);
			return true;
		}

		struct ElfPhdr {
			uint32_t type = 0;
			uint32_t offset = 0;
			uint32_t vaddr = 0;
			uint32_t paddr = 0;
			uint32_t filesz = 0;
			uint32_t memsz = 0;
			uint32_t flags = 0;
		};

		struct ElfShdr {
			uint32_t name = 0;
			uint32_t type = 0;
			uint32_t flags = 0;
			uint32_t addr = 0;
			uint32_t offset = 0;
			uint32_t size = 0;
			uint32_t link = 0;
			uint32_t info = 0;
			uint32_t entsize = 0;
		};

		bool ParseElf32(std::span<const uint8_t> bytes,
			AbsImage& out,
			std::string& error,
			uint16_t hardware_id,
			bool real_hardware) {
			if (!IsElf32LEMagic(bytes)) {
				error = "Invalid ELF32 little-endian header";
				return false;
			}

			const uint16_t e_type = ReadU16LE(bytes, 16);
			const uint16_t e_machine = ReadU16LE(bytes, 18);
			if (e_machine != kElfMachineLapisU16) {
				error = "Expected a LAPIS U16_U8CORE ELF executable";
				return false;
			}
			const uint32_t e_entry = ReadU32LE(bytes, 24);
			const uint32_t e_phoff = ReadU32LE(bytes, 28);
			const uint32_t e_shoff = ReadU32LE(bytes, 32);
			const uint16_t e_phentsize = ReadU16LE(bytes, 42);
			const uint16_t e_phnum = ReadU16LE(bytes, 44);
			const uint16_t e_shentsize = ReadU16LE(bytes, 46);
			const uint16_t e_shnum = ReadU16LE(bytes, 48);

			if (e_type == kElfTypeRel) {
				error = "ELF file is a relocatable object (ET_REL), not an executable .abs";
				return false;
			}
			if (e_type != kElfTypeExec) {
				error = "ELF .abs must be an executable (ET_EXEC)";
				return false;
			}

			std::vector<ElfPhdr> phdrs;
			if (e_phnum > 0) {
				if (e_phentsize < 32u) {
					error = "Invalid ELF32 program header entry size";
					return false;
				}
				const uint64_t end = static_cast<uint64_t>(e_phoff) + static_cast<uint64_t>(e_phentsize) * e_phnum;
				if (end > bytes.size()) {
					error = "ELF32 program header table extends past EOF";
					return false;
				}
				phdrs.reserve(e_phnum);
				for (uint16_t i = 0; i < e_phnum; ++i) {
					const size_t o = static_cast<size_t>(e_phoff) + static_cast<size_t>(i) * e_phentsize;
					ElfPhdr ph{};
					ph.type = ReadU32LE(bytes, o + 0);
					ph.offset = ReadU32LE(bytes, o + 4);
					ph.vaddr = ReadU32LE(bytes, o + 8);
					ph.paddr = ReadU32LE(bytes, o + 12);
					ph.filesz = ReadU32LE(bytes, o + 16);
					ph.memsz = ReadU32LE(bytes, o + 20);
					ph.flags = ReadU32LE(bytes, o + 24);
					phdrs.push_back(ph);
				}
			}

			std::vector<ElfShdr> shdrs;
			if (e_shnum > 0) {
				if (e_shentsize < 40u) {
					error = "Invalid ELF32 section header entry size";
					return false;
				}
				const uint64_t end = static_cast<uint64_t>(e_shoff) + static_cast<uint64_t>(e_shentsize) * e_shnum;
				if (end > bytes.size()) {
					error = "ELF32 section header table extends past EOF";
					return false;
				}
				shdrs.reserve(e_shnum);
				for (uint16_t i = 0; i < e_shnum; ++i) {
					const size_t o = static_cast<size_t>(e_shoff) + static_cast<size_t>(i) * e_shentsize;
					ElfShdr sh{};
					sh.name = ReadU32LE(bytes, o + 0);
					sh.type = ReadU32LE(bytes, o + 4);
					sh.flags = ReadU32LE(bytes, o + 8);
					sh.addr = ReadU32LE(bytes, o + 12);
					sh.offset = ReadU32LE(bytes, o + 16);
					sh.size = ReadU32LE(bytes, o + 20);
					sh.link = ReadU32LE(bytes, o + 24);
					sh.info = ReadU32LE(bytes, o + 28);
					sh.entsize = ReadU32LE(bytes, o + 36);
					shdrs.push_back(sh);
				}
			}

			out = AbsImage{};
			out.format = AbsFormat::Elf32;
			out.target_name = (e_machine == kElfMachineLapisU16)
				? "U16_U8CORE"
				: ("ELF32(" + std::to_string(e_machine) + ")");
			out.has_entry = true;
			out.entry_address = e_entry;

			const size_t min_rom = ExpectedHardwareRomSize(hardware_id);
			if (min_rom > 0)
				out.rom.assign(min_rom, 0xFF);

			bool loaded_any_section = false;
			if (!shdrs.empty()) {
				for (const auto& sh : shdrs) {
					if (sh.type != kElfShtProgbits || (sh.flags & kElfShfAlloc) == 0 || sh.size == 0)
						continue;
					if (static_cast<uint64_t>(sh.offset) + sh.size > bytes.size()) {
						error = "ELF32 section data extends past EOF";
						return false;
					}

					// Determine Load Memory Address (LMA) from the enclosing PT_LOAD segment,
					// so Harvard `.data > DMEM_00 AT > CMEM_00` lands at its ROM LMA.
					uint32_t lma = sh.addr;
					for (const auto& ph : phdrs) {
						if (ph.type != kElfPtLoad || ph.filesz == 0)
							continue;
						const uint64_t ph_end = static_cast<uint64_t>(ph.offset) + ph.filesz;
						const uint64_t sh_end = static_cast<uint64_t>(sh.offset) + sh.size;
						if (sh.offset >= ph.offset && sh_end <= ph_end) {
							lma = ph.paddr + (sh.offset - ph.offset);
							break;
						}
					}

					if (lma < kElfDataSpaceBase) {
						if (!WriteRomBytes(out.rom, lma, bytes.subspan(sh.offset, sh.size), hardware_id, real_hardware, error))
							return false;
						loaded_any_section = true;
					}
				}
			}

			// Fallback for stripped ELF images without section headers.
			if (!loaded_any_section && shdrs.empty()) {
				for (const auto& ph : phdrs) {
					if (ph.type != kElfPtLoad || ph.filesz == 0 || ph.paddr >= kElfDataSpaceBase)
						continue;
					if (static_cast<uint64_t>(ph.offset) + ph.filesz > bytes.size()) {
						error = "ELF32 PT_LOAD segment extends past EOF";
						return false;
					}
					if (!WriteRomBytes(out.rom, ph.paddr, bytes.subspan(ph.offset, ph.filesz), hardware_id, real_hardware, error))
						return false;
					loaded_any_section = true;
				}
			}

			if (!loaded_any_section) {
				error = "ELF image has no ROM content";
				return false;
			}

			// Extract symbols from SHT_SYMTAB (or fallback SHT_DYNSYM).
			const ElfShdr* sym_sh = nullptr;
			for (const auto& sh : shdrs) {
				if (sh.type == kElfShtSymtab) {
					sym_sh = &sh;
					break;
				}
			}
			if (!sym_sh) {
				for (const auto& sh : shdrs) {
					if (sh.type == kElfShtDynsym) {
						sym_sh = &sh;
						break;
					}
				}
			}

			if (sym_sh && sym_sh->size > 0 && sym_sh->entsize >= 16u &&
				sym_sh->link < shdrs.size() &&
				static_cast<uint64_t>(sym_sh->offset) + sym_sh->size <= bytes.size()) {
				const auto& str_sh = shdrs[sym_sh->link];
				if (str_sh.type == kElfShtStrtab &&
					static_cast<uint64_t>(str_sh.offset) + str_sh.size <= bytes.size()) {
					const auto strtab = bytes.subspan(str_sh.offset, str_sh.size);
					const size_t count = sym_sh->size / sym_sh->entsize;
					for (size_t i = 0; i < count; ++i) {
						const size_t o = static_cast<size_t>(sym_sh->offset) + i * sym_sh->entsize;
						const uint32_t st_name = ReadU32LE(bytes, o + 0);
						const uint32_t st_value = ReadU32LE(bytes, o + 4);
						const uint32_t st_size = ReadU32LE(bytes, o + 8);
						const uint8_t st_info = bytes[o + 12];
						const uint16_t st_shndx = ReadU16LE(bytes, o + 14);

						const uint8_t type = st_info & 0x0Fu;
						const uint8_t bind = st_info >> 4;
						if (st_name == 0 || st_name >= strtab.size())
							continue;
						if (st_shndx == kElfShnUndef || st_shndx == kElfShnAbs ||
							st_shndx == kElfShnCommon || st_shndx >= kElfShnLoReserve)
							continue;
						if (type == kElfSttSection || type == kElfSttFile)
							continue;

						const char* raw_name = reinterpret_cast<const char*>(strtab.data() + st_name);
						const size_t max_len = strtab.size() - st_name;
						const size_t name_len = ::strnlen(raw_name, max_len);
						if (name_len == 0)
							continue;
						std::string_view sv(raw_name, name_len);
						if (IsMappingSymbol(sv))
							continue;

						AbsSymbolSpace space = AbsSymbolSpace::Table;
						const ElfShdr* target_sec = (st_shndx < shdrs.size()) ? &shdrs[st_shndx] : nullptr;
						if (st_value >= kElfDataSpaceBase) {
							space = AbsSymbolSpace::Data;
						}
						else if (target_sec && (target_sec->flags & kElfShfExecInstr) != 0) {
							space = AbsSymbolSpace::Code;
						}
						else if (target_sec && (target_sec->flags & kElfShfWrite) != 0) {
							space = AbsSymbolSpace::Data;
						}
						else if (type == kElfSttFunc) {
							space = AbsSymbolSpace::Code;
						}
						else {
							space = AbsSymbolSpace::Table;
						}

						const uint32_t addr = st_value & 0x00FFFFFFu;
						out.symbols.push_back(AbsSymbol{
							addr,
							std::string(sv),
							space,
							bind == kElfStbLocal,
							st_size,
						});
					}
				}
			}

			DeduplicateAndSortSymbols(out.symbols);
			return true;
		}
	} // namespace

	const char* AbsFormatName(AbsFormat format) {
		switch (format) {
		case AbsFormat::OmfU8: return "OMFU8";
		case AbsFormat::Elf32: return "ELF32";
		case AbsFormat::IntelHex: return "Intel HEX";
		default: return "Raw";
		}
	}

	const char* AbsSymbolSpaceName(AbsSymbolSpace space) {
		switch (space) {
		case AbsSymbolSpace::Code: return "CODE";
		case AbsSymbolSpace::Table: return "TABLE";
		case AbsSymbolSpace::Data: return "DATA";
		case AbsSymbolSpace::Bit: return "BIT";
		case AbsSymbolSpace::NvData: return "NVDATA";
		case AbsSymbolSpace::NvBit: return "NVBIT";
		case AbsSymbolSpace::TableBit: return "TBIT";
		default: return "?";
		}
	}

	size_t ExpectedHardwareRomSize(uint16_t hardware_id) {
		switch (hardware_id) {
		case HW_SOLARII: return 0x10000u;
		case HW_FX_5800P: return 0x20000u;
		case HW_ES_PLUS: return 0x30000u;
		case HW_CLASSWIZ: return 0x40000u;
		case HW_CLASSWIZ_II:
		case HW_TI_MATH_PRINT: return 0x60000u;
		default: return 0u;
		}
	}

	bool HasAbsExtension(std::string_view path) {
		if (path.size() < 4u)
			return false;
		const auto ext = path.substr(path.size() - 4u);
		return ext[0] == '.' &&
			(ext[1] == 'a' || ext[1] == 'A') &&
			(ext[2] == 'b' || ext[2] == 'B') &&
			(ext[3] == 's' || ext[3] == 'S');
	}

	bool IsAbsImage(std::span<const uint8_t> bytes) {
		if (IsElf32LEMagic(bytes))
			return true;
		return ProbeOmfU8Header(bytes);
	}

	bool ParseAbsImage(std::span<const uint8_t> bytes,
		AbsImage& out,
		std::string& error,
		uint16_t hardware_id,
		bool real_hardware) {
		error.clear();
		if (IsElf32LEMagic(bytes))
			return ParseElf32(bytes, out, error, hardware_id, real_hardware);
		if (bytes.size() >= 10 && bytes[0] == kOmfModHdr)
			return ParseOmfU8(bytes, out, error, hardware_id, real_hardware);
		error = "Unrecognized .abs file format (expected LAPIS OMFU8 or ELF32)";
		return false;
	}

	namespace {
		bool HasExtension(std::string_view path, std::string_view suffix) {
			if (path.size() < suffix.size()) return false;
			path.remove_prefix(path.size() - suffix.size());
			return std::equal(path.begin(), path.end(), suffix.begin(), [](char a, char b) {
				return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b;
			});
		}

		bool HasElfMagic(std::span<const uint8_t> raw) {
			return raw.size() >= 4 && raw[0] == 0x7f && raw[1] == 'E' && raw[2] == 'L' && raw[3] == 'F';
		}

		std::string_view TrimHex(std::string_view text) {
			const auto first = text.find_first_not_of(" \t\r\n");
			if (first == std::string_view::npos) return {};
			return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
		}

		std::string_view HexText(std::span<const uint8_t> raw) {
			std::string_view text(reinterpret_cast<const char*>(raw.data()), raw.size());
			if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
			return text;
		}

		int HexDigit(char c) {
			if (c >= '0' && c <= '9') return c - '0';
			if (c >= 'a' && c <= 'f') return c - 'a' + 10;
			if (c >= 'A' && c <= 'F') return c - 'A' + 10;
			return -1;
		}

		bool DecodeIntelHex(std::span<const uint8_t> raw, RomImage& out, uint16_t hw,
				bool real_hardware, std::string& error) {
			out.format = AbsFormat::IntelHex;
			out.target_name = "nX byte-addressed ROM";
			out.rom.assign(ExpectedHardwareRomSize(hw), 0xff);
			std::vector<bool> defined(out.rom.size());
			auto next = HexText(raw);
			uint32_t base = 0;
			size_t line_number = 0;
			bool eof = false, loaded = false;
			const auto fail = [&](std::string_view message) {
				error = "Intel HEX line " + std::to_string(line_number) + ": " + std::string(message);
				return false;
			};
			while (!next.empty()) {
				++line_number;
				const auto end = next.find('\n');
				const auto line = TrimHex(next.substr(0, end));
				next = end == std::string_view::npos ? std::string_view{} : next.substr(end + 1);
				if (line.empty()) continue;
				if (eof) return fail("record after EOF");
				if (line.size() < 11 || line.size() > 521 || line[0] != ':' || line.size() % 2 == 0)
					return fail("invalid record syntax");
				uint8_t record[260]{};
				const size_t count = (line.size() - 1) / 2;
				unsigned checksum = 0;
				for (size_t i = 0; i < count; ++i) {
					const int hi = HexDigit(line[1 + 2 * i]), lo = HexDigit(line[2 + 2 * i]);
					if (hi < 0 || lo < 0) return fail("invalid hex digit");
					record[i] = static_cast<uint8_t>((hi << 4) | lo);
					checksum += record[i];
				}
				const unsigned length = record[0], address = (unsigned(record[1]) << 8) | record[2], type = record[3];
				if (count != length + 5) return fail("record length mismatch");
				if (checksum & 0xff) return fail("invalid checksum");
				const auto* d = record + 4;
				if (type != 0 && address != 0) return fail("non-data record address must be zero");
				switch (type) {
				case 0: {
					if (address + length > 0x10000u) return fail("data crosses a 64 KiB record window");
					for (unsigned j = 0; j < length; ++j) {
						const uint64_t logical = uint64_t(base) + address + j;
						size_t physical = 0;
						if (logical >= kMaxAbsRomSize ||
							!MapRomAddress(static_cast<uint32_t>(logical), hw, real_hardware, physical) ||
							physical >= out.rom.size()) return fail("data outside model ROM mapping");
						if (defined[physical] && out.rom[physical] != d[j]) return fail("conflicting data records");
						out.rom[physical] = d[j];
						defined[physical] = loaded = true;
					}
					break;
				}
				case 1:
					if (length) return fail("invalid EOF length");
					eof = true;
					break;
				case 2: case 4:
					if (length != 2) return fail("invalid extended address length");
					base = ((uint32_t(d[0]) << 8) | d[1]) << (type == 2 ? 4 : 16);
					break;
				case 3: case 5: {
					if (length != 4) return fail("invalid start address length");
					const uint32_t a = (uint32_t(d[0]) << 8) | d[1];
					const uint32_t b = (uint32_t(d[2]) << 8) | d[3];
					const uint32_t entry = type == 3 ? (a << 4) + b : (a << 16) | b;
					size_t mapped = 0;
					if (!MapRomAddress(entry, hw, real_hardware, mapped) || mapped >= out.rom.size())
						return fail("start address outside model ROM mapping");
					if (out.has_entry && out.entry_address != entry) return fail("conflicting start addresses");
					out.has_entry = true;
					out.entry_address = entry;
					break;
				}
				default: return fail("unsupported record type");
				}
			}
			if (!eof) return fail("missing EOF");
			if (!loaded) return fail("no ROM bytes");
			return true;
		}
	}

	std::optional<RomImage> DecodeRomImage(std::vector<uint8_t> raw, uint16_t hardware_id,
			bool real_hardware, std::string_view source, std::string& error) {
		error.clear();
		if (raw.empty()) {
			error = "ROM image is empty";
			return std::nullopt;
		}
		const bool hex = HasExtension(source, ".hex") || HasExtension(source, ".ihex") ||
			[] (std::string_view text) {
				const auto line = TrimHex(text.substr(0, text.find('\n')));
				return line.starts_with(':') && line.size() >= 11 && line.size() <= 521 && line.size() % 2 &&
					std::all_of(line.begin() + 1, line.end(), [](char c) { return HexDigit(c) >= 0; });
			}(TrimHex(HexText(raw)));
		const bool executable = HasElfMagic(raw) || IsAbsImage(raw) ||
			HasAbsExtension(source) || HasExtension(source, ".elf");
		const size_t capacity = ExpectedHardwareRomSize(hardware_id);
		RomImage result;
		if ((hex || executable) && !capacity) {
			error = "This CPU requires its own raw ROM encoding; ABS, ELF and Intel HEX are nX-only";
			return std::nullopt;
		}
		if (hex) {
			if (!DecodeIntelHex(raw, result, hardware_id, real_hardware, error)) return std::nullopt;
		}
		else if (executable) {
			if (!ParseAbsImage(raw, result, error, hardware_id, real_hardware)) return std::nullopt;
			if (result.rom.size() != capacity) {
				error = "Program image exceeds the model ROM mapping";
				return std::nullopt;
			}
		}
		else {
			result.rom = std::move(raw);
		}
		result.source = source;
		return result;
	}

	std::vector<Label> BuildCodeLabelsFromAbs(const std::vector<AbsSymbol>& symbols) {
		// Pick the best representative label per ROM address:
		// Code > Table, public > local.
		struct Candidate {
			std::string name;
			int priority = 100;
		};
		std::map<uint32_t, Candidate> best;
		for (const auto& sym : symbols) {
			if (sym.space != AbsSymbolSpace::Code && sym.space != AbsSymbolSpace::Table)
				continue;
			if (sym.name.empty())
				continue;
			const int prio = (sym.space == AbsSymbolSpace::Code ? 0 : 2) + (sym.is_local ? 1 : 0);
			auto it = best.find(sym.address);
			if (it == best.end() || prio < it->second.priority) {
				best[sym.address] = Candidate{sym.name, prio};
			}
		}

		std::vector<Label> result;
		result.reserve(best.size());
		for (auto& [addr, cand] : best) {
			result.push_back(Label{addr, std::move(cand.name)});
		}
		return result;
	}

} // namespace casioemu
