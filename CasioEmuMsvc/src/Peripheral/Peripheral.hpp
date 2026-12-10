#pragma once
#include "Config.hpp"

#include <SDL.h>
#include <any>
#include <iosfwd>
#include <cstdint>
#include <limits>

namespace casioemu {
	class Emulator;

	enum ClockType {
		CLOCK_UNDEFINED = 0,
		CLOCK_LSCLK,
		CLOCK_HSCLK,
		CLOCK_SYSCLK,
		CLOCK_EMUCLK,
		CLOCK_STOPPED
	};

	class Peripheral {
	protected:
		Emulator& emulator;

		// Set this value for peripherals controlled by BLKCON
		bool enabled = false;

	public:
		// Peripherals with a Tick implementation select their clock explicitly.
		int clock_type = CLOCK_STOPPED;
		int block_bit = -1;
		Peripheral(Emulator& emulator) : emulator(emulator) {}
		virtual void Initialise() {}
		virtual void Uninitialise() {}
		virtual void Tick() {}
		virtual void TickAfterInterrupts() {}
		virtual void Frame() {}
		virtual void UIEvent(SDL_Event& event) {}
		virtual void Reset() {}
		virtual void ResetLSCLK() {}
		virtual void* QueryInterface(const char*) { return 0; }
		virtual void SaveState(std::ostream&) {}
		virtual void LoadState(std::istream&) {}
		virtual ~Peripheral() {}

		static constexpr uint64_t NoEvent = std::numeric_limits<uint64_t>::max();
		// Number of calls in this peripheral's clock domain until observable work.
		// One is conservative for implementations without an event model. A quiet
		// advance is strictly shorter than this deadline; event ticks retain the
		// original global peripheral/interrupt/CPU ordering.
		virtual uint64_t NextEventIn() const { return 1; }
		virtual void Advance(uint64_t ticks) { while (ticks--) Tick(); }
		// Chipset bookkeeping inside a CPU batch: chipset ticks this peripheral
		// has been advanced beyond the rest of the machine by bus accesses to
		// its own registers (see MMURegion::sync_owner). Zero outside batches.
		uint64_t batch_lead = 0;
		// Internal differential-check payload, separate from the save-file format.
		virtual void SaveTimingState(std::ostream&) {}
		// Block power gating (BLKCON, display power). Unlike Uninitialise(), which
		// tears a peripheral down at shutdown, a powered-off peripheral keeps its
		// MMU regions installed at their startup addresses; it disables them.
		virtual void PowerOn() {}
		virtual void PowerOff() {}
	};
} // namespace casioemu
