#include "Chipset.hpp"
#include "CPU.hpp"
#include "MMU.hpp"
#include "Emulator.hpp"
#include "Peripheral/Peripheral.hpp"
#include "CoreHooks.hpp"
#include "InterruptSource.hpp"
#include "TickProfile.hpp"
#include "U8Jit.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace casioemu {
namespace {
constexpr uint64_t Never = Peripheral::NoEvent;

// Distance to the nth domain edge. Saturate before multiplication; Never is
// also used for peripherals which have no event until an external change.
uint64_t EdgeIn(uint64_t count, uint64_t period, uint64_t phase) {
	if (count == Never || count > Never / period) return Never;
	const auto end = count * period;
	return end > phase ? end - phase : 1;
}
}

uint64_t Chipset::RunSlice(uint64_t budget) {
	const std::lock_guard execution_lock(emulator.access_mx);
	if (epscpu || t4x) throw std::logic_error("RunSlice uses U8 chipset ticks; use Run for standalone cores");
	if (cpu_executing) return 0;
	CpuExecutionScope execute(cpu_executing);
	return RunU8Slice(budget);
}

uint64_t Chipset::NextIdleEventIn() const {
	if (LSCLKTick || HSCLKTick || SYSCLKTick || OSCLKTick || LTBCReset) return 1;
	uint64_t next = Never;
	if (real_hardware) {
		// Retain an ordinary Tick at LSCLK edges and at HTBR increments whose
		// output pulse is observed. This preserves LS adjustment, observed clock
		// outputs and peripheral ordering. Unobserved HTBR increments are applied
		// by AdvanceQuietClocks.
		if (ClockDiv <= 0 || HSCLKTickCounter < 0 || HSCLKTickCounter >= ClockDiv ||
			SYSCLKTickCounter < 0 || SYSCLKTickCounter >= 2 || HSCLKTimeCounter < 0 ||
			HSCLKTimeCounter >= HTBROutputCount || LSCLKTickCounter < 0) return 1;
		if (run_mode != RM_STOP) {
			uint64_t edges = 1;
			if (!HTBCReset && !(HSCLK_output & HTBRObservedOutputs)) {
				// Increments until data_HTBR is a multiple of the lowest observed
				// output's period, i.e. (H - 1) & ~H sets that bit.
				constexpr unsigned period = HTBRObservedOutputs & -HTBRObservedOutputs;
				const auto increments = period - (data_HTBR & (period - 1));
				edges = uint64_t(HTBROutputCount - HSCLKTimeCounter) + uint64_t(increments - 1) * HTBROutputCount;
			}
			next = EdgeIn(edges, ClockDiv, HSCLKTickCounter);
		}
		if (LSCLKMode) {
			const auto period = emulator.GetCyclesPerSecond() / LSCLKFreq + LSCLKFreqAddition;
			next = std::min(next, period <= LSCLKTickCounter ? uint64_t{1} : uint64_t(period - LSCLKTickCounter));
		}
	}
	for (const auto* peripheral : peripherals) {
		const int clock = peripheral->clock_type;
		if (clock == CLOCK_STOPPED || clock == CLOCK_EMUCLK ||
			(clock == CLOCK_LSCLK && (!real_hardware || !LSCLKMode)) ||
			(real_hardware && run_mode == RM_STOP && (clock == CLOCK_HSCLK || clock == CLOCK_SYSCLK))) continue;
		auto distance = peripheral->NextEventIn();
		if (!distance) return 1; // Invalid deadlines fail conservatively.
		if (real_hardware) {
			if (clock == CLOCK_LSCLK) continue; // Already bounded at every LSCLK edge.
			if (clock == CLOCK_SYSCLK) distance = EdgeIn(distance, 2, SYSCLKTickCounter);
			if (clock == CLOCK_HSCLK || clock == CLOCK_SYSCLK)
				distance = EdgeIn(distance, ClockDiv, HSCLKTickCounter);
		}
		next = std::min(next, distance);
		if (next == 1) return 1;
	}
	return next;
}

