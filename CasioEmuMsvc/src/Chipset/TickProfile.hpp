#pragma once
// Optional instrumentation for the headless benchmark tool. Only the
// cemu_headless target defines CASIOEMU_TICK_PROFILE; normal builds compile
// none of this.
#ifdef CASIOEMU_TICK_PROFILE
#include <cstdint>
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#define CASIOEMU_PROFILE_TSC
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#else
#include <chrono>
#endif

namespace casioemu::tick_profile {
	inline bool enabled = false;
	inline uint64_t cpu_cycles = 0; // TSC ticks (nanoseconds on non-x86) inside CPU::Next()
	inline uint64_t cpu_calls = 0;  // Ticks in which the CPU executed an instruction
	// CPU batches: total time, and the part spent resynchronizing peripherals
	// and deadlines (CPU time is batch_cycles - sync_cycles).
	inline uint64_t batch_cycles = 0, sync_cycles = 0;
	inline uint64_t Now() {
#ifdef CASIOEMU_PROFILE_TSC
		return __rdtsc();
#else
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
	}
	inline void Clear() { cpu_cycles = cpu_calls = batch_cycles = sync_cycles = 0; }
	// Adds the scope's duration to a counter while profiling is enabled.
	struct Scope {
		uint64_t& counter;
		uint64_t start;
		explicit Scope(uint64_t& counter) : counter(counter), start(enabled ? Now() : 0) {}
		~Scope() { if (enabled) counter += Now() - start; }
	};
} // namespace casioemu::tick_profile
#endif
