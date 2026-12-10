// P4 debugger boundary checks use synthetic code/data, independent of a GUI.
#include "Chipset/CPU.hpp"
#include "Chipset/Chipset.hpp"
#include "Chipset/MMU.hpp"
#include "Emulator.hpp"
#include "ModelConfig.h"
#include "Ext/Random.hpp"
#include "Gui/Hooks.h"
#include <iostream>
#include <map>
#include <stdexcept>

namespace {
using namespace casioemu;
size_t checks = 0;
void Check(bool ok, const char* what) { ++checks; if (!ok) throw std::runtime_error(what); }
class Bus : public ICpuMemory {
public:
    std::map<size_t, uint16_t> code;
    std::map<size_t, uint8_t> data;
    size_t fetches = 0, reads = 0, writes = 0;
    uint16_t ReadCode(size_t address) override {
        ++fetches; const auto it = code.find(address); return it == code.end() ? 0xfe8f : it->second;
    }
    uint8_t ReadData(size_t address, bool) override { ++reads; return data[address]; }
    void WriteData(size_t address, uint8_t value, bool) override { ++writes; data[address] = value; }
};
class Harness {
public:
    Emulator& emu;
    CPU& cpu;
    ICpuDebug& debug;
    Bus bus;
    explicit Harness(Emulator& e) : emu(e), cpu(e.chipset.cpu), debug(e.chipset.Core().Debug()) {
        e.chipset.mmu.SetDebugMemory(&bus);
    }
    ~Harness() { emu.chipset.mmu.SetDebugMemory(nullptr); }
    void Start(std::initializer_list<uint16_t> words) {
        on_instruction = nullptr; on_core_instruction = nullptr; on_core_memory_hit = nullptr;
        on_core_function = nullptr; on_call_function = nullptr; on_function_return = nullptr;
        for (const auto& p : debug.ExecutionBreakpoints()) debug.RemoveExecutionBreakpoint(p.address);
        for (const auto& p : debug.MemoryBreakpoints()) debug.RemoveMemoryBreakpoint(p.address, p.write);
        debug.ConfigureStackBreakpoint(0, 0);
        cpu.Debug().Reset(); cpu.Debug().SetStackTracking(true);
        cpu.stack.get()->clear();
        U8State state{}; state.pc = 0x100; state.sp = 0x9000; state.fetch_addition = 2; state.cpu_run_stat = true;
        cpu.RestoreState(state);
        emu.SetPaused(false);
        bus = {};
        size_t address = 0x100; for (auto word : words) { bus.code[address] = word; address += 2; }
    }
    void Next(unsigned limit = 1) { while (limit-- && !emu.GetPaused()) cpu.Next(); }
    void Request(DebugCommand c, uint32_t address = 0) {
        Check(debug.Request(c, address), "debug command rejected"); emu.SetPaused(false);
    }
    void Stopped(DebugStopReason reason, uint32_t pc, uint64_t count) {
        const auto stop = debug.LastStop();
        Check(emu.GetPaused() && stop.reason == reason, "wrong debugger stop reason");
        Check(stop.program_counter == pc && debug.ProgramCounter() == pc, "wrong debugger stop PC");
        Check(stop.instruction_count == count, "wrong debugger instruction count");
    }
};

void Boundaries(Harness& h) {
    auto& d = h.debug;
    h.Start({0xfe8f});
    Check(d.HasExecutionControl(), "missing U8 execution control");
    Check(!d.ConfigureExecutionBreakpoint({0x101}) && !d.ConfigureExecutionBreakpoint({0x1000000}), "invalid execution BP accepted");
    Check(!d.Request(DebugCommand::RunToAddress, 0x101) && !d.AddMemoryBreakpoint({0x1000000}), "invalid debug address accepted");
    Check(!d.Request(DebugCommand::StepOut), "step out accepted without a frame");
    h.Request(DebugCommand::StepInto); h.Next(10); h.Stopped(DebugStopReason::Step, 0x102, 1);
    h.Start({0xe301, 0xfe9f, 0xfe8f});
    h.Request(DebugCommand::StepInto); h.Next(10); h.Stopped(DebugStopReason::Step, 0x106, 1);
    Check(h.bus.fetches == 3 && h.cpu.reg_dsr.raw == 0, "DSR chain split by stepping");
    h.Start({0xe3a5, 0xf000, 0x200});
    h.bus.code[0x200] = 0xfe8f;
    h.Request(DebugCommand::StepInto); h.Next(10); h.Stopped(DebugStopReason::Step, 0x200, 1);
    Check(h.bus.fetches == 3, "long immediate fetched outside instruction");
    h.Start({0xfe8f}); d.ConfigureExecutionBreakpoint({0x100});
    h.Next(); h.Stopped(DebugStopReason::ExecutionBreakpoint, 0x100, 0);
    Check(h.bus.fetches == 0, "execution breakpoint fetched/executed its instruction");
    h.Request(DebugCommand::Continue); h.Next(); Check(!h.emu.GetPaused() && d.ProgramCounter() == 0x102, "continue retriggered current breakpoint");
    h.cpu.reg_pc = 0x100; h.Next(); h.Stopped(DebugStopReason::ExecutionBreakpoint, 0x100, 1);
    h.Request(DebugCommand::StepInto); h.Next(); h.Stopped(DebugStopReason::Step, 0x102, 2);
    h.Start({0xfe8f}); h.cpu.reg_pc = 0x101; h.cpu.reg_csr = uint16_t(~h.cpu.impl_csr_mask);
    d.ConfigureExecutionBreakpoint({0x100}); h.Next(); h.Stopped(DebugStopReason::ExecutionBreakpoint, 0x100, 0);
    Check(h.bus.fetches == 0, "normalized execution breakpoint fetched code");
    h.Start({0xf000, 0x100});
    ExecutionBreakpoint bp{0x100}; bp.skip_count = 2; d.ConfigureExecutionBreakpoint(bp);
    h.Next(10); h.Stopped(DebugStopReason::ExecutionBreakpoint, 0x100, 2);
    Check(d.ExecutionBreakpoints()[0].hit_count == 3, "execution skip/hit counter mismatch");
    bp.enabled = false; d.ConfigureExecutionBreakpoint(bp);
    h.Request(DebugCommand::Continue); h.Next(5); Check(!h.emu.GetPaused(), "disabled execution BP fired");
    bp.enabled = true; d.ConfigureExecutionBreakpoint(bp);
    Check(d.ExecutionBreakpoints()[0].hit_count == 3, "execution edit reset hits");
    d.Continue(false); h.Next(5); Check(!h.emu.GetPaused(), "free run honored execution BP");
    h.Start({0xfe8f, 0xfe8f, 0xfe8f});
    h.Request(DebugCommand::RunToAddress, 0x104); h.Next(10); h.Stopped(DebugStopReason::RunToAddress, 0x104, 2);
    h.Request(DebugCommand::RunToAddress, 0x104); h.Next(); h.Stopped(DebugStopReason::RunToAddress, 0x104, 2);
    h.Start({0xfe8f}); h.Request(DebugCommand::StepInto); d.Request(DebugCommand::Cancel); h.Next(4);
    Check(!h.emu.GetPaused(), "cancel did not cancel stepping");
    h.Start({0xfe8f}); Check(d.ConfigureStackBreakpoint(1, 0x9000), "SP breakpoint rejected");
    h.Next(4); h.Stopped(DebugStopReason::Hook, 0x102, 1);
    h.Start({0xfe8f});
    unsigned legacy = 0, common = 0;
    on_instruction = [&](CPU&, InstructionEventArgs& e) { ++legacy; Check(e.pc_before == 0x100, "legacy instruction boundary changed"); };
    on_core_instruction = [&](Chipset&, InstructionEventArgs& e) { ++common; e.should_break = true; };
    h.Next(3); h.Stopped(DebugStopReason::Hook, 0x102, 1);
    Check(legacy == 1 && common == 1, "shared/legacy hook delivered more than once");
    h.Start({0xfe8f}); h.cpu.cpu_run_stat = false; h.Request(DebugCommand::StepInto); h.Next(5);
    Check(!h.emu.GetPaused() && h.bus.fetches == 0, "stopped CPU executed debugger step");
    h.cpu.cpu_run_stat = true; h.Next(); h.Stopped(DebugStopReason::Step, 0x102, 1);
}

void Calls(Harness& h) {
    // DSR:BL, PUSH LR, nested indirect BL, RT, POP PC. A step-over must
    // survive nested calls and stop after the return, with the original SP.
    h.Start({0xe301, 0xf001, 0x200, 0xfe8f});
    h.bus.code[0x200] = 0xf8ce; // PUSH LR
    h.bus.code[0x202] = 0xf023; // BL ER2
    h.bus.code[0x204] = 0xf28e; // POP PC (large model also pops CSR)
    h.bus.code[0x300] = 0xfe1f; // RT
    h.cpu.reg_r[2] = 0; h.cpu.reg_r[3] = 3;
    h.Request(DebugCommand::StepOver); h.Next(20); h.Stopped(DebugStopReason::StepOver, 0x106, 5);
    Check(h.cpu.reg_sp.raw == 0x9000, "step over failed to restore SP");
    Check(h.bus.reads == 4, "debug stack tracking issued extra guest reads");
    h.Start({0xf001, 0x200}); h.bus.code[0x200] = 0xfe8f; h.bus.code[0x202] = 0xfe1f;
    h.Next(); h.Request(DebugCommand::StepOut); h.Next(20); h.Stopped(DebugStopReason::StepOut, 0x104, 3);
    h.Start({0xf001, 0x200}); h.bus.code[0x200] = 0xfe1f;
    h.debug.ConfigureExecutionBreakpoint({0x200}); h.Request(DebugCommand::StepOver); h.Next(20);
    h.Stopped(DebugStopReason::ExecutionBreakpoint, 0x200, 1);
    h.Start({0xfe8f}); h.Request(DebugCommand::StepOver); h.Next(10); h.Stopped(DebugStopReason::StepOver, 0x102, 1);
    // Interrupt entry changes PC before the CPU's boundary check. Step-over
    // must ignore a coincident target PC at a different exception level.
    h.Start({0xf001, 0x200}); h.bus.code[0x200] = 0xfe1f;
    h.Request(DebugCommand::StepOver); h.Next();
    h.cpu.Raise(1, 3); h.bus.code[0x104] = 0xfe8f;
    h.cpu.reg_pc = 0x104; h.Next(); Check(!h.emu.GetPaused(), "step over stopped inside interrupt");
    h.cpu.reg_pc = 0x200; h.cpu.reg_psw = 0; h.Next(); h.Stopped(DebugStopReason::StepOver, 0x104, 3);
    // With no stack consumers, calls do not take the legacy stack lock.
    h.Start({0xf001, 0x200}); h.cpu.Debug().SetStackTracking(false); h.Next();
    Check(h.cpu.stack.get_const()->empty(), "cold path tracked debug stack");
    h.Start({0xf001, 0x200}); h.bus.code[0x200] = 0xfe1f;
    unsigned calls = 0, returns = 0;
    const auto token = SubscribeCoreFunction([&](Chipset&, const StandaloneFunctionEventArgs&, bool call) { if (call) ++calls; else ++returns; });
    h.Next(2); UnsubscribeCoreFunction(token);
    Check(calls == 1 && returns == 1 && !HasCoreFunctionHooks(), "function hook subscription lifecycle failed");
    // Native clients need no GUI window or function observer to step into a
    // call and then step out again. An active debug command is a stack consumer.
    h.Start({0xf001, 0x200}); h.bus.code[0x200] = 0xfe1f;
    h.cpu.Debug().SetStackTracking(false);
    h.Request(DebugCommand::StepInto); h.Next(); h.Stopped(DebugStopReason::Step, 0x200, 1);
    h.Request(DebugCommand::StepOut); h.Next(); h.Stopped(DebugStopReason::StepOut, 0x104, 2);
}

void Memory(Harness& h) {
    h.Start({0x9010, 0x8000, 0x9011, 0x8001}); // load/store byte R0, direct
    MemoryBreakpoint read{0x8000}; read.compare_data = true; read.data = 0xa0; read.mask = 0xf0;
    Check(h.debug.AddMemoryBreakpoint(read), "read watchpoint rejected"); h.bus.data[0x8000] = 0xa5;
    h.Next(10); h.Stopped(DebugStopReason::MemoryBreakpoint, 0x104, 1);
    auto stop = h.debug.LastStop();
    Check(stop.memory_value == 0xa5 && !stop.memory_write && h.cpu.reg_r[0].raw == 0xa5 && h.bus.reads == 1, "read watchpoint lost data or repeated access");
    Check(h.debug.MemoryBreakpointHits(0x8000, false)[0].program_counter == 0x100, "watchpoint PC is not instruction start");
    MemoryBreakpoint write{0x8001}; write.write = true; h.debug.AddMemoryBreakpoint(write);
    h.Request(DebugCommand::Continue); h.Next(10); h.Stopped(DebugStopReason::MemoryBreakpoint, 0x108, 2);
    Check(h.bus.data[0x8001] == 0xa5 && h.bus.writes == 1 && h.debug.LastStop().memory_write, "write watchpoint stopped before completing store");
    h.Start({0x9012, 0x8000}); // word load; complete all bytes after first hit
    h.bus.data[0x8000] = 0x12; h.bus.data[0x8001] = 0x34;
    h.debug.AddMemoryBreakpoint(MemoryBreakpoint{0x8000}); h.Next(10);
    h.Stopped(DebugStopReason::MemoryBreakpoint, 0x104, 1);
    Check(h.bus.reads == 2 && h.cpu.reg_r[0].raw == 0x12 && h.cpu.reg_r[1].raw == 0x34, "multi-byte instruction split by watchpoint");
    h.Start({0xf000, 0x100}); // monitor-only & hit/skip counters, bounded history
    MemoryBreakpoint monitor{0x8000}; monitor.break_when_hit = false; monitor.skip_count = 2;
    h.debug.AddMemoryBreakpoint(monitor);
    for (unsigned i = 0; i < 4100; ++i) {
        h.bus.code[0x100] = 0x9010; h.bus.code[0x102] = 0x8000;
        h.cpu.reg_pc = 0x100; h.Next();
    }
    Check(!h.emu.GetPaused() && h.debug.MemoryBreakpoints()[0].hit_count == 4100, "monitor/skip count failed");
    Check(h.debug.MemoryBreakpointHits(0x8000, false).size() == 4096, "watchpoint history unbounded");
    monitor.enabled = false; h.debug.AddMemoryBreakpoint(monitor);
    Check(h.debug.MemoryBreakpoints()[0].hit_count == 4100, "watchpoint edit reset hit counter");
    const auto version = h.debug.MemoryBreakpointsVersion();
    Check(h.debug.RemoveMemoryBreakpoint(0x8000, false) && h.debug.MemoryBreakpointsVersion() > version, "watchpoint removal/version failed");
    h.Start({0x9010, 0x8000}); h.debug.AddMemoryBreakpoint(MemoryBreakpoint{0x8000});
    h.debug.ReadData(0x8000, false); h.debug.WriteData(0x8000, 0x55, false);
    Check(h.debug.MemoryBreakpoints()[0].hit_count == 0, "debugger inspection triggered CPU watchpoint");
    h.debug.Continue(false); h.Next(); Check(!h.emu.GetPaused(), "free run honored memory watchpoint");
    h.Start({0x9010, 0x8000}); h.debug.AddMemoryBreakpoint(MemoryBreakpoint{0x8000});
    h.cpu.Debug().Reset(); h.Next(); h.Stopped(DebugStopReason::MemoryBreakpoint, 0x104, 1);
    Check(h.debug.MemoryBreakpoints().size() == 1, "reset discarded breakpoint configuration");
}

void NativeBusAndSlices(Harness& h) {
    auto& chip = h.emu.chipset;
    const auto saved_rom = chip.rom_data;
    const auto program = [&](std::initializer_list<uint16_t> words) {
        size_t address = 0x100;
        for (auto word : words) { chip.rom_data[address++] = uint8_t(word); chip.rom_data[address++] = uint8_t(word >> 8); }
    };
    // Exercise the real MMU, including DSR resolution and hook overrides. A
    // synthetic bus alone would miss this part of the watchpoint integration.
    h.Start({}); chip.mmu.SetDebugMemory(nullptr);
    program({0xe301, 0x9010, 0});
    MemoryBreakpoint bp{0x10000}; bp.compare_data = true; bp.data = 0x5a;
    h.debug.AddMemoryBreakpoint(bp);
    unsigned reads = 0;
    on_core_memory_read = [&](Chipset&, MemoryEventArgs& event) {
        if (event.offset == 0x10000) { ++reads; event.value = 0x5a; event.handled = true; }
    };
    h.Next(10); h.Stopped(DebugStopReason::MemoryBreakpoint, 0x106, 1);
    Check(reads == 1 && h.cpu.reg_r[0].raw == 0x5a && h.debug.LastStop().memory_address == 0x10000,
        "real MMU DSR/read override/watchpoint integration failed");
    on_core_memory_read = nullptr;
    chip.mmu.SetDebugMemory(&h.bus); h.Start({}); chip.mmu.SetDebugMemory(nullptr);
    program({0x9011, 0x9000}); h.cpu.reg_r[0] = 0xa5;
    const auto old = h.debug.ReadData(0x9000);
    bp = MemoryBreakpoint{0x9000}; bp.write = true; h.debug.AddMemoryBreakpoint(bp);
    on_core_memory_write = [](Chipset&, MemoryEventArgs& event) { if (event.offset == 0x9000) event.handled = true; };
    h.Next(10); h.Stopped(DebugStopReason::MemoryBreakpoint, 0x104, 1);
    Check(h.debug.ReadData(0x9000) == old && h.debug.LastStop().memory_value == 0xa5,
        "handled write did not retain attempted CPU access in debugger");
    on_core_memory_write = nullptr;
    chip.mmu.SetDebugMemory(&h.bus); h.Start({}); chip.mmu.SetDebugMemory(nullptr);
    program({0xfe8f}); bp = MemoryBreakpoint{0x9000}; h.debug.AddMemoryBreakpoint(bp);
    on_core_instruction = [&](Chipset&, InstructionEventArgs& event) {
        chip.mmu.ReadData(0x9000); // A hook's inspection is not a guest load.
        event.should_break = true;
    };
    h.Next(); h.Stopped(DebugStopReason::Hook, 0x102, 1);
    Check(h.debug.MemoryBreakpoints()[0].hit_count == 0, "instruction hook inspection triggered guest watchpoint");
    on_core_instruction = nullptr;
    chip.mmu.SetDebugMemory(&h.bus);
    for (auto scheduler : {Chipset::Scheduler::Tick, Chipset::Scheduler::Events}) {
        h.Start({0xfe8f}); chip.SetScheduler(scheduler); chip.run_mode = Chipset::RM_RUN;
        h.Request(DebugCommand::StepInto);
        const auto before = chip.GetScheduleStats().ticks;
        const auto consumed = chip.RunSlice(4096);
        h.Stopped(DebugStopReason::Step, 0x102, 1);
        Check(consumed > 0 && consumed < 4096 && chip.GetScheduleStats().ticks - before == consumed &&
            h.debug.LastStop().cycle_count == before + consumed, "slice charged budget past debugger stop");
        h.Start({0xfe8f}); h.debug.ConfigureExecutionBreakpoint({0x100});
        const auto entry = chip.GetScheduleStats().ticks;
        const auto used = chip.RunSlice(4096);
        h.Stopped(DebugStopReason::ExecutionBreakpoint, 0x100, 0);
        Check(h.bus.fetches == 0 && used && used < 4096 && h.debug.LastStop().cycle_count == entry + used,
            "entry breakpoint fetched code or charged the wrong tick");
    }
    chip.rom_data = saved_rom;
}
}

