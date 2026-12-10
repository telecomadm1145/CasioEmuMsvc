#pragma once
#include "Config.hpp"

#include "Logger.hpp"
#include <cstdint>
#include <string>

namespace casioemu {
	class Emulator;
	class Peripheral;

	struct MMURegion {
		typedef uint8_t (*ReadFunction)(MMURegion*, size_t);
		typedef void (*WriteFunction)(MMURegion*, size_t, uint8_t);

		size_t base, size;
		std::string description;
		void* userdata;
		ReadFunction read;
		WriteFunction write;
		bool setup_done;
		Emulator* emulator;
		// Inside a CPU batch a bus access normally brings every peripheral and
		// the clocks up to the executing tick and ends the JIT block. A
		// peripheral may name itself here if the region's handlers read and
		// change only its own state (they may stop the CPU, but must not touch
		// clocks, interrupts, the run mode or other peripherals) and its Advance
		// does not read the chipset clocks; then only the owner is advanced, and
		// the batch goes on unless the owner's deadline now falls inside it.
		// Kept across Setup, cleared by Kill.
		Peripheral* sync_owner = nullptr;

		MMURegion();
		// Note: it should not be possible to copy region because there can only be at most one region
		// registered for each memory byte
		MMURegion(const MMURegion&) = delete;
		// Note: registered regions are referenced by pointer so they should not change their address
		MMURegion(MMURegion&&) = delete;
		MMURegion& operator=(const MMURegion&) = delete;
		MMURegion& operator=(MMURegion&&) = delete;
		~MMURegion();
		// Installs the region. Calling it again on an installed region with the
		// same range re-enables it with the new description, data and functions.
		void Setup(size_t base, size_t size, std::string description, void* userdata, ReadFunction read, WriteFunction write, Emulator& emulator);
		void Kill();
		// Power gating for an installed region; the address range stays reserved.
		// While disabled its bytes read and write as unmapped.
		void SetEnabled(bool enabled);

		template <uint8_t read_value>
		static uint8_t IgnoreRead(MMURegion*, size_t) {
			return read_value;
		}

		static void IgnoreWrite(MMURegion*, size_t, uint8_t) {
		}

		template <typename value_type, value_type mask = (value_type)-1>
		static uint8_t DefaultRead(MMURegion* region, size_t offset) {
			value_type* value = (value_type*)(region->userdata);
			return ((*value) & mask) >> ((offset - region->base) * 8);
		}

		template <typename value_type, value_type mask = (value_type)-1>
		static void DefaultWrite(MMURegion* region, size_t offset, uint8_t data) {
			value_type* value = (value_type*)(region->userdata);
			*value &= ~(((value_type)0xFF) << ((offset - region->base) * 8));
			*value |= ((value_type)data) << ((offset - region->base) * 8);
			*value &= mask;
		}

		template <typename value_type, value_type mask = (value_type)-1>
		static uint8_t DefaultReadLog(MMURegion* region, size_t offset) {
			logger::Info("SFR read from %06X\n", offset);
			value_type* value = (value_type*)(region->userdata);
			return ((*value) & mask) >> ((offset - region->base) * 8);
		}

		template <typename value_type, value_type mask = (value_type)-1>
		static void DefaultWriteLog(MMURegion* region, size_t offset, uint8_t data) {
			value_type* value = (value_type*)(region->userdata);
			*value &= ~(((value_type)0xFF) << ((offset - region->base) * 8));
			*value |= ((value_type)data) << ((offset - region->base) * 8);
			*value &= mask;
			logger::Info("SFR write to %06X (%02X)\n", offset, data);
		}
	};
} // namespace casioemu
