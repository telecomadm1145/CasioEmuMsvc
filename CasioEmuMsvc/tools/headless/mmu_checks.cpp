// MMU layout checks for the fixed, startup-defined memory map.
//
// - Every mapped byte's page entry agrees with the registered region list.
// - Direct pages alias their region's buffer exactly (reads and writes).
// - The layout is sealed once the machine is constructed. Running firmware,
//   display power and BLKCON gating never change a page entry or host pointer.
// - Forbidden layout changes after the seal throw and leave the layout intact.
#include "Chipset/CPU.hpp"
#include "Chipset/Chipset.hpp"
#include "Chipset/MMU.hpp"
#include "Emulator.hpp"
#include "Ext/Random.hpp"
#include "ModelConfig.h"

#include <cstdio>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace casioemu;

size_t checks = 0;
void Check(bool ok, const std::string& what) {
	++checks;
	if (!ok) throw std::runtime_error(what);
}

std::string Hex(size_t value) {
	char text[24];
	std::snprintf(text, sizeof text, "%06zX", value);
	return text;
}

MMURegion* Owner(const MMU::Page& page, size_t address) {
	return page.bytes ? page.bytes[address & (MMU::PageSize - 1)] : page.region;
}

// The complete layout as compiled code would see it: page entries (including
// host pointers and the per-byte table pointers) and every byte's owner.
struct Layout {
	std::vector<size_t> segments;
	std::vector<MMU::Page> pages;
	std::vector<MMURegion*> owners;
	bool operator==(const Layout& other) const {
		if (segments != other.segments || owners != other.owners || pages.size() != other.pages.size()) return false;
		for (size_t i = 0; i < pages.size(); ++i) {
			const auto &a = pages[i], &b = other.pages[i];
			if (a.read != b.read || a.write != b.write || a.region != b.region || a.bytes != b.bytes) return false;
		}
		return true;
	}
};

Layout Capture(const MMU& mmu) {
	Layout layout;
	for (size_t segment = 0; segment < 0x100; ++segment) {
		if (!mmu.PageAt(segment << 16)) continue;
		layout.segments.push_back(segment);
		for (size_t page = 0; page < MMU::PagesPerSegment; ++page) {
			const size_t base = (segment << 16) | (page << MMU::PageBits);
			const auto& entry = *mmu.PageAt(base);
			layout.pages.push_back(entry);
			for (size_t i = 0; i < MMU::PageSize; ++i) layout.owners.push_back(Owner(entry, base + i));
		}
	}
	return layout;
}

// Page entries must agree byte-for-byte with the registered regions, and a
// page may only be direct when one direct-capable region owns all of it.
void CheckOwnership(MMU& mmu, size_t& direct_pages) {
	const auto regions = mmu.GetRegions();
	direct_pages = 0;
	for (size_t segment = 0; segment < 0x100; ++segment) {
		if (!mmu.PageAt(segment << 16)) {
			for (auto* region : regions)
				Check(region->base >> 16 != segment && (region->base + region->size - 1) >> 16 != segment,
					"region in an unmapped segment: " + region->description);
			continue;
		}
		for (size_t page = 0; page < MMU::PagesPerSegment; ++page) {
			const size_t base = (segment << 16) | (page << MMU::PageBits);
			const auto& entry = *mmu.PageAt(base);
			bool uniform = true;
			MMURegion* first = nullptr;
			for (size_t i = 0; i < MMU::PageSize; ++i) {
				MMURegion* expected = nullptr;
				for (auto* region : regions)
					if (base + i >= region->base && base + i < region->base + region->size) {
						Check(!expected, "overlapping regions at " + Hex(base + i));
						expected = region;
					}
				Check(Owner(entry, base + i) == expected, "page owner differs from region list at " + Hex(base + i));
				if (i == 0) first = expected;
				else if (expected != first) uniform = false;
			}
			Check(!entry.bytes == uniform, "mixed/uniform page representation wrong at " + Hex(base));
			Check(!entry.write || entry.read, "write-only direct page at " + Hex(base));
			if (!entry.read) continue;
			++direct_pages;
			Check(uniform && first, "direct page without a single owner at " + Hex(base));
			Check(mmu.IsRegionEnabled(first), "direct page owned by a disabled region at " + Hex(base));
		}
	}
}

