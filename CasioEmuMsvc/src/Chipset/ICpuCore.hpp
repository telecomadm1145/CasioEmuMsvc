#pragma once

#include "CoreDebug.hpp"
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace casioemu {

class Chipset;

// Byte addresses at this boundary, including code. The debugger's PC and
// breakpoint addresses retain each architecture's native units (EPS/T4x words).
class ICpuMemory {
public:
	virtual ~ICpuMemory() = default;
	virtual uint16_t ReadCode(size_t byte_address) = 0;
	virtual uint8_t ReadData(size_t address, bool software_read = true) = 0;
	virtual void WriteData(size_t address, uint8_t value, bool software_write = true) = 0;
};

enum class DebugCommand { Continue, StepInto, StepOver, StepOut, RunToAddress, Cancel };

class ICpuDebug : public ICpuMemory {
public:
	// PC uses native debugger units: U8 bytes, EPS/T4x words.
	virtual uint8_t ReadData(size_t address, bool software_read = false) override = 0;
	virtual void WriteData(size_t address, uint8_t value, bool software_write = false) override = 0;
	virtual bool HasExecutionControl() const = 0;
	virtual uint32_t ProgramCounter() const = 0;
	virtual DebugStop LastStop() const = 0;
	virtual bool Request(DebugCommand command, uint32_t address = 0) = 0;
	virtual bool Continue(bool honor_breakpoints) { return Request(DebugCommand::Continue); }
	virtual bool ConfigureExecutionBreakpoint(const ExecutionBreakpoint& breakpoint) = 0;
	virtual bool RemoveExecutionBreakpoint(uint32_t address) = 0;
	virtual std::vector<ExecutionBreakpoint> ExecutionBreakpoints() const = 0;
	virtual bool AddMemoryBreakpoint(const MemoryBreakpoint& breakpoint) = 0;
	virtual bool RemoveMemoryBreakpoint(uint32_t address, bool write) = 0;
	virtual std::vector<MemoryBreakpoint> MemoryBreakpoints() const = 0;
	virtual uint64_t MemoryBreakpointsVersion() const = 0;
	virtual std::vector<MemoryBreakpointHit> MemoryBreakpointHits(uint32_t address, bool write) const = 0;
	virtual bool ConfigureStackBreakpoint(uint8_t compare, uint32_t value) { return false; }
};

enum class CodePatch { Rejected, Unchanged, Changed };
struct CpuExecutionCounters {
	uint64_t instructions{}, cycles{}, native{};
};

class ICpuCore {
public:
	// As with the legacy Chipset API, callers serialize execution/debug/state
	// operations with Emulator::access_mx. Standalone cores keep their own locks.
	virtual ~ICpuCore() = default;
	virtual void SetupInternals() = 0;
	virtual void Shutdown() = 0;
	virtual void Reset() = 0;
	virtual void Break() = 0;
	// Budget uses Emulator::cycles units: nX-U8 chipset ticks, EPS source
	// clock cycles, T4x microseconds. Run preserves the legacy frame remainders
	// and stops when paused. U8 uses RunSlice's event-bounded idle advancement;
	// standalone cores retain their native frame/batch scheduling.
	virtual void Run(uint64_t budget) = 0;
	// Legacy explicit Tick: one U8 tick, one EPS frame, one T4x instruction.
	virtual void Tick() = 0;
	virtual bool Step(unsigned) { return false; }
	// Preserve the existing whole-machine payload and peripheral ordering.
	// Chipset still writes/validates the TI MathPrint chipset prefix.
	virtual void SaveState(std::ostream& stream) = 0;
	virtual void LoadState(std::istream& stream) = 0;
	virtual bool TransactionalState() const { return false; }
	virtual bool ResetBeforeStartup() const = 0;
	virtual void OnPauseChanged(bool) {}
	virtual bool ReloadRom(std::vector<uint8_t> data, std::string& error) = 0;
	// Byte addressing at the host boundary. Adapters own mapping/packing,
	// pause constraints, and any backend-specific invalidation.
	virtual CodePatch PatchCode(size_t address, std::span<const uint8_t> bytes) = 0;
	virtual CpuExecutionCounters ExecutionCounters() const = 0;
	virtual ICpuDebug& Debug() = 0;
	// Enabled is a user preference. Each engine can fall back at individual
	// instruction boundaries for debug events and unsupported opcodes.
	virtual bool SupportsJit() const { return false; }
	virtual void SetJitEnabled(bool) {}
};

std::unique_ptr<ICpuCore> MakeCpuCore(Chipset& chipset);

} // namespace casioemu