int CheckU8Debug(const std::string& directory) {
    ModelInfo model{}; std::string error;
    Check(LoadModelInfoFromFolder(directory, model, nullptr, &error), "cannot load debugger test model");
    Check(model.hardware_id == HW_CLASSWIZ_II, "debug-check requires a CWII model");
    util::Random::seed(0x5034);
    Emulator emu(model, false, true, directory);
    emu.chipset.Run(256); // Settle the initial reset before synthetic states.
    Harness h(emu);
    for (auto engine : {CPU::Interpreter::Reference, CPU::Interpreter::Predecoded}) {
        h.cpu.SetInterpreter(engine);
        Boundaries(h); Calls(h); Memory(h); NativeBusAndSlices(h);
        h.Start({0xffff}); h.cpu.reg_psw = 2; // BRK at ELEVEL 2 resets the machine.
        h.Request(DebugCommand::StepInto); h.Next(); h.Stopped(DebugStopReason::Break, 0x102, 1);
        h.emu.SetPaused(false); h.cpu.cpu_run_stat = false;
        h.emu.chipset.RunSlice(4096); // Accept the reset before the next engine.
    }
    h.Start({0xfe8f}); h.cpu.Debug().SetStackTracking(false);
    Check(!on_instruction && !on_core_instruction && !h.cpu.Debug().NeedsBoundaryChecks(), "cold path has debugger callback/checks");
    std::cout << "U8 debugger checks passed: " << checks << " assertions (both interpreters)\n";
    return 0;
}
