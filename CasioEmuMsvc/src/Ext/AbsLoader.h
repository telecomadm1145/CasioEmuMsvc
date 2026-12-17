#pragma once

#include "LabelFile.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace casioemu {

	enum class AbsFormat {
		Raw,
		Unknown = Raw,
		OmfU8,
		Elf32,
		IntelHex,
	};

	enum class AbsSymbolSpace {
		Code,
		Table,
		Data,
		Bit,
		NvData,
		NvBit,
		TableBit,
	};

	struct AbsSymbol {
		uint32_t address = 0;
		std::string name;
		AbsSymbolSpace space = AbsSymbolSpace::Code;
		bool is_local = false;
		uint32_t size = 0;
	};

	struct RomImage {
		AbsFormat format = AbsFormat::Unknown;
		std::string target_name;
		std::vector<uint8_t> rom;
		std::vector<AbsSymbol> symbols;
		bool has_entry = false;
		uint32_t entry_address = 0;
		std::string source;
	};

	using AbsImage = RomImage; // Structured-image parser compatibility.

	// Decode and normalize an image before touching the mapped guest state.
	// The selected core owns device encoding, publication, reset, and timing.
	std::optional<RomImage> DecodeRomImage(std::vector<uint8_t> raw, uint16_t hardware_id,
		bool real_hardware, std::string_view source, std::string& error);

	const char* AbsFormatName(AbsFormat format);
	const char* AbsSymbolSpaceName(AbsSymbolSpace space);
	size_t ExpectedHardwareRomSize(uint16_t hardware_id);
	bool HasAbsExtension(std::string_view path);

	// Fast format probe for official LAPIS/LEXIDE .abs files (OMFU8 or ELF32 LE).
	// Designed to avoid false positives on raw binary ROM dumps.
	bool IsAbsImage(std::span<const uint8_t> bytes);

	// Parse a LAPIS/LEXIDE .abs file (OMFU8 or ELF32) into a flat ROM image and
	// symbol list. Unwritten ROM bytes are filled with 0xFF.
	// When hardware_id is non-zero, applies hardware ROM sizing and address
	// mapping (e.g. CWII segment 7 [0x70000..0x71FFF] -> [0x5E000..0x5FFFF]).
	bool ParseAbsImage(std::span<const uint8_t> bytes,
		AbsImage& out,
		std::string& error,
		uint16_t hardware_id = 0,
		bool real_hardware = true);

	// Build sorted disassembly/debugger labels (Code + Table symbols) from parsed
	// .abs symbols, preferring Code over Table and public over local at identical
	// addresses.
	std::vector<Label> BuildCodeLabelsFromAbs(const std::vector<AbsSymbol>& symbols);

} // namespace casioemu