// Direct pages must return exactly what the region callback returns, and
// writes through either path must be visible through the other.
void CheckDirectAliasing(MMU& mmu, CPU& cpu) {
	const auto dsr = cpu.reg_dsr.raw;
	cpu.reg_dsr.raw = 0; // Physical addressing for the bus calls below.
	for (size_t segment = 0; segment < 0x100; ++segment) {
		if (!mmu.PageAt(segment << 16)) continue;
		for (size_t page = 0; page < MMU::PagesPerSegment; ++page) {
			const size_t base = (segment << 16) | (page << MMU::PageBits);
			const auto& entry = *mmu.PageAt(base);
			if (!entry.read) continue;
			MMURegion* region = entry.region;
			for (size_t i = 0; i < MMU::PageSize; ++i) {
				const size_t address = base + i;
				const uint8_t value = region->read(region, address);
				Check(entry.read[i] == value, "direct read differs from region read at " + Hex(address));
				Check(mmu.ReadData(address, false) == value, "bus read differs from region read at " + Hex(address));
				if (!entry.write) continue;
				Check(entry.write == entry.read, "direct page has distinct read/write buffers at " + Hex(address));
				mmu.WriteData(address, uint8_t(value ^ 0xA5), false);
				Check(region->read(region, address) == uint8_t(value ^ 0xA5), "bus write not visible to region at " + Hex(address));
				region->write(region, address, value);
				Check(entry.read[i] == value, "region write not visible to direct page at " + Hex(address));
			}
		}
	}
	cpu.reg_dsr.raw = dsr;
}

MMURegion* RegionAt(MMU& mmu, size_t address) {
	const auto* page = mmu.PageAt(address);
	return page ? Owner(*page, address) : nullptr;
}

void ExpectLayoutError(MMU& mmu, const Layout& layout, const char* what, const std::function<void()>& action) {
	bool thrown = false;
	try {
		action();
	}
	catch (const std::logic_error& error) {
		thrown = std::string(error.what()).rfind("MMU layout", 0) == 0;
	}
	Check(thrown, std::string("sealed layout accepted: ") + what);
	Check(Capture(mmu) == layout, std::string("rejected change altered the layout: ") + what);
}

