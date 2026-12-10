#pragma once
#include "ICpuCore.hpp"
#include <deque>
#include <map>

namespace casioemu {
class CPU;
class Emulator;

// Instruction boundaries include an entire DSR prefix chain. All operations
// are serialized by Emulator::access_mx, like the rest of the U8 core.
class U8Debug final : public ICpuDebug {
    CPU& cpu;
    Emulator& emulator;
    DebugStop stop{};
    DebugCommand command = DebugCommand::Continue;
    std::map<uint32_t, ExecutionBreakpoint> execution;
    std::vector<MemoryBreakpoint> memory;
    std::deque<MemoryBreakpointHit> hits;
    uint64_t version = 0, instructions = 0;
    uint32_t instruction_pc = 0, target = 0, skip_address = 0;
    uint16_t target_sp = 0;
    uint8_t target_level = 0, stack_compare = 0;
    uint32_t stack_target = 0;
    bool skip_once = false, executing = false, called = false;
    bool tracking_stack = false, stack_active = false, honor_breakpoints = true;
    bool active = false;
    void Refresh();
    void Stop(DebugStopReason reason);
public:
    U8Debug(CPU& cpu, Emulator& emulator) : cpu(cpu), emulator(emulator) {}
    bool HasExecutionControl() const override { return true; }
    uint32_t ProgramCounter() const override;
    DebugStop LastStop() const override { return stop; }
    bool Request(DebugCommand command, uint32_t address = 0) override;
    bool Continue(bool honor) override;
    bool ConfigureExecutionBreakpoint(const ExecutionBreakpoint&) override;
    bool RemoveExecutionBreakpoint(uint32_t address) override;
    std::vector<ExecutionBreakpoint> ExecutionBreakpoints() const override;
    bool AddMemoryBreakpoint(const MemoryBreakpoint&) override;
    bool RemoveMemoryBreakpoint(uint32_t address, bool write) override;
    std::vector<MemoryBreakpoint> MemoryBreakpoints() const override { return memory; }
    uint64_t MemoryBreakpointsVersion() const override { return version; }
    std::vector<MemoryBreakpointHit> MemoryBreakpointHits(uint32_t address, bool write) const override;
    bool ConfigureStackBreakpoint(uint8_t compare, uint32_t value) override;
    uint16_t ReadCode(size_t address) override;
    uint8_t ReadData(size_t address, bool software = false) override;
    void WriteData(size_t address, uint8_t value, bool software = false) override;
    bool BeforeInstruction();
    void AfterInstruction(bool hook_break);
    void EndInstruction() { executing = false; }
    bool TracksMemory() const { return executing && honor_breakpoints && !memory.empty(); }
    void MemoryAccess(uint32_t address, uint8_t value, bool write);
    void OnCall(uint32_t return_address);
    void Reset();
    void OnResume();
    void SetStackTracking(bool enabled);
    bool StackTracking();
    bool NeedsBoundaryChecks() const { return active; }
    // Instructions completed. The JIT adds the instructions it ran natively;
    // it only runs while NeedsBoundaryChecks() is false.
    uint64_t& InstructionCounter() { return instructions; }
};
}
