#include "MMU.hpp"

#include "CPU.hpp"
#include "Chipset.hpp"
#include "ICpuCore.hpp"
#include "Emulator.hpp"
#include "CoreHooks.hpp"
#include "Gui/Ui.hpp"
#include "Logger.hpp"
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <stdexcept>

namespace casioemu {
	namespace {
		// Layout contract violations are programming errors in a peripheral.
		// They throw rather than break into a debugger so tests can observe them.
		[[noreturn]] void LayoutError(const std::string& what, const MMURegion* region = nullptr, size_t address = ~size_t{0}) {
			std::string message = "MMU layout: " + what;
			if (region) message += " (" + region->description + ")";
			if (address != ~size_t{0}) {
				char text[16];
				std::snprintf(text, sizeof text, " at %06zX", address);
				message += text;
			}
			throw std::logic_error(message);
		}
	}

	MMU::MMU(Emulator& _emulator) : emulator(_emulator) {
	}

	MMU::~MMU() {
		for (auto* segment : segments) {
			if (!segment)
				continue;
			for (size_t px = 0; px != PagesPerSegment; ++px)
				delete[] segment[px].bytes;
			delete[] segment;
		}
	}

	void MMU::GenerateSegmentDispatch(size_t segment_index) {
		if (sealed)
			LayoutError("sealed, cannot add a segment", nullptr, segment_index << 16);
		if (segment_index >= 0x100 || segments[segment_index])
			return;
		segments[segment_index] = new Page[PagesPerSegment]{};
		RebuildPages(segment_index << 16, (segment_index + 1) << 16);
	}

	void MMU::SetupInternals() {
		me_mmu = this;
		real_hardware = emulator.ModelDefinition.real_hardware;
	}

	inline uint16_t le_read(uint8_t& a) {
		return *(uint16_t*)&a;
	}

