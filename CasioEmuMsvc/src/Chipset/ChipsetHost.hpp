#pragma once

#include "Containers/FairRecursiveMutex.hpp"
#include "ModelInfo.h"
#include <atomic>
#include <functional>

namespace casioemu {
	class Emulator;

	// Non-owning view of the host services needed by hardware composition.
	// Constructing it binds references; the owner initializes the model and
	// clock values before Chipset::Setup starts guest execution.
	struct ChipsetHost {
		const HardwareId& hardware_id;
		const ModelInfo& model;
		FairRecursiveMutex& execution_lock;
		const unsigned int& nominal_clock;
		const unsigned int& eps_timer1_hz;
		const uint64_t& clock_rate;
		const std::atomic<bool>& paused;
		std::function<bool(const std::string&)> has_resource;
		std::function<std::vector<uint8_t>(const std::string&)> read_resource;
		std::function<void(const std::string&, const std::vector<uint8_t>&)> write_session_resource;
		std::function<void()> did_reset;
		std::function<void()> did_stop;
	};

	ChipsetHost BindChipsetHost(Emulator& owner);
} // namespace casioemu
