#pragma once
#include "Config.hpp"

#include "MMURegion.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace casioemu
{
	class Emulator;
	class Chipset;
	class ICpuMemory;

	class MMU
	{
	public:
		// 256-byte pages. A page owned entirely by one region stores that region;
		// only pages shared by several regions (or partly unmapped) keep a
		// per-byte table. A page owned by a region declared direct also exposes a
		// host pointer, which bypasses the region callback.
		static constexpr size_t PageBits = 8;
		static constexpr size_t PageSize = size_t{1} << PageBits;
		static constexpr size_t PagesPerSegment = 0x10000 >> PageBits;

		struct Page
		{
			uint8_t *read;		 // Host byte for the page base; null unless direct-readable.
			uint8_t *write;		 // Host byte for the page base; null unless direct-writable.
			MMURegion *region;	 // Owner when every byte has the same region (possibly null).
			MMURegion **bytes;	 // Per-byte owners for mixed pages, otherwise null.
		};

	private:
		Emulator &emulator;

		bool real_hardware;

		Page *segments[0x100]{};
		std::vector<MMURegion*> regions;
		struct DirectAccess
		{
			size_t userdata_origin;
			bool writable;
		};
		std::unordered_map<const MMURegion*, DirectAccess> direct;
		// Set by the chipset while it executes several CPU instructions without
		// ticking peripherals. Every access that is not served by a direct page
		// first brings peripherals and clocks up to the current instruction.
		Chipset *batch_owner = nullptr;
		bool sealed = false;
		// Installed regions whose peripheral is powered off. Their bytes keep
		// their page entries and read/write as unmapped until re-enabled.
		std::unordered_set<const MMURegion*> disabled;
		// Compatibility bridge for existing GUI/plugin memory clients. The
		// nX-U8 bus itself has no knowledge of the standalone architectures.
		ICpuMemory* debug_memory = nullptr;
		uint8_t ReadDataRaw(size_t offset, bool softwareRead);
		void WriteDataRaw(size_t offset, uint8_t data, bool softwareWrite);
		MMURegion *RegionAt(size_t offset) const;
		void RebuildPages(size_t begin, size_t end);
		void RebuildPage(size_t page_index);
	public:
		MMU(Emulator &emulator);
		~MMU();
		MMU(const MMU&) = delete;
		MMU& operator=(const MMU&) = delete;
		void SetupInternals();
		void SetDebugMemory(ICpuMemory* memory) { debug_memory = memory; }
		bool HasDebugMemory() const { return debug_memory != nullptr; }
		void GenerateSegmentDispatch(size_t segment_index);
		uint16_t ReadCode(size_t offset);
		uint8_t ReadData(size_t offset, bool softwareRead = true);
		void WriteData(size_t offset, uint8_t data, bool softwareWrite = true);
		size_t getRealOffset(size_t offset);

		// Declare that `region` is a plain byte buffer: address `a` is the byte
		// `(uint8_t*)region->userdata + (a - userdata_origin)`, reads have no side
		// effects and, if `writable`, so do writes. Pages wholly owned by such a
		// region are then served without calling the region's functions.
		void SetDirectAccess(MMURegion *region, size_t userdata_origin, bool writable);
		// Physical (post-DSR) page lookup; null for an unmapped segment.
		const Page *PageAt(size_t offset) const {
			if (offset >> 24)
				return nullptr;
			const Page *segment = segments[offset >> 16];
			return segment ? &segment[(offset >> PageBits) & (PagesPerSegment - 1)] : nullptr;
		}
		void SetBatchOwner(Chipset *owner) { batch_owner = owner; }

		// Fixes the memory layout after startup. From then on every region keeps
		// the address range and page entries it was installed with. Peripherals
		// that power down disable their regions (SetRegionEnabled) instead of
		// killing them. Installing, killing or moving a region, adding a segment
		// or changing direct backing is rejected, so compiled code may treat the
		// page table and its host pointers as constants.
		void Seal() { sealed = true; }
		// Shutdown only, before peripherals destroy their regions.
		void Unseal() { sealed = false; }
		bool IsSealed() const { return sealed; }
		// Direct regions cannot be disabled: their pages bypass the region.
		void SetRegionEnabled(MMURegion *region, bool enabled);
		bool IsRegionEnabled(const MMURegion *region) const { return !disabled.count(region); }

		std::vector<MMURegion*> GetRegions();
		void RegisterRegion(MMURegion *region);
		void UnregisterRegion(MMURegion *region);
	};
}