	uint16_t MMU::ReadCode(size_t offset) {
		if (debug_memory) return debug_memory->ReadCode(offset);
		// if (offset >= (1 << 20))
		//	PANIC("offset doesn't fit 20 bits\n");
		// if (offset & 1)
		//	PANIC("offset has LSB set\n");

		size_t segment_index = offset >> 16;
		size_t segment_offset = offset & 0xFFFE;

		// if (emulator.hardware_id == HW_FX_5800P && segment_index > 7) {
		//	auto off = (segment_index & 7) << 16;
		//	return (((uint16_t)emulator.chipset.flash_data[off + segment_offset + 1]) << 8) | emulator.chipset.flash_data[off + segment_offset];
		// }
		//  Read from rom data?

		auto rom = emulator.chipset.rom_data.data();
		auto rom_size = emulator.chipset.rom_data.size();
		switch (emulator.hardware_id) {
		case HW_ES_PLUS:
		case HW_SOLARII:
			if (offset < rom_size)
				return le_read(rom[offset]);
			else
				return 0;
		case HW_TI_MATH_PRINT:
		case HW_CLASSWIZ:
			if (emulator.chipset.SegmentAccess && segment_index == 5)
				segment_index = 0;
			if (segment_index < 4) {
				if (emulator.chipset.remap)
					return le_read(rom[offset + ((segment_index == 0 && segment_offset < 0x200) ? 0xFE00 : 0)]);
				else
					return (segment_index == 0 && segment_offset >= 0xFE00) ? 0xFFFF : le_read(rom[offset]);
			}
			return 0;
		case HW_CLASSWIZ_II: {
			// The highest code-address bit is ignored; align the instruction word.
			offset &= 0x7FFFE;
			segment_index &= 7;
			if (segment_index == 7) {
				if (segment_offset >= 0x2000)
					return 0xFFFF;
				offset = 0x5E000 + segment_offset;
			}
			else if (segment_index == 5 && segment_offset >= 0xE000)
				return 0xFFFF;
			// In particular, segments 6/E have no backing in a 0x60000-byte ROM.
			if (offset >= rom_size || rom_size - offset < sizeof(uint16_t))
				return 0xFFFF;
			return le_read(rom[offset]);
		}
		case HW_FX_5800P:
			if (segment_index < 2)
				return le_read(rom[offset]);
			if (segment_index >= 8)
				return le_read(emulator.chipset.flash_data[offset & 0x7ffff]);
			return 0xFFFF;
		default:
			return 0;
		}
	}
	uint8_t MMU::ReadData(size_t offset, bool softwareRead) {
		if (!softwareRead || !emulator.chipset.cpu.Debug().TracksMemory()) return ReadDataRaw(offset, softwareRead);
		const auto& cpu = emulator.chipset.cpu;
		const size_t logical = !debug_memory && uint8_t(cpu.reg_dsr.raw)
			? (size_t(uint8_t(cpu.reg_dsr.raw)) << 16) | (offset & 0xffff) : offset;
		const auto value = ReadDataRaw(offset, softwareRead);
		if (softwareRead && emulator.chipset.cpu.Debug().TracksMemory())
			emulator.chipset.cpu.Debug().MemoryAccess(uint32_t(logical), value, false);
		return value;
	}
	void MMU::WriteData(size_t offset, uint8_t data, bool softwareWrite) {
		if (!softwareWrite || !emulator.chipset.cpu.Debug().TracksMemory()) { WriteDataRaw(offset, data, softwareWrite); return; }
		const auto& cpu = emulator.chipset.cpu;
		const size_t logical = !debug_memory && uint8_t(cpu.reg_dsr.raw)
			? (size_t(uint8_t(cpu.reg_dsr.raw)) << 16) | (offset & 0xffff) : offset;
		WriteDataRaw(offset, data, softwareWrite);
		if (softwareWrite && emulator.chipset.cpu.Debug().TracksMemory())
			emulator.chipset.cpu.Debug().MemoryAccess(uint32_t(logical), data, true);
	}
	uint8_t MMU::ReadDataRaw(size_t offset, bool softwareRead) {
		if (debug_memory) return debug_memory->ReadData(offset, softwareRead);
		if (emulator.chipset.cpu.reg_dsr) {
			offset = (((size_t)emulator.chipset.cpu.reg_dsr) << 16) | (offset & 0xFFFF);
		}
		// if (offset >= (1 << 24))
		//	PANIC("offset doesn't fit 24 bits\n");
#ifdef DBG
		if (offset == 0x60722) { // Debug printf

		}
		if (softwareRead && (on_memory_read || on_core_memory_read)) {
			MemoryEventArgs mea{};
			mea.offset = static_cast<uint32_t>(offset);
			RaiseEvent(on_memory_read, *this, mea);
			RaiseEvent(on_core_memory_read, emulator.chipset, mea);
			if (mea.handled)
				return mea.value;
		}
#endif

		/*
		things about accessing unmapped segment is actually far more complex on real hardware;
		the result seems to be also affected by the next instruction,
		and not every address of a certain segment gives the same result.
		the code here only provides a simple simulation which could deal with 2 qr code errors on fx991cncw:
		1.x=an in solver,exe,page down,exe twice,then catalog;
		2.1234567890123xan in solver,exe,page down,exe,catalog,up
		*/
		if (emulator.hardware_id == HW_CLASSWIZ_II && real_hardware) {
			offset = getRealOffset(offset);
			switch (offset) {
			case 0x1000001:
				emulator.chipset.cpu.CorruptByDSR();
				return 0;
			case 0x1000002:
				return 0;
			case 0x1000003:
				return 0xFF;
			default:
				break;
			}
		}

		if (emulator.hardware_id == HW_FX_5800P) {
			if (offset == 0x100000) { // TODO: this is a hack!
				return 0xff;
			}
		}

		const Page* page = PageAt(offset);
		if (!page) {
			printf("[MMU][Warn] Unmapped read: %x\n", (uint32_t)offset);
			return 0;
		}
		if (page->read)
			return page->read[offset & (PageSize - 1)];

		MMURegion* region = page->bytes ? page->bytes[offset & (PageSize - 1)] : page->region;

		if (!region || !region->read || (!disabled.empty() && disabled.count(region))) {
			printf("[MMU][Warn] Unmapped read: %x\n", (uint32_t)offset);
			return 0;
		}
		if (!batch_owner)
			return region->read(region, offset);
		auto* owner = region->sync_owner;
		batch_owner->SyncCpuBatch(owner);
		const uint8_t value = region->read(region, offset);
		if (owner)
			batch_owner->CheckBatchOwner(*owner);
		return value;
	}

	void MMU::WriteDataRaw(size_t offset, uint8_t data, bool softwareWrite) {
		if (debug_memory) {
			debug_memory->WriteData(offset, data, softwareWrite);
			return;
		}
		if (emulator.chipset.cpu.reg_dsr) {
			offset = (((size_t)emulator.chipset.cpu.reg_dsr) << 16) | (offset & 0xFFFF);
		}
		// if (offset >= (1 << 24))
		//	PANIC("offset doesn't fit 24 bits\n");

#ifdef DBG
		if (offset == 0x60721) {
			std::cout << data;
			return;
		}
		if (softwareWrite && (on_memory_write || on_core_memory_write)) {
			MemoryEventArgs mea{};
			mea.offset = static_cast<uint32_t>(offset);
			mea.value = data;
			RaiseEvent(on_memory_write, *this, mea);
			RaiseEvent(on_core_memory_write, emulator.chipset, mea);
			if (mea.handled)
				return;
		}
#endif

		const Page* page = PageAt(offset);
		if (!page) {
			printf("[MMU][Warn] Unmapped write: %x <- %x\n", (uint32_t)offset, (uint32_t)data);
			return;
		}
		if (page->write) {
			page->write[offset & (PageSize - 1)] = data;
			return;
		}

		MMURegion* region = page->bytes ? page->bytes[offset & (PageSize - 1)] : page->region;
		if (!region || !region->write || (!disabled.empty() && disabled.count(region))) {
#ifdef DBG
			printf("[MMU][Warn] Unmapped write: %x <- %x\n", (uint32_t)offset, (uint32_t)data);
#endif
			return;
		}
		if (!batch_owner) {
			region->write(region, offset, data);
			return;
		}
		auto* owner = region->sync_owner;
		batch_owner->SyncCpuBatch(owner);
		region->write(region, offset, data);
		if (owner)
			batch_owner->CheckBatchOwner(*owner);
	}