uint64_t Chipset::ClockCallsIn(int clock, uint64_t ticks) const {
	if (clock == CLOCK_UNDEFINED) return ticks;
	if (!real_hardware)
		return clock == CLOCK_HSCLK || clock == CLOCK_SYSCLK ? ticks : 0;
	if (run_mode == RM_STOP) return 0;
	const auto high = (uint64_t(HSCLKTickCounter) + ticks) / ClockDiv;
	if (clock == CLOCK_HSCLK) return high;
	if (clock == CLOCK_SYSCLK) return (uint64_t(SYSCLKTickCounter) + high) / 2;
	return 0; // Quiet spans end strictly before the next LSCLK edge.
}

void Chipset::AdvanceQuietClocks(uint64_t ticks) {
	if (!real_hardware) return;
	if (run_mode != RM_STOP) {
		const auto high = ClockCallsIn(CLOCK_HSCLK, ticks);
		HSCLKTickCounter = (uint64_t(HSCLKTickCounter) + ticks) % ClockDiv;
		SYSCLKTickCounter = (uint64_t(SYSCLKTickCounter) + high) % 2;
		auto edges = high;
		if (edges && HTBCReset) {
			// The edge after an HTBR write only clears the reset (and keeps 0xFF).
			HTBCReset = false;
			--edges;
		}
		if (edges) {
			const auto total = uint64_t(HSCLKTimeCounter) + edges;
			const auto increments = total / HTBROutputCount;
			HSCLKTimeCounter = total % HTBROutputCount;
			data_HTBR = uint8_t(data_HTBR + increments);
			// Each edge clears the output; an increment edge sets its pulse.
			HSCLK_output = increments && !HSCLKTimeCounter ? uint8_t((data_HTBR - 1) & ~data_HTBR) : 0;
		}
	}
	if (LSCLKMode) LSCLKTickCounter += ticks;
}

void Chipset::AdvanceQuiet(uint64_t ticks) {
	if (!ticks) return;
	for (auto* peripheral : peripherals) {
		const auto calls = ClockCallsIn(peripheral->clock_type, ticks);
		if (calls) peripheral->Advance(calls);
	}
	AdvanceQuietClocks(ticks);
}

bool Chipset::AnyInterruptAcceptable() const {
	for (size_t ix = 0; ix != INT_COUNT; ++ix)
		if (interrupts_active[ix] && (ix < INT_MASKABLE || ix >= INT_SOFTWARE)) return true;
	const auto psw = cpu.reg_psw.raw;
	return (psw & CPU::PSW_MIE) && (psw & CPU::PSW_ELEVEL) <= 1;
}

bool Chipset::MaskableRaiseIsIdle(size_t source) const {
	const auto& interrupt = MaskableInterrupts[source];
	const auto index = interrupt.interrupt_index;
	if (!(data_int_pending & (uint64_t{1} << (index - managed_interrupt_base)))) return false;
	return !interrupt.enabled || (interrupts_active[index] && !on_interrupt);
}

bool Chipset::BatchTakesInterrupts() const {
	return !pending_interrupt_count || !(interrupts_active[INT_CHECKFLAG] || interrupts_active[INT_RESET] ||
		interrupts_active[INT_BREAK] || interrupts_active[INT_EMULATOR]);
}

bool Chipset::AcceptBatchInterrupts(uint64_t from, uint64_t cpu_tick, uint64_t& span, uint64_t& end) {
	for (auto a = from; a <= std::min(cpu_tick, span) && pending_interrupt_count; ++a) {
		if (!BatchTakesInterrupts()) {
			end = a - 1;
			return false;
		}
		bool taken;
		SelectInterrupt(taken);
		// Masked or blocked: AcceptInterrupt changes nothing (run_mode is
		// already RM_RUN) until the next instruction runs.
		if (!taken) break;
		// Peripheral deadlines may depend on the pending flags. Catch up to
		// tick a, whose peripheral part precedes the acceptance, then accept
		// and recompute the deadline from there.
		SetBatchTick(a);
		SyncCpuBatch();
		cpu_batch.dirty = false;
		AcceptInterrupt();
		++schedule_stats.batch_interrupts;
		const auto deadline = NextIdleEventIn();
		if (deadline - 1 < span - a) span = a + deadline - 1;
	}
	return true;
}

bool Chipset::CanBatchCpu() const {
	if (scheduler != Scheduler::Events || emulator.hardware_id != HW_CLASSWIZ_II || !BatchTakesInterrupts()) return false;
	if (!cpu.cpu_run_stat || cpu.Debug().NeedsBoundaryChecks()) return false;
	if (!observed_batches && (on_instruction || on_core_instruction || on_memory_read || on_memory_write ||
		on_core_memory_read || on_core_memory_write)) return false;
	return true;
}

