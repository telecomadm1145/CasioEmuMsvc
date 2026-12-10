#include "U8Debug.hpp"
#include "CPU.hpp"
#include "Chipset.hpp"
#include "MMU.hpp"
#include "Emulator.hpp"
#include "Gui/Hooks.h"
#include <algorithm>

namespace casioemu {
uint32_t U8Debug::ProgramCounter() const { return uint32_t(cpu.reg_csr.raw) << 16 | cpu.reg_pc.raw; }
void U8Debug::Refresh() {
    active = stop.stopped() || command != DebugCommand::Continue || stack_compare ||
        (honor_breakpoints && (!execution.empty() || !memory.empty()));
}
void U8Debug::Stop(DebugStopReason reason) {
    stop = {reason, ProgramCounter(), instructions, emulator.chipset.GetScheduleStats().ticks + 1};
    command = DebugCommand::Continue;
    Refresh();
}
bool U8Debug::Continue(bool honor) {
    const bool skip = stop.reason == DebugStopReason::ExecutionBreakpoint && stop.program_counter == ProgramCounter();
    stop = {}; command = DebugCommand::Continue; honor_breakpoints = honor;
    skip_once = skip; skip_address = ProgramCounter();
    Refresh(); return true;
}
bool U8Debug::Request(DebugCommand next, uint32_t address) {
    if (next == DebugCommand::Continue) return Continue(true);
    if (next == DebugCommand::Cancel) { command = DebugCommand::Continue; Refresh(); return true; }
    if (next == DebugCommand::RunToAddress && (address > 0xffffff || (address & 1))) return false;
    if (next == DebugCommand::StepOut) {
        if (!StackTracking()) return false;
#ifdef DBG
        auto frames = cpu.stack.get_const();
        if (frames->empty() || frames->back().is_jump) return false;
        const auto& frame = frames->back();
        target = frame.lr_pushed ? frame.lr : uint32_t(cpu.reg_lcsr.raw) << 16 | cpu.reg_lr.raw;
        target_sp = frame.sp;
#else
        return false;
#endif
    }
    Continue(true);
    command = next; called = false;
    target_level = cpu.reg_psw.raw & CPU::PSW_ELEVEL;
    if (next == DebugCommand::RunToAddress) target = address;
    if (next == DebugCommand::StepOver) target_sp = cpu.reg_sp.raw;
    // Explicit stepping executes the current instruction even if it has a BP.
    skip_once = true; skip_address = ProgramCounter();
    Refresh(); return true;
}
bool U8Debug::BeforeInstruction() {
    if (stop.stopped()) { emulator.SetPaused(true); return false; }
    // Match Fetch's normalization before testing an execution breakpoint.
    cpu.reg_csr.raw &= cpu.impl_csr_mask;
    cpu.reg_pc.raw &= uint16_t(0xfffe);
    const auto pc = ProgramCounter();
    const bool skip = skip_once && skip_address == pc;
    skip_once = false;
    if (honor_breakpoints && !skip) {
        auto it = execution.find(pc);
        if (it != execution.end() && it->second.enabled && ++it->second.hit_count > it->second.skip_count) {
            Stop(DebugStopReason::ExecutionBreakpoint); emulator.SetPaused(true); return false;
        }
    }
    if (command == DebugCommand::RunToAddress && pc == target) {
        Stop(DebugStopReason::RunToAddress); emulator.SetPaused(true); return false;
    }
    instruction_pc = pc; executing = true;
    return true;
}
void U8Debug::AfterInstruction(bool hook_break) {
    executing = false;
    ++instructions;
    if (stop.stopped()) {
        stop.program_counter = ProgramCounter(); stop.instruction_count = instructions;
        // The chipset finishes this tick after the CPU instruction callback.
        stop.cycle_count = emulator.chipset.GetScheduleStats().ticks + 1;
    }
    else if (hook_break) Stop(DebugStopReason::Hook);
    else if (active) {
        const auto level = cpu.reg_psw.raw & CPU::PSW_ELEVEL;
        const bool returned = ProgramCounter() == target && cpu.reg_sp.raw == target_sp && level == target_level;
        if (command == DebugCommand::StepInto) Stop(DebugStopReason::Step);
        else if (command == DebugCommand::StepOver && (!called || returned)) Stop(DebugStopReason::StepOver);
        else if (command == DebugCommand::StepOut && returned) Stop(DebugStopReason::StepOut);
        else if (command == DebugCommand::RunToAddress && ProgramCounter() == target) Stop(DebugStopReason::RunToAddress);
        if (!stop.stopped() && stack_compare) {
            const auto v = cpu.reg_sp.raw;
            const bool matches = stack_compare == 1 ? v == stack_target : stack_compare == 2 ? v != stack_target :
                stack_compare == 3 ? v > stack_target : stack_compare == 4 ? v < stack_target :
                stack_compare == 5 ? v >= stack_target : v <= stack_target;
            if (matches) Stop(DebugStopReason::Hook);
        }
    }
    if (stop.stopped()) {
        stop.cycle_count = emulator.chipset.GetScheduleStats().ticks + 1;
        emulator.SetPaused(true);
    }
}
void U8Debug::OnCall(uint32_t return_address) {
    if (command == DebugCommand::StepOver && !called) { target = return_address; called = true; }
}
bool U8Debug::ConfigureExecutionBreakpoint(const ExecutionBreakpoint& bp) {
    if (bp.address > 0xffffff || (bp.address & 1)) return false;
    auto [it, inserted] = execution.try_emplace(bp.address, bp);
    if (!inserted) { it->second.enabled = bp.enabled; it->second.skip_count = bp.skip_count; }
    Refresh(); return true;
}
bool U8Debug::RemoveExecutionBreakpoint(uint32_t address) { const bool erased = execution.erase(address) != 0; Refresh(); return erased; }
std::vector<ExecutionBreakpoint> U8Debug::ExecutionBreakpoints() const {
    std::vector<ExecutionBreakpoint> result;
    for (const auto& [address, bp] : execution) result.push_back(bp);
    return result;
}
bool U8Debug::AddMemoryBreakpoint(const MemoryBreakpoint& bp) {
    if (bp.address > 0xffffff) return false;
    auto it = std::find_if(memory.begin(), memory.end(), [&](const auto& p) { return p.address == bp.address && p.write == bp.write; });
    if (it == memory.end()) memory.push_back(bp);
    else { const auto count = it->hit_count; *it = bp; it->hit_count = count; }
    ++version; Refresh(); return true;
}
bool U8Debug::RemoveMemoryBreakpoint(uint32_t address, bool write) {
    const auto before = memory.size();
    std::erase_if(memory, [&](const auto& bp) { return bp.address == address && bp.write == write; });
    ++version; Refresh(); return before != memory.size();
}
std::vector<MemoryBreakpointHit> U8Debug::MemoryBreakpointHits(uint32_t address, bool write) const {
    std::vector<MemoryBreakpointHit> result;
    for (const auto& hit : hits) if (hit.address == address && hit.write == write) result.push_back(hit);
    return result;
}
void U8Debug::MemoryAccess(uint32_t address, uint8_t value, bool write) {
    for (auto& bp : memory) {
        if (!bp.enabled || bp.address != address || bp.write != write ||
            (bp.compare_data && (value & bp.mask) != (bp.data & bp.mask))) continue;
        if (++bp.hit_count <= bp.skip_count) continue;
        MemoryBreakpointHit hit{instruction_pc, address, value, write, instructions + 1};
        hits.push_back(hit);
        if (hits.size() > 4096) hits.pop_front();
        if (bp.break_when_hit && !stop.stopped()) {
            Stop(DebugStopReason::MemoryBreakpoint);
            stop.memory_address = address; stop.memory_value = value; stop.memory_write = write;
        }
        // Inspection in an observer is not part of the guest instruction.
        // Do not retain a vector reference across a callback that may edit BPs.
        executing = false;
        try { RaiseEvent(on_core_memory_hit, emulator.chipset, hit); }
        catch (...) { executing = true; throw; }
        executing = true;
        return; // At most one configured point per (address, write).
    }
}
bool U8Debug::ConfigureStackBreakpoint(uint8_t compare, uint32_t value) {
    if (compare > 6 || value > 0xffff) return false;
    stack_compare = compare; stack_target = value; Refresh(); return true;
}
uint16_t U8Debug::ReadCode(size_t address) { return emulator.chipset.mmu.ReadCode(address); }
uint8_t U8Debug::ReadData(size_t address, bool software) { return emulator.chipset.mmu.ReadData(address, software); }
void U8Debug::WriteData(size_t address, uint8_t value, bool software) { emulator.chipset.mmu.WriteData(address, value, software); }
void U8Debug::Reset() {
    const bool interrupted_step = executing && command != DebugCommand::Continue;
    stop = {}; command = DebugCommand::Continue; skip_once = executing = called = false;
    instructions = 0; hits.clear(); honor_breakpoints = true; Refresh();
    if (interrupted_step) Stop(DebugStopReason::Break);
}
void U8Debug::OnResume() { if (stop.stopped()) Continue(true); }
void U8Debug::SetStackTracking(bool enabled) {
    tracking_stack = enabled;
    StackTracking();
}
bool U8Debug::StackTracking() {
    const bool enabled = tracking_stack || command != DebugCommand::Continue || stop.stopped() ||
        !execution.empty() || !memory.empty() || bool(on_call_function) ||
        bool(on_function_return) || HasCoreFunctionHooks();
    if (enabled != stack_active) {
        stack_active = enabled;
#ifdef DBG
        cpu.stack.get()->clear();
#endif
    }
    return enabled;
}
}