	size_t MMU::getRealOffset(size_t offset) {
		size_t segment_index = offset >> 16;
		if (segment_index < 0x10)
			return offset;
		if (segment_index == 0xF0 || segment_index == 0x98)
			return 0x1000001;
		if ((segment_index & 0x07) > 5) {
			if (offset & 0x02 || !(offset & 0xFF)) {
				return 0x1000002;
			}
			else {
				return 0x1000003;
			}
		}
		return offset & 0x0FFFFF;
	}

	std::vector<MMURegion*> MMU::GetRegions() {
		return regions;
	}

	MMURegion* MMU::RegionAt(size_t offset) const {
		const Page* page = PageAt(offset);
		if (!page)
			return nullptr;
		return page->bytes ? page->bytes[offset & (PageSize - 1)] : page->region;
	}

	void MMU::RegisterRegion(MMURegion* region) {
		if (sealed)
			LayoutError("sealed, cannot install a region", region, region->base);
		if (!region->size)
			PANIC("MMU region %s has no bytes\n", region->description.c_str());
		for (size_t ix = region->base; ix != region->base + region->size; ++ix) {
			if (!PageAt(ix))
				PANIC("MMU region %s maps unavailable segment at %06zX\n", region->description.c_str(), ix);
			if (RegionAt(ix))
				PANIC("MMU region overlap at %06zX\n", ix);
		}
		regions.push_back(region);
		RebuildPages(region->base, region->base + region->size);
	}

	void MMU::UnregisterRegion(MMURegion* region) {
		if (sealed)
			LayoutError("sealed, cannot remove a region; power it off instead", region, region->base);
		for (size_t ix = region->base; ix != region->base + region->size; ++ix) {
			if (RegionAt(ix) != region)
				PANIC("MMU region double-hole at %06zX\n", ix);
		}
		regions.erase(std::find(regions.begin(), regions.end(), region));
		direct.erase(region);
		disabled.erase(region);
		RebuildPages(region->base, region->base + region->size);
	}

	void MMU::SetRegionEnabled(MMURegion* region, bool enabled) {
		if (std::find(regions.begin(), regions.end(), region) == regions.end())
			LayoutError(enabled ? "cannot enable an uninstalled region" : "cannot disable an uninstalled region", region);
		if (direct.count(region))
			LayoutError("a direct region cannot be disabled", region, region->base);
		if (enabled)
			disabled.erase(region);
		else
			disabled.insert(region);
	}

	void MMU::SetDirectAccess(MMURegion* region, size_t userdata_origin, bool writable) {
		if (sealed)
			LayoutError("sealed, cannot change direct access", region, region->base);
		if (std::find(regions.begin(), regions.end(), region) == regions.end())
			PANIC("Direct access declared for unregistered region %s\n", region->description.c_str());
		if (region->base < userdata_origin)
			PANIC("Direct region %s starts before its buffer origin\n", region->description.c_str());
		direct[region] = {userdata_origin, writable};
		RebuildPages(region->base, region->base + region->size);
	}

	void MMU::RebuildPages(size_t begin, size_t end) {
		for (size_t page = begin >> PageBits; page != ((end + PageSize - 1) >> PageBits); ++page)
			RebuildPage(page);
	}

	// Pages are rebuilt from the registered region list, so registration order
	// and later unregistration cannot leave a stale owner or host pointer.
	void MMU::RebuildPage(size_t page_index) {
		Page* segment = segments[page_index / PagesPerSegment];
		if (!segment)
			return;
		Page& page = segment[page_index % PagesPerSegment];
		const size_t page_base = page_index << PageBits;

		MMURegion* owners[PageSize]{};
		for (auto* region : regions) {
			const size_t lo = std::max(region->base, page_base);
			const size_t hi = std::min(region->base + region->size, page_base + PageSize);
			for (size_t ix = lo; ix < hi; ++ix)
				owners[ix - page_base] = region;
		}

		delete[] page.bytes;
		page = Page{};
		if (std::all_of(owners, owners + PageSize, [&](MMURegion* owner) { return owner == owners[0]; })) {
			page.region = owners[0];
			const auto found = page.region ? direct.find(page.region) : direct.end();
			if (found != direct.end()) {
				uint8_t* host = static_cast<uint8_t*>(page.region->userdata) + (page_base - found->second.userdata_origin);
				page.read = host;
				if (found->second.writable)
					page.write = host;
			}
			return;
		}
		page.bytes = new MMURegion*[PageSize];
		std::copy(owners, owners + PageSize, page.bytes);
	}
} // namespace casioemu