// Executes the CPU instructions of a span in which no peripheral, clock or
// interrupt event is due. The span ends strictly before the next event tick,
// so in the reference loop every tick of it would only advance counters and
// run the CPU on SYSCLK edges. Peripherals and clocks are advanced lazily: any
// bus access outside direct pages first syncs them to the executing tick (see
// SyncCpuBatch; registers with a sync_owner advance only that peripheral, which
// then leads the rest of the machine). The CPU runs last in a tick, so once that instruction is done
// the machine is exactly at the end of its tick, where the ordinary loop would
// compute the next deadline. The batch recomputes it there and continues up to
// it; a standby request or pause ends the batch instead. Interrupts raised or
// unmasked by an instruction are accepted in the batch at the tick TickU8
// would accept them (reset, break and emulator interrupts end the batch).
// Returns the ticks consumed, 0 only if a pending interrupt needs TickU8 at
// the first tick.
uint64_t Chipset::RunCpuBatch(uint64_t span) {
#ifdef CASIOEMU_TICK_PROFILE
	tick_profile::Scope profile(tick_profile::batch_cycles);
#endif
	// Ticks from the synced clock state to the next CPU tick. NextIdleEventIn()
	// has validated the counters. The HSCLK counter reaches ClockDiv after
	// ClockDiv - counter ticks; every second HSCLK edge is a SYSCLK edge.
	const auto next_cpu_tick = [this]() -> uint64_t {
		if (!real_hardware) return 1;
		return uint64_t(ClockDiv - HSCLKTickCounter) + uint64_t(1 - SYSCLKTickCounter) * ClockDiv;
	};
	// Between syncs the clocks lag, so later CPU ticks follow at a fixed step.
	uint64_t step = real_hardware ? uint64_t(2) * ClockDiv : 1;
	const auto base = schedule_stats.ticks;
	cpu_batch = {};
	cpu_batch.base = base;
	U8Jit* blocks = nullptr;
	if (cpu.GetInterpreter() == CPU::Interpreter::Jit && U8Jit::Supported()) {
		if (!jit) jit = std::make_unique<U8Jit>(emulator);
		if (jit->Eligible()) blocks = jit.get();
	}
	U8JitContext block_context;
	mmu.SetBatchOwner(this);
	// Last batched tick if the batch stops early; otherwise the (possibly
	// shortened) span.
	uint64_t end = Never, instructions = 0;
	// Tick of the last instruction run (0: none yet). The batch covers ticks
	// 1 .. span after the synced state.
	uint64_t last = 0;
	try {
		for (auto t = next_cpu_tick();;) {
			// TickU8 calls AcceptInterrupt at the start of every tick while an
			// interrupt is pending, before the CPU runs. Within the span the
			// ticks between two instructions do nothing else (no peripheral or
			// clock event; TickAfterInterrupts is a no-op in every peripheral),
			// so ticks last + 1 .. t are handled here before the instruction.
			if (pending_interrupt_count && !AcceptBatchInterrupts(last + 1, t, span, end)) break;
			if (t > span) break;
			// The reference loop increments ticks after the CPU runs in a tick.
			SetBatchTick(t);
			cpu_batch.limit = span;
			uint64_t ran = 0;
			// A device/helper can arm a stop, install a hook or turn JIT off
			// during this batch. Do not reuse yesterday's eligibility.
			if (blocks && cpu.GetInterpreter() == CPU::Interpreter::Jit && blocks->Eligible()) {
				// A block runs instructions at t, t + step, ... up to the span end.
				block_context.t0 = t;
				block_context.step = step;
				const auto room = (span - t) / step + 1;
				ran = blocks->Run(block_context, uint32_t(std::min<uint64_t>(room, UINT32_MAX)));
			}
			if (ran) {
				t += (ran - 1) * step; // tick of the last instruction run
				SetBatchTick(t);
			}
			else {
				cpu.Next();
				ran = 1;
			}
			instructions += ran;
			last = t;
			if (run_mode != RM_RUN || !cpu.cpu_run_stat || emulator.GetPaused()) {
				end = t;
				break;
			}
			if (cpu_batch.dirty) {
				cpu_batch.dirty = false;
				// An access synced for its owner only may have moved the
				// owner's deadline into the span (CheckBatchOwner).
				span = std::min(span, cpu_batch.limit);
				if (cpu_batch.synced == t) {
					// Synced to the end of tick t. The access may have moved the deadline.
					++schedule_stats.batch_syncs;
#ifdef CASIOEMU_TICK_PROFILE
					tick_profile::Scope profile_sync(tick_profile::sync_cycles);
#endif
					const auto deadline = NextIdleEventIn();
					if (deadline - 1 < span - t) span = t + deadline - 1;
					// The access may also have changed the clock divider.
					t += next_cpu_tick();
					if (real_hardware) step = uint64_t(2) * ClockDiv;
					continue;
				}
				// Otherwise the clocks still lag (owners do not change them).
			}
			t += step;
		}
		if (end == Never) end = span;
	}
	catch (...) {
		mmu.SetBatchOwner(nullptr);
		for (auto* peripheral : peripherals) peripheral->batch_lead = 0;
		throw;
	}
	mmu.SetBatchOwner(nullptr);
	cpu_batch.dirty = false; // Outside batches nothing is pending.
	SyncBatchTo(end);
	schedule_stats.ticks = base + end;
	schedule_stats.batched_ticks += end;
	schedule_stats.batch_instructions += instructions;
	++schedule_stats.batch_spans;
	return end;
}

