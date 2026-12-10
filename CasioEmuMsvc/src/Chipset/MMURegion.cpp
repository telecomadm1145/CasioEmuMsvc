#include "MMURegion.hpp"

#include "Emulator.hpp"
#include "Chipset.hpp"
#include "MMU.hpp"
#include <functional>
#include <stdexcept>

namespace casioemu
{
	MMURegion::MMURegion()
	{
		setup_done = false;
	}

	MMURegion::~MMURegion()
	{
		if (setup_done)
			Kill();
	}

	void MMURegion::Setup(size_t _base, size_t _size, std::string _description, void *_userdata, ReadFunction _read, WriteFunction _write, Emulator &_emulator)
	{
		if (setup_done) {
			if (_base != base || _size != size)
				throw std::logic_error("MMU layout: region " + description + " reinstalled over a different range");
			description = _description;
			userdata = _userdata;
			read = _read;
			write = _write;
			emulator->chipset.mmu.SetRegionEnabled(this, true);
			return;
		}

		emulator = &_emulator;
		base = _base;
		size = _size;
		description = _description;
		userdata = _userdata;
		read = _read;
		write = _write;

		emulator->chipset.mmu.RegisterRegion(this);
		setup_done = true;
	}

	void MMURegion::SetEnabled(bool enabled)
	{
		if (setup_done)
			emulator->chipset.mmu.SetRegionEnabled(this, enabled);
	}

	void MMURegion::Kill()
	{
		emulator->chipset.mmu.UnregisterRegion(this);
		setup_done = false;
		sync_owner = nullptr;
	}
}

