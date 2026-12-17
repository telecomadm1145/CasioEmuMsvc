// Differential tests execute the public machine adapters, not a second ALU
// model. No emulator installation, downloaded ROM or calculator model needed.
#include "Chipset/ePSCpu.h"
#include "Chipset/T4xCore.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace {
using namespace casioemu;
using Bytes = std::vector<uint8_t>;
using Words = std::vector<uint16_t>;
using Events = std::vector<std::tuple<char, uint32_t, uint32_t, uint32_t>>;

std::string context;
uint64_t checks;
bool all_encodings;
void Expect(bool ok, const std::string& what) {
	if (!ok) throw std::runtime_error(context + ": " + what);
}
std::string Hex(unsigned value) {
	std::ostringstream out;
	out << "0x" << std::hex << value;
	return out.str();
}
Bytes Pack(const Words& words) {
	Bytes out;
	out.reserve(words.size() * 2);
	for (auto w : words) {
		out.push_back(uint8_t(w));
		out.push_back(uint8_t(w >> 8));
	}
	return out;
}
template<class Core> std::string Save(const Core& core) {
	std::ostringstream out;
	core.SaveState(out);
	return out.str();
}
template<class Core> void Load(Core& core, const std::string& data) {
	std::istringstream in(data);
	core.LoadState(in);
}
auto StopFields(const DebugStop& s) {
	return std::make_tuple(s.reason, s.program_counter, s.instruction_count, s.cycle_count,
		s.memory_address, s.memory_value, s.memory_write);
}
template<class Core>
void Match(const Core& ref, const Core& jit) {
	const auto a = Save(ref), b = Save(jit);
	if (a != b) {
		const auto k = size_t(std::mismatch(a.begin(), a.end(), b.begin(), b.end()).first - a.begin());
		Expect(false, "snapshot byte " + Hex(unsigned(k)) +
			(k < a.size() && k < b.size() ? ": expected " + Hex(uint8_t(a[k])) + " got " + Hex(uint8_t(b[k])) :
				" (different size)") + "; PCs " + Hex(ref.ProgramCounter()) + "/" + Hex(jit.ProgramCounter()));
	}
	Expect(StopFields(ref.LastDebugStop()) == StopFields(jit.LastDebugStop()), "debugger stop");
	if constexpr (std::is_same_v<Core, ePSCPU>) {
		// The ePS adapter's cycle and instruction totals are not in its C snapshot.
		const auto x = ref.DebugSnapshot(), y = jit.DebugSnapshot();
		Expect(x.cycle_count == y.cycle_count && x.instruction_count == y.instruction_count, "cycle/instruction counters");
		Expect(x.program_counter == y.program_counter && x.stack_pointer == y.stack_pointer &&
			x.registers == y.registers && x.wbk_registers == y.wbk_registers && x.stack == y.stack, "CPU/debug state");
	}
	++checks;
}
template<class Core> struct Pair {
	// Keep the two T4x ROM arrays off small Windows thread stacks.
	std::unique_ptr<Core> a, b;
	Core& ref;
	Core& jit;
	template<class... Args> explicit Pair(Args... args)
		: a(std::make_unique<Core>(args...)), b(std::make_unique<Core>(args...)), ref(*a), jit(*b) {
		ref.SetJitEnabled(false);
		jit.SetJitEnabled(true);
	}
	template<class F> void Both(F f) { f(ref); f(jit); }
	void Check() const { Match(ref, jit); }
	uint64_t Native() const { return jit.JitStats().native_instructions; }
	void Report(const char* name) const {
		Check();
		const auto st = jit.JitStats();
		Expect(st.compile_failures == 0, "native compilation failure");
		Expect(ref.JitStats().native_instructions == 0, "reference unexpectedly executed JIT code");
		if (StandaloneJit::Supported())
			Expect(st.native_instructions && st.blocks && st.interpreted && st.code_bytes, "native/fallback path not exercised");
		else
			Expect(!st.native_instructions && !st.blocks, "unexpected code in interpreter build");
		std::cout << name << " matched; blocks=" << st.blocks << " bytes=" << st.code_bytes
			<< " native=" << st.native_instructions << " interpreter=" << st.interpreted
			<< " flushes=" << st.flushes << " errors=" << st.compile_failures << std::endl;
	}
};
template<class F> double Time(F f) {
	const auto start = std::chrono::steady_clock::now();
	f();
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
template<class Core, class F> void Benchmark(Pair<Core>& pair, const char* name, F run) {
	pair.Both(run);
	pair.Check();
	double ref = 1e9, jit = 1e9;
	const auto before = pair.Native();
	for (int i = 0; i < 3; ++i) {
		// Same number of instructions and final state, steady state only.
		ref = std::min(ref, Time([&] { run(pair.ref); }));
		jit = std::min(jit, Time([&] { run(pair.jit); }));
		pair.Check();
	}
	std::cout << name << " synthetic steady-state best of 3 (lower is better): "
		<< std::fixed << std::setprecision(3) << "interp=" << ref * 1e3 << "ms jit="
		<< jit * 1e3 << "ms ratio=" << ref / jit << "x native=" << pair.Native() - before << std::endl;
}

uint16_t T4Word(std::mt19937& rng, unsigned op) {
	const unsigned x = rng() & 1023;
	switch (op) {
	case 0: return uint16_t(x & 0x200 ? 0x200 | (x & 0xff) : (x & 63));
	case 1: return uint16_t(0x600 | (x & 511));
	case 2: case 5: return uint16_t((op << 10) | (x & 0x2ff));
	case 14: case 15: case 20: return uint16_t((op << 10) | (x & 127));
	default: return uint16_t((op << 10) | x);
	}
}
void CheckT4x(uint32_t seed, unsigned iterations, bool bench) {
	context = "T4x";
	std::mt19937 rng(seed);
	Pair<T4xCore> p;
	const std::vector<unsigned> ops{0, 1, 2, 3, 5, 8, 9, 12, 13, 14, 15, 16, 17, 18, 19,
		20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 32, 33, 34, 35,
		44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63};
	Words words(65536);
	for (size_t k = 0; k < words.size(); ++k) words[k] = T4Word(rng, ops[k % ops.size()]);
	// Force every shift count, carry/borrow, the page-register latch and PC wrap.
	words[65535] = 0x4091;
	words[65534] = 0xf123;
	// Independent encodings, in architectural order. The production
	// translator is not consulted to decide what the test expects to run.
	Words cases{65535, 65534};
	if (all_encodings) {
		for (unsigned op : ops) for (unsigned value = 0; value < 1024; ++value) {
			if (op == 0 && !(value < 64 || (value >= 512 && value < 768))) continue;
			if (op == 1 && value < 512) continue;
			if ((op == 2 || op == 5) && (value & 256)) continue;
			if ((op == 14 || op == 15 || op == 20) && value >= 128) continue;
			const auto address = uint16_t(cases.size() - 2);
			words[address] = uint16_t(op << 10 | value);
			cases.push_back(address);
		}
		std::cout << "T4x native encoding sweep: " << cases.size() - 2 << " words" << std::endl;
	} else {
		for (unsigned i = 0; i < iterations + ops.size() * 4; ++i) cases.push_back(uint16_t(i % 8192));
	}
	const auto program = Pack(words);
	p.Both([&](T4xCore& c) { Expect(c.LoadRom(program), "LoadRom"); });
	T4xCore::State s;
	for (auto& x : s.work) x = uint8_t(rng() & 15);
	for (auto& x : s.data) x = uint8_t(rng());
	for (auto& x : s.lcd) x = uint8_t(rng());
	for (size_t i = 0; i < cases.size(); ++i) {
		s.pc = cases[i];
		context = "T4x case " + std::to_string(i) + " opcode " + Hex(words[s.pc]);
		const auto before = p.Native();
		for (unsigned rep = 0; rep < 6; ++rep) {
			for (auto& x : s.reg) x = uint8_t(rng() & 15);
			s.page_written = bool(rep & 1);
			if (rep == 5) { s.reg[0] = 8; s.reg[2] = 10; s.reg[3] = 8; s.reg[22] = 0; }
			p.Both([&](T4xCore& c) { c.Restore(s); c.RunBatch(1); });
			p.Check();
			if (rep == 5 && StandaloneJit::Supported())
				Expect(p.Native() > before, "opcode never executed natively");
		}
	}
	// Exercise multi-op blocks with changing WRAM banks, overlapping cells,
	// dependencies, page jumps and one- to 31-instruction caller budgets.
	const auto n = std::min(1600u, 40u + iterations / 4);
	for (unsigned i = 0; i < n; ++i) {
		const auto start = i * 32;
		for (unsigned j = 0; j < 31; ++j) words[start + j] = T4Word(rng, ops[1 + rng() % 28]);
		words[start + 31] = 0xf000;
	}
	words[65534] = 0x5072; words[65535] = 0xf001; // WR r7,2; JMP -> 2001
	const auto chains = Pack(words);
	p.Both([&](T4xCore& c) { Expect(c.LoadRom(chains), "chain image"); });
	for (unsigned i = 0; i <= n; ++i) {
		s.pc = uint16_t(i == n ? 65534 : i * 32);
		context = "T4x block at " + Hex(s.pc);
		for (unsigned rep = 0; rep < 10; ++rep) {
			for (auto& x : s.reg) x = uint8_t(rng() & 15);
			const auto budget = i == n ? 2u : rep < 5 ? 31u : unsigned(rng() % 32);
			p.Both([&](T4xCore& c) { c.Restore(s); c.RunBatch(budget, 617); });
			p.Check();
		}
	}
	Expect(p.ref.ProgramCounter() == 0x2001, "page latch fixture");

	const Words loop{0x5008, 0x502a, 0x5038, 0x5011, 0x4091, 0x3c10, 0x0801, 0x3840, 0xf004};
	const auto load = [&](const Words& w) {
		const auto bytes = Pack(w);
		p.Both([&](T4xCore& c) { Expect(c.LoadRom(bytes), "loop image"); });
	};
	context = "T4x code change / reset / timer";
	load(loop);
	p.Both([](T4xCore& c) { c.RunBatch(1000); });
	p.Check();
	auto saved = Save(p.ref);
	auto flushes = p.jit.JitStats().flushes;
	p.Both([&](T4xCore& c) { c.WriteCodeByte(8, 0x93); c.RunBatch(79); });
	p.Check();
	p.Both([&](T4xCore& c) { c.WriteCodeWord(6, 0x0807); c.RunBatch(101); });
	p.Check();
	if (StandaloneJit::Supported()) Expect(p.jit.JitStats().flushes >= flushes + 2, "stale translations");
	flushes = p.jit.JitStats().flushes;
	p.Both([](T4xCore& c) {
		for (unsigned i = 0; i < 512; ++i) c.WriteCodeByte(8192 + i, uint8_t(i + 1));
	});
	if (StandaloneJit::Supported()) Expect(p.jit.JitStats().flushes == flushes + 1, "redundant bulk invalidations");
	p.Both([&](T4xCore& c) { Load(c, saved); c.RunBatch(1234); c.AdvanceTime(500); });
	p.Check();
	load(loop);
	p.Both([](T4xCore& c) { c.RunBatch(400); c.Reset(); c.RunBatch(333, 23); });
	p.Check();
	s = {};
	s.pending = 8; s.timer_enabled[1] = s.timers = true; s.timer_remaining[1] = 1;
	Events events[2];
	p.Both([&](T4xCore& c) {
		auto& log = events[&c == &p.jit];
		c.Restore(s);
		c.SetDebugHooks({}, {}, [&](uint8_t irq) { log.emplace_back('I', irq, 0, 0); return false; });
		c.RunBatch(1, 9);
		c.Key(0x12, true);
		c.RunBatch(11);
		c.Key(0x12, false);
		c.SetDebugHooks({}, {}, {});
	});
	p.Check();
	Expect(!events[0].empty() && events[0] == events[1], "interrupt sequence");
	context = "T4x breakpoints and observer order";
	load(loop);
	p.Both([&](T4xCore& c) {
		c.RunBatch(325);
		auto& log = events[&c == &p.jit];
		log.clear();
		c.SetDebugHooks([&](uint32_t pc, uint32_t next, uint8_t sp) {
			log.emplace_back('P', pc, next, sp); return false;
		}, [&](uint32_t address, uint8_t& value, bool write) {
			log.emplace_back(write ? 'W' : 'R', address, value, 0);
			if (!write && address == 1) { value = 7; return true; }
			return write && address == 4;
		}, {});
		c.RunBatch(19);
		c.SetDebugHooks({}, {}, {});
		c.AddExecutionBreakpoint(6);
		c.RunBatch(40);
	});
	p.Check();
	Expect(!events[0].empty() && events[0] == events[1], "instruction / memory hook sequence");
	Expect(p.ref.LastDebugStop().reason == DebugStopReason::ExecutionBreakpoint, "execution stop");
	p.Both([](T4xCore& c) {
		c.ClearExecutionBreakpoints();
		c.RequestContinue();
		Expect(c.AddMemoryBreakpoint({0x38a, true}), "watchpoint install");
		c.RunBatch(40);
	});
	p.Check();
	Expect(p.ref.LastDebugStop().reason == DebugStopReason::MemoryBreakpoint, "write stop");
	p.Both([](T4xCore& c) { c.ClearMemoryBreakpoints(); c.Step(); });
	p.Check();
	context = "T4x fallback: call / return, halt, unsupported instruction";
	load({0x9003, 0x0080, 0, 0x4091, 0x0300});
	p.Both([](T4xCore& c) { c.RunBatch(32); });
	p.Check();
	load({0x4091, 0x0100});
	for (unsigned i = 0; i < 8; ++i) {
		p.Both([](T4xCore& c) {
			c.Reset();
			bool threw = false;
			try { c.RunBatch(4); } catch (const std::runtime_error&) { threw = true; }
			Expect(threw && c.ProgramCounter() == 1, "incorrect exception boundary");
		});
		p.Check();
	}
	load(loop);
	if (bench) Benchmark(p, "T4x", [](T4xCore& c) { c.RunBatch(2000000); });
	p.Report("T4x");
}

void CheckEpsVariant(EpsVariant variant, const char* name, uint32_t seed, unsigned iterations, bool bench) {
	context = name;
	std::mt19937 rng(seed);
	Pair<ePSCPU> p(variant);
	Bytes program(2 * 96 * 1024);
	p.Both([&](ePSCPU& c) {
		Expect(c.LoadRom(program, Eps6800RomFormat::PackedLittleEndian), "LoadRom");
		c.Reset();
	});
	auto ops = Words{0, 1, 0x20, 0x21, 0xc000, 0xdfff};
	for (unsigned op = 1; op <= 0x7f; ++op) {
		if ((op <= 0x2a && op != 0x27) || op >= 0x4f)
			ops.push_back(uint16_t(op << 8 | 0x80 | (rng() & 127)));
		if (op >= 0x40 && op <= 0x4e) {
			ops.push_back(uint16_t(op << 8 | 0xff));
			ops.push_back(uint16_t(op << 8));
		}
	}
	const auto count = ops.size();
	if (all_encodings) {
		ops = {0, 1, 0x20, 0x21};
		for (unsigned w = 0xc000; w <= 0xdfff; ++w) ops.push_back(uint16_t(w));
		for (unsigned w = 0x4000; w < 0x4f00; ++w) ops.push_back(uint16_t(w));
		for (unsigned op = 1; op <= 0x7f; ++op) {
			if (op == 0x27 || (op > 0x2a && op < 0x4f)) continue;
			for (unsigned addr = 128; addr <= 255; ++addr) ops.push_back(uint16_t(op << 8 | addr));
		}
		std::cout << name << " native encoding sweep: " << ops.size() << " words" << std::endl;
	} else for (unsigned i = 0; i < iterations; ++i) {
		const auto base = ops[rng() % count];
		const auto mask = base >= 0xc000 ? 0x1fff : base < 256 ? 0 : base >= 0x4000 && base < 0x4f00 ? 255 : 127;
		ops.push_back(uint16_t((base & ~mask) | (rng() & mask)));
	}
	for (size_t i = 0; i < ops.size(); ++i) {
		const auto w = ops[i];
		context = std::string(name) + " opcode " + Hex(w) + " case " + std::to_string(i);
		const auto before = p.Native();
		for (unsigned rep = 0; rep < 8; ++rep) {
			const unsigned pc = rep == 6 ? 0x1fff : rep == 7 ? 0xffff : 0x37;
			const auto operand = uint16_t(rng());
			const auto bank = uint8_t(rng());
			const auto status = uint8_t(rng());
			constexpr uint8_t edges[]{0, 127, 128, 255};
			const auto a = rep < 4 ? uint8_t(rng()) : edges[rep - 4];
			const auto x = rep == 5 ? a : rep == 6 ? uint8_t(255) : uint8_t(rng());
			p.Both([&](ePSCPU& c) {
				Expect(c.WriteCodeWord(pc, w) && c.WriteCodeWord(pc + 1, operand), "code patch");
				c.SetPC(pc);
				c.WriteByte(0x02, bank); c.WriteByte(0x0a, a); c.WriteByte(0x0f, status);
				c.WriteByte(uint8_t(w | 0x80), x);
				c.Next();
			});
			p.Check();
		}
		if (StandaloneJit::Supported())
			Expect(p.Native() > before, "opcode never executed natively");
	}

	const auto load = [&](const Words& w) {
		const auto bytes = Pack(w);
		p.Both([&](ePSCPU& c) {
			Expect(c.LoadRom(bytes, Eps6800RomFormat::PackedLittleEndian), "reload");
			c.ClearRamAndReset();
		});
	};
	const Words loop{0x4300, 0x4e01, 0x2180, 0x4a01, 0x1380, 0x0c80, 0x7481, 0xc003};
	context = std::string(name) + " ROM / flash / snapshot";
	load(loop);
	p.Both([](ePSCPU& c) { c.SetTimerCycleDivisor(3); c.RunFrame(); });
	p.Check();
	auto snap = Save(p.ref);
	p.Both([&](ePSCPU& c) {
		Expect(c.WriteCodeWord(3, 0x4a07), "patch hot opcode");
		c.RunFrame();
		Load(c, snap);
		c.RunFrame();
	});
	p.Check();
	for (unsigned i = 0; i < 10; ++i) {
		p.Both([&](ePSCPU& c) {
			c.SetPC(0);
			Expect(c.WriteCodeWord(0, 0x0020) && c.WriteCodeWord(1, uint16_t(1 + i)), "patch LJMP");
			c.Next();
			Expect(c.ProgramCounter() == 1 + i, "stale branch operand");
		});
		p.Check();
	}
	Bytes flash(2 * 32 * 1024);
	flash[0] = 17; flash[1] = 0x4e;
	p.Both([&](ePSCPU& c) {
		Expect(c.LoadFlash(flash), "flash");
		c.Reset();
		for (unsigned i = 0; i < 12; ++i) {
			c.SetPC(0x18000);
			if (i == 8) Expect(c.WriteCodeWord(0x18000, 0x4e39), "flash opcode write");
			c.Next();
		}
	});
	p.Check();
	p.Both([](ePSCPU& c) {
		Expect(c.LoadRom({4,14,0,7,12,0,0,0}, Eps6800RomFormat::UnpackedNibbles), "nibble image");
		c.Reset(); c.RunFrame();
		Expect(c.DebugSnapshot().registers[10] == 7, "nibble fixture");
	});
	p.Check();
	context = std::string(name) + " RPT / call / return / timers";
	load({0x4300, 0x4e06, 0x2180, 0x2780, 0x4a01, 0x0030, 9, 0xc000, 0, 0x4607, 0x2bfe});
	for (unsigned i = 0; i < 150; ++i) {
		p.Both([](ePSCPU& c) { c.Next(); });
		p.Check();
	}
	p.Both([](ePSCPU& c) {
		c.SetIceTimerScheduling(true);
		c.WriteByte(0x26, 2); c.WriteByte(0x27, 0); c.WriteByte(0x25, 8);
		c.WriteByte(0x2b, 0x40); c.WriteByte(0x2a, 8);
		c.RunFrame(777); c.RunFrame(13);
	});
	p.Check();
	Events events[2];
	if (variant == EpsVariant::Eps6800) {
		context = std::string(name) + " interrupt entry";
		// Exercise a real interrupt from a synthetic ON-key transition.
		load({0xc000, 0xc001, 0xc002, 0xc003, 0xc004, 0xc005, 0xc006, 0xc007});
		p.Both([&](ePSCPU& c) {
			auto& log = events[&c == &p.jit];
			c.SetDebugHooks({}, {}, {}, [&](uint8_t id) { log.emplace_back('I', id, 0, 0); });
			c.WriteByte(0x33, 0xff); c.WriteByte(0x35, 0x80); c.WriteByte(0x20, 4);
			c.OnDown();
		});
		for (unsigned i = 0; i < 1100; ++i) {
			p.Both([](ePSCPU& c) { c.Next(); });
			p.Check();
		}
		Expect(!events[0].empty() && events[0] == events[1], "interrupt callback sequence");
		p.Both([](ePSCPU& c) { c.SetDebugHooks({}, {}, {}, {}); c.OnUp(); });
	}
	context = std::string(name) + " sleep and idle";
	for (unsigned mode : {0u, 3u}) {
		load({0x0002, 0x4e5a, 0xc001});
		p.Both([&](ePSCPU& c) {
			c.WriteByte(0x20, uint8_t(mode));
			c.Next(); c.RunFrame(123);
			c.KeyDown(0); c.OnDown(); c.RunFrame(999); c.OnUp(); c.KeyUp(0);
		});
		p.Check();
	}
	context = std::string(name) + " MMIO, hooks, trace, watchpoints";
	load({0x4300, 0x4e45, 0x2180, 0x2080, 0x2137, 0x2031, 0x4a01, 0x2280, 0xc002});
	p.Both([&](ePSCPU& c) {
		auto& log = events[&c == &p.jit];
		log.clear();
		c.SetDebugHooks([&](uint32_t pc, uint32_t next, uint8_t sp) {
			log.emplace_back('P', pc, next, sp); return false;
		}, {}, [&](uint32_t address, uint8_t& value, bool write) {
			log.emplace_back(write ? 'W' : 'R', address, value, 0);
			if (!write && address == 0x80) { value = 23; return true; }
			return write && address == 0x37;
		}, {});
		c.EnableTrace(true);
		for (unsigned i = 0; i < 100; ++i) c.Next();
		c.SetDebugHooks({}, {}, {}, {});
	});
	p.Check();
	Expect(events[0].size() > 100 && events[0] == events[1], "memory/instruction event order");
	const auto tr = p.ref.TraceBuffer(), tj = p.jit.TraceBuffer();
	const auto fields = [](const Eps6800TraceEntry& e) {
		return std::make_tuple(e.program_counter, e.instruction, e.next_program_counter, e.stack_pointer,
			e.accumulator, e.status, e.instruction_count, e.cycle_count);
	};
	Expect(tr.size() == 100 && tr.size() == tj.size(), "trace length");
	for (size_t i = 0; i < tr.size(); ++i) Expect(fields(tr[i]) == fields(tj[i]), "trace entry");
	p.Both([](ePSCPU& c) {
		c.EnableTrace(false); c.RequestContinue(); c.AddExecutionBreakpoint(3); c.RunFrame();
	});
	p.Check();
	Expect(p.ref.LastDebugStop().reason == DebugStopReason::ExecutionBreakpoint, "execute stop");
	// ePS9500 Mode-4 RAM retains address bit 7; the linear watch is at 0x100.
	const uint32_t watched = variant == EpsVariant::Eps9500 ? 0x100 : 0x80;
	p.Both([&](ePSCPU& c) {
		c.ClearExecutionBreakpoints(); c.RequestContinue();
		Expect(c.AddMemoryBreakpoint({watched, true}), "watchpoint install"); c.RunFrame();
	});
	p.Check();
	Expect(p.ref.LastDebugStop().reason == DebugStopReason::MemoryBreakpoint, "memory stop");
	p.Both([](ePSCPU& c) { c.ClearMemoryBreakpoints(); c.RequestStepInto(); c.RunFrame(); });
	p.Check();
	Expect(p.ref.LastDebugStop().reason == DebugStopReason::Step, "step stop");
	load(loop);
	if (bench && variant == EpsVariant::Eps6800)
		Benchmark(p, name, [](ePSCPU& c) { for (unsigned i = 0; i < 500; ++i) c.RunFrame(); });
	p.Report(name);
}
void CheckEps(uint32_t seed, unsigned iterations, bool bench) {
	CheckEpsVariant(EpsVariant::Eps6800, "ePS6800", seed, iterations, bench);
	CheckEpsVariant(EpsVariant::Eps6009, "ePS6009", seed, iterations, bench);
	CheckEpsVariant(EpsVariant::Eps9500, "ePS9500", seed, iterations, bench);
	CheckEpsVariant(EpsVariant::Eps6800W192, "ePS6800W192", seed, iterations, bench);
}

} // namespace
int CheckStandaloneJit(const std::vector<std::string>& args) {
	try {
		std::string cpu = "all";
		unsigned iterations = 512;
		uint32_t seed = 0xc3e8167u;
		bool bench = false;
		all_encodings = false;
		for (size_t i = 0; i < args.size(); ++i) {
			const auto& arg = args[i];
			if (arg == "all" || arg == "eps" || arg == "t4x") cpu = arg;
			else if (arg == "--exhaustive") all_encodings = true;
			else if (arg == "--bench") bench = true;
			else if ((arg == "--seed" || arg == "--iterations") && i + 1 < args.size()) {
				const auto& raw = args[++i];
				size_t end = 0;
				auto num = std::stoull(raw, &end, 0);
				if (end != raw.size() || num > (arg == "--seed" ? 0xffffffffULL : 1000000ULL))
					throw std::invalid_argument("invalid parameter " + raw);
				if (arg == "--seed") seed = uint32_t(num);
				else iterations = unsigned(num);
			} else throw std::invalid_argument("usage: [eps|t4x|all] [--seed S] [--iterations N] [--exhaustive] [--bench]");
		}
		checks = 0;
		std::cout << "CPU differential seed=" << Hex(seed) << " iterations=" << iterations
			<< " native_backend=" << (StandaloneJit::Supported() ? "yes" : "no (fallback test)") << std::endl;
		if (cpu != "eps") CheckT4x(seed, iterations, bench);
		if (cpu != "t4x") CheckEps(seed, iterations, bench);
		std::cout << "PASS " << checks << " paired state checkpoints\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL after " << checks << " checkpoints: " << e.what() << '\n';
		return 1;
	}
}
#ifdef CEM_JIT_CHECK_MAIN
int main(int argc, char** argv) {
	return CheckStandaloneJit(std::vector<std::string>(argv + 1, argv + argc));
}
#endif