void Chipset::SyncBatchTo(uint64_t to) {
	const auto ticks = to - cpu_batch.synced;
	if (!ticks) return; // Then no peripheral leads either.
	for (auto* peripheral : peripherals) {
		// Calls are counted from the synced clock state; an owner synced on its
		// own has already made those up to its lead.
		const int clock = peripheral->clock_type;
		const auto lead = std::exchange(peripheral->batch_lead, 0);
		const auto calls = ClockCallsIn(clock, ticks) - (lead ? ClockCallsIn(clock, lead) : 0);
		if (calls) peripheral->Advance(calls);
	}
	AdvanceQuietClocks(ticks);
	cpu_batch.synced = to;
}

void Chipset::SyncCpuBatch(Peripheral* owner) {
	// Detach while advancing: a peripheral advancing here may itself use the bus.
	if (owner) {
		++schedule_stats.batch_owner_syncs;
		const auto target = cpu_batch.now - cpu_batch.synced, lead = owner->batch_lead;
		if (lead >= target) return;
		owner->batch_lead = target;
		const auto calls = ClockCallsIn(owner->clock_type, target) - ClockCallsIn(owner->clock_type, lead);
		if (!calls) return;
		mmu.SetBatchOwner(nullptr);
		owner->Advance(calls);
		mmu.SetBatchOwner(this);
		return;
	}
	cpu_batch.dirty = true;
	if (cpu_batch.now == cpu_batch.synced) return;
#ifdef CASIOEMU_TICK_PROFILE
	tick_profile::Scope profile(tick_profile::sync_cycles);
#endif
	mmu.SetBatchOwner(nullptr);
	SyncBatchTo(cpu_batch.now);
	mmu.SetBatchOwner(this);
}

void Chipset::CheckBatchOwner(const Peripheral& owner) {
	if (!cpu.cpu_run_stat) {
		cpu_batch.dirty = true;
		return;
	}
	// The owner's term of NextIdleEventIn, from the end of the executing tick
	// (the CPU runs last in it). Owners do not change the run mode.
	const int clock = owner.clock_type;
	if (clock == CLOCK_STOPPED || clock == CLOCK_EMUCLK || (clock == CLOCK_LSCLK && (!real_hardware || !LSCLKMode))) return;
	auto distance = owner.NextEventIn();
	if (!distance) distance = 1; // Invalid deadlines fail conservatively.
	else if (clock == CLOCK_LSCLK) return; // Bounded at every LSCLK edge.
	if (real_hardware) {
		// Clock phase at the access tick: the clocks lag by now - synced ticks.
		const auto high = uint64_t(HSCLKTickCounter) + (cpu_batch.now - cpu_batch.synced);
		if (clock == CLOCK_SYSCLK) distance = EdgeIn(distance, 2, (uint64_t(SYSCLKTickCounter) + high / ClockDiv) % 2);
		if (clock == CLOCK_HSCLK || clock == CLOCK_SYSCLK) distance = EdgeIn(distance, ClockDiv, high % ClockDiv);
	}
	if (distance - 1 < cpu_batch.limit - cpu_batch.now) {
		cpu_batch.limit = cpu_batch.now + distance - 1;
		cpu_batch.dirty = true;
	}
}