int CheckModel(const std::string& directory) {
	ModelInfo model{};
	std::string error;
	Check(LoadModelInfoFromFolder(directory, model, nullptr, &error), "cannot load model " + directory + ": " + error);
	util::Random::seed(0x4D4D55);
	Emulator emu(model, false, true, directory);
	auto& mmu = emu.chipset.mmu;
	auto& cpu = emu.chipset.cpu;
	const size_t start = checks;

	Check(mmu.IsSealed(), "layout not sealed after construction");
	const auto layout = Capture(mmu);
	size_t direct_pages = 0;
	CheckOwnership(mmu, direct_pages);
	Check(direct_pages > 0, "no direct pages");

	// Boot the firmware; it powers the display and gates blocks on its own.
	emu.chipset.RunSlice(16'000'000);
	Check(Capture(mmu) == layout, "layout changed while running firmware");
	CheckOwnership(mmu, direct_pages);
	CheckDirectAliasing(mmu, cpu);

	size_t gated = 0;
	// Display power (CW/CWII F03D bit 0) disables and re-enables display SFRs.
	auto* power = RegionAt(mmu, 0xF03D);
	auto* display = RegionAt(mmu, 0xF030);
	if (power && display && power->description == "Screen/Power") {
		const auto value = mmu.ReadData(0xF03D, false);
		mmu.WriteData(0xF03D, uint8_t(value & ~1), false);
		Check(!mmu.IsRegionEnabled(display), "display SFR still enabled after power off");
		Check(mmu.ReadData(0xF030, false) == 0, "powered-off display SFR is readable");
		Check(Capture(mmu) == layout, "layout changed by display power off");
		mmu.WriteData(0xF03D, uint8_t(value | 1), false);
		Check(mmu.IsRegionEnabled(display), "display SFR disabled after power on");
		Check(Capture(mmu) == layout, "layout changed by display power on");
		mmu.WriteData(0xF03D, value, false);
		++gated;
	}
	// BLKCON0 bit 3 powers the timer block.
	auto* blkcon = RegionAt(mmu, 0xF028);
	auto* timer = RegionAt(mmu, 0xF020);
	if (blkcon && timer && blkcon->description == "Chipset/BLKCON0" && timer->description == "Timer/TM0D") {
		const auto value = mmu.ReadData(0xF028, false);
		mmu.WriteData(0xF028, uint8_t(value | 0x08), false);
		Check(!mmu.IsRegionEnabled(timer), "timer SFR still enabled after BLKCON power off");
		Check(Capture(mmu) == layout, "layout changed by BLKCON power off");
		mmu.WriteData(0xF028, uint8_t(value & ~0x08), false);
		Check(mmu.IsRegionEnabled(timer), "timer SFR disabled after BLKCON power on");
		Check(Capture(mmu) == layout, "layout changed by BLKCON power on");
		mmu.WriteData(0xF028, value, false);
		++gated;
	}

	// Forbidden changes after the seal.
	MMURegion* sfr = nullptr;
	MMURegion* direct = nullptr;
	for (auto* region : mmu.GetRegions()) {
		const auto* page = mmu.PageAt(region->base);
		if (page && page->read) direct = direct ? direct : region;
		else if (!sfr && mmu.IsRegionEnabled(region)) sfr = region;
	}
	Check(sfr && direct, "missing SFR or direct region for seal checks");
	size_t free_address = ~size_t{0};
	for (size_t address = 0xF000; address < 0x10000 && free_address == ~size_t{0}; ++address)
		if (!RegionAt(mmu, address)) free_address = address;
	Check(free_address != ~size_t{0}, "no free SFR address");
	{
		MMURegion extra;
		ExpectLayoutError(mmu, layout, "new region", [&] {
			extra.Setup(free_address, 1, "Test/Extra", nullptr, MMURegion::IgnoreRead<0>, MMURegion::IgnoreWrite, emu);
		});
		Check(!extra.setup_done, "rejected region marked installed");
	}
	ExpectLayoutError(mmu, layout, "moved region", [&] {
		sfr->Setup(sfr->base + 1, sfr->size, sfr->description, sfr->userdata, sfr->read, sfr->write, emu);
	});
	ExpectLayoutError(mmu, layout, "killed region", [&] { sfr->Kill(); });
	Check(sfr->setup_done, "rejected kill uninstalled the region");
	ExpectLayoutError(mmu, layout, "direct access change", [&] { mmu.SetDirectAccess(sfr, sfr->base, true); });
	ExpectLayoutError(mmu, layout, "disabled direct region", [&] { mmu.SetRegionEnabled(direct, false); });
	ExpectLayoutError(mmu, layout, "new segment", [&] {
		size_t segment = 0;
		while (mmu.PageAt(segment << 16)) ++segment;
		mmu.GenerateSegmentDispatch(segment);
	});

	// The machine keeps running on the unchanged layout.
	emu.chipset.RunSlice(1'000'000);
	Check(Capture(mmu) == layout, "layout changed after checks");
	CheckOwnership(mmu, direct_pages);

	std::printf("%-24s ok  %zu regions, %zu segments, %zu direct pages, %zu power gates, %zu assertions\n",
		model.model_name.c_str(), mmu.GetRegions().size(), layout.segments.size(), direct_pages, gated, checks - start);
	return 0;
}
} // namespace

int CheckMmuLayout(const std::vector<std::string>& model_directories) {
	for (const auto& directory : model_directories) CheckModel(directory);
	std::cout << "MMU layout checks passed: " << checks << " assertions\n";
	return 0;
}
