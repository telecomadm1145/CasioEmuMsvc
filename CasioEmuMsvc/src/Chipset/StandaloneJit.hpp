#pragma once

#include <cstdint>
#include <memory>

struct machine_state;

namespace casioemu {
	class T4xCore;

	// One cache per machine, owned and entered under that machine's execution
	// lock. No generated code, host addresses or profiling data in snapshots.
	struct StandaloneJitStats {
		uint64_t blocks{}, code_bytes{}, block_runs{}, native_instructions{};
		uint64_t interpreted{}, flushes{}, compile_failures{};
	};

	class StandaloneJit {
	public:
		StandaloneJit();
		~StandaloneJit();
		StandaloneJit(const StandaloneJit&) = delete;
		StandaloneJit& operator=(const StandaloneJit&) = delete;

		static bool Supported();
		void SetEnabled(bool enable);
		bool Enabled() const { return enabled; }
		void Flush();
		StandaloneJitStats Stats() const { return stats; }

	private:
		friend class T4xCore;
		friend class ePSCPU;
		// Zero / false means no side effects: execute the original interpreter.
		unsigned RunT4x(T4xCore& core, unsigned budget);
		bool RunEps(machine_state* state, uint32_t instruction, bool observe_memory,
			uint8_t cycles, bool tick_timer, uint32_t timer1_cycles);

		struct Impl;
		std::unique_ptr<Impl> impl;
		bool enabled{};
		StandaloneJitStats stats{};
	};
} // namespace casioemu