uint64_t Chipset::RunU8Slice(uint64_t budget) {
	uint64_t consumed = 0;
	// Independent probe backoff for standby spans and CPU spans. A failed probe
	// delays only the next optimization attempt; ordinary ticks and all their
	// events still run immediately, with no change in latency.
	struct Probe {
		unsigned retry = 0, backoff = 0;
		void Fail() { backoff = std::min(backoff ? backoff * 2 : 1u, 64u); retry = backoff; }
		void Reset() { retry = backoff = 0; }
	} idle, run;
	while (consumed < budget && !emulator.GetPaused()) {
		// Every event deadline is recomputed after an event, MMIO access, reset,
		// input or entry from an external caller.
		// Enable acceleration only for the CWII family with ROM baselines.
		// Other U8 machines keep reference ticks until their timing is covered.
		// CPU spans accept NMI, maskable and software interrupts themselves;
		// standby spans still require none pending (they wake).
		const bool eligible = budget - consumed >= 8 && scheduler == Scheduler::Events &&
			emulator.hardware_id == HW_CLASSWIZ_II && (run_mode == RM_RUN ? BatchTakesInterrupts() : !pending_interrupt_count);
		if (run_mode == RM_RUN) idle.Reset();
		else run.Reset();
		if (eligible && !idle.retry && (run_mode == RM_HALT || run_mode == RM_STOP)) {
			// No CPU instruction executes in these spans.
			const auto deadline = NextIdleEventIn();
			const auto quiet = std::min(budget - consumed, deadline == Never ? Never : deadline - 1);
			if (quiet >= 8) {
				AdvanceQuiet(quiet);
				consumed += quiet;
				schedule_stats.ticks += quiet;
				schedule_stats.skipped_ticks += quiet;
				++schedule_stats.idle_spans;
				idle.Reset();
				continue;
			}
			// Busy peripherals (notably host stdin polling) may require every edge.
			idle.Fail();
		}
		else if (eligible && !run.retry && run_mode == RM_RUN && CanBatchCpu()) {
			const auto deadline = NextIdleEventIn();
			const auto span = std::min(budget - consumed, deadline == Never ? Never : deadline - 1);
			if (span >= 8) {
				const auto instructions = schedule_stats.batch_instructions;
				const auto ran = RunCpuBatch(span);
				consumed += ran;
				// A batch cut short after a few instructions (typically by an
				// interrupt that is raised again at once) costs more than ticks;
				// treat it like a missed probe.
				if (schedule_stats.batch_instructions - instructions >= 8) run.Reset();
				else run.Fail();
				if (ran) continue;
			}
			else {
				run.Fail();
				++schedule_stats.run_ticks_near_event;
			}
		}
		else if (run_mode == RM_RUN) {
			if (eligible && run.retry && CanBatchCpu()) ++schedule_stats.run_ticks_backoff;
			else ++schedule_stats.run_ticks_ineligible;
		}
		TickU8();
		++consumed;
		if (idle.retry) --idle.retry;
		if (run.retry) --run.retry;
	}
	return consumed;
}

void Chipset::SaveTimingState(std::ostream& os) {
	const std::lock_guard execution_lock(emulator.access_mx);
	if (epscpu || t4x) throw std::logic_error("Timing inspection is specific to the U8 chipset");
	// Checkpoint-only inspection. No padding or pointers, and no change to the
	// legacy save format. This covers state previously absent from U8 saves.
	TransferTiState([&](auto&... fields) { (Binary::Write(os, fields), ...); });
	Binary::Write(os, data_EXICON);
	Binary::Write(os, data_BLKCON);
	for (size_t i = 0; i < EffectiveMICount; ++i) Binary::Write(os, MaskableInterrupts[i].enabled);
	for (auto* peripheral : peripherals) {
		Binary::Write(os, peripheral->clock_type);
		peripheral->SaveTimingState(os);
	}
}
} // namespace casioemu
