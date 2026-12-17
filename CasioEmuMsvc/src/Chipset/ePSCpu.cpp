/*
 * EPS6800 machine adapter for CasioEmuMsvc.
 *
 * The machine implementation in EPS6800Core is derived from eps-emu-0601
 * and is licensed under GPL-3.0-or-later, matching this project.
 */
#include "ePSCpu.h"

#include "EPS6800Core/eps6800.h"
#include "EPS6800Core/machine.h"
#include "EPS6800Core/machine_debug.h"
#include "EPS6800Core/machine_io.h"
#include "EPS6800Core/machine_rom.h"
#include "EPS6800Core/machine_snapshot.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <istream>
#include <limits>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {
	constexpr uint32_t kSnapshotMagic = 0x31535045; // "EPS1", little-endian
	constexpr uint32_t kMaximumSnapshotSize = 1024 * 1024;
	constexpr size_t kPackedBytesPerWord = 2;
	constexpr size_t kUnpackedBytesPerWord = 4;
	constexpr size_t kMaximumRomWords = 96 * 1024;
	constexpr size_t kFlashWords = 32 * 1024;
	constexpr size_t kLcdHistoryCapacity = 16384;

	uint64_t SteadyNowNs() {
		return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	bool ConvertUnpackedNibbles(const std::vector<unsigned char>& source,
		std::vector<unsigned char>& packed) {
		if (source.empty() || source.size() % kUnpackedBytesPerWord != 0 ||
			source.size() / kUnpackedBytesPerWord > kMaximumRomWords)
			return false;
		packed.resize(source.size() / 2);
		for (size_t source_offset = 0, packed_offset = 0;
			source_offset < source.size(); source_offset += kUnpackedBytesPerWord,
			packed_offset += kPackedBytesPerWord) {
			const auto nibble0 = source[source_offset];
			const auto nibble1 = source[source_offset + 1];
			const auto nibble2 = source[source_offset + 2];
			const auto nibble3 = source[source_offset + 3];
			if (nibble0 > 0x0f || nibble1 > 0x0f || nibble2 > 0x0f || nibble3 > 0x0f)
				return false;
			packed[packed_offset] = static_cast<unsigned char>((nibble2 << 4) | nibble3);
			packed[packed_offset + 1] = static_cast<unsigned char>((nibble0 << 4) | nibble1);
		}
		return true;
	}

	enum eps_variant ToCoreVariant(casioemu::EpsVariant variant) {
		switch (variant) {
		case casioemu::EpsVariant::Eps6800:
			return EPS_VARIANT_6800;
		case casioemu::EpsVariant::Eps6009:
			return EPS_VARIANT_6009;
		case casioemu::EpsVariant::Eps9500:
			return EPS_VARIANT_9500;
		case casioemu::EpsVariant::Eps6800W192:
			return EPS_VARIANT_6800_W192;
		default:
			throw std::invalid_argument("Invalid EPS variant");
		}
	}

	machine_state* CreateMachineOrThrow(casioemu::EpsVariant variant) {
		auto* state = machine_state_create_variant(ToCoreVariant(variant));
		if (!state)
			throw std::runtime_error("Failed to create EPS machine state");
		return state;
	}

}

namespace casioemu {
	const char* Eps6800RomFormatName(Eps6800RomFormat format) {
		switch (format) {
		case Eps6800RomFormat::PackedLittleEndian:
			return "packed-little-endian";
		case Eps6800RomFormat::UnpackedNibbles:
			return "unpacked-nibbles";
		}
		return "unknown";
	}

	ePSCPU::ePSCPU(EpsVariant variant)
		: state_(CreateMachineOrThrow(variant)), variant_(variant) {
		machine_state_debug_set_memory_access_callback(state_, &ePSCPU::MemoryAccessThunk, this);
		machine_state_set_lcd_change_callback(state_, &ePSCPU::LcdChangeThunk, this);
	}

	ePSCPU::~ePSCPU() {
		machine_state_destroy(state_);
	}

	bool ePSCPU::LoadRom(const std::vector<unsigned char>& rom, Eps6800RomFormat format) {
		const std::lock_guard lock(state_mutex_);
		if (executing_) return false;
		const unsigned char* data = rom.data();
		size_t size = rom.size();
		std::vector<unsigned char> packed;
		if (format == Eps6800RomFormat::UnpackedNibbles) {
			if (!ConvertUnpackedNibbles(rom, packed))
				return false;
			data = packed.data();
			size = packed.size();
		}
		else if (rom.empty() || rom.size() % kPackedBytesPerWord != 0 ||
			rom.size() / kPackedBytesPerWord > kMaximumRomWords) {
			return false;
		}
		if (!machine_state_load_rom_image(state_, data, size))
			return false;
		jit.Flush();
		rom_format_ = format;
		rom_word_count_ = flash_loaded_ ? kMaximumRomWords + kFlashWords : size / kPackedBytesPerWord;
		return true;
	}

	bool ePSCPU::LoadFlash(const std::vector<unsigned char>& flash) {
		const std::lock_guard lock(state_mutex_);
		if (executing_ || flash.size() != kFlashWords * kPackedBytesPerWord)
			return false;
		if (!machine_state_load_flash_image(state_, flash.data(), flash.size()))
			return false;
		jit.Flush();
		flash_loaded_ = true;
		rom_word_count_ = kMaximumRomWords + kFlashWords;
		return true;
	}

	Eps6800RomFormat ePSCPU::RomFormat() const {
		const std::lock_guard lock(state_mutex_);
		return rom_format_;
	}

	void ePSCPU::SetDebugHooks(
		std::function<bool(uint32_t, uint32_t, uint8_t)> instruction,
		std::function<void(uint32_t, uint32_t, bool, uint32_t, const std::string&)> function,
		std::function<bool(uint32_t, uint8_t&, bool)> memory,
		std::function<void(uint8_t)> interrupt,
		std::function<bool()> memory_observed) {
		const std::lock_guard lock(state_mutex_);
		instruction_hook_ = std::move(instruction);
		function_hook_ = std::move(function);
		memory_hook_ = std::move(memory);
		memory_observed_ = std::move(memory_observed);
		interrupt_hook_ = std::move(interrupt);
	}

	bool ePSCPU::WriteRomImageWord(std::vector<unsigned char>& rom, uint32_t word_address,
		uint16_t value) const {
		const std::lock_guard lock(state_mutex_);
		if (rom_format_ == Eps6800RomFormat::UnpackedNibbles) {
			const size_t offset = static_cast<size_t>(word_address) * kUnpackedBytesPerWord;
			if (offset + 3 >= rom.size())
				return false;
			rom[offset] = static_cast<unsigned char>((value >> 12) & 0x0f);
			rom[offset + 1] = static_cast<unsigned char>((value >> 8) & 0x0f);
			rom[offset + 2] = static_cast<unsigned char>((value >> 4) & 0x0f);
			rom[offset + 3] = static_cast<unsigned char>(value & 0x0f);
			return true;
		}
		const size_t offset = static_cast<size_t>(word_address) * kPackedBytesPerWord;
		if (offset + 1 >= rom.size())
			return false;
		rom[offset] = static_cast<unsigned char>(value);
		rom[offset + 1] = static_cast<unsigned char>(value >> 8);
		return true;
	}

	bool ePSCPU::WriteFlashImageWord(std::vector<unsigned char>& flash, uint32_t word_offset,
		uint16_t value) const {
		const std::lock_guard lock(state_mutex_);
		const size_t offset = static_cast<size_t>(word_offset) * kPackedBytesPerWord;
		if (offset + 1 >= flash.size())
			return false;
		flash[offset] = static_cast<unsigned char>(value);
		flash[offset + 1] = static_cast<unsigned char>(value >> 8);
		return true;
	}

	void ePSCPU::ResetDebugSessionLocked(bool reset_counters) {
		break_requested_.store(false, std::memory_order_relaxed);
		execution_boundary_checked_ = false;
		skip_current_breakpoint_ = false;
		debug_run_mode_ = DebugRunMode::Continue;
		honor_execution_breakpoints_ = true;
		honor_memory_breakpoints_ = true;
		last_debug_stop_ = {};
		if (reset_counters) {
			instruction_count_ = 0;
			cycle_count_ = 0;
		}
		timer_cycle_phase_ = 0;
		idle_timer_checkpoint_ = std::chrono::steady_clock::now();
		trace_buffer_.clear();
		memory_break_pending_ = false;
		ResetLcdHistoryLocked();
	}

	void ePSCPU::Reset() {
		const std::lock_guard lock(state_mutex_);
		if (executing_) return;
		machine_state_reset(state_);
		jit.Flush();
		ResetDebugSessionLocked(true);
	}

	void ePSCPU::ClearRamAndReset() {
		const std::lock_guard lock(state_mutex_);
		if (executing_) return;
		machine_state_clear_ram_and_reset(state_);
		jit.Flush();
		ResetDebugSessionLocked(true);
	}

	void ePSCPU::SetTimerCycleDivisor(uint32_t divisor) {
		const std::lock_guard lock(state_mutex_);
		timer_cycle_divisor_ = std::max(1u, divisor);
		timer_cycle_phase_ = 0;
	}

	void ePSCPU::SetIceTimerScheduling(bool enabled) {
		const std::lock_guard lock(state_mutex_);
		ice_timer_scheduling_ = enabled;
		idle_timer_checkpoint_ = std::chrono::steady_clock::now();
	}

	void ePSCPU::SetPortBInput(uint8_t mask, uint8_t value) {
		const std::lock_guard lock(state_mutex_);
		machine_state_set_portb_input(state_, mask, value);
	}

	void ePSCPU::SetPortCInput(uint8_t mask, uint8_t value) {
		const std::lock_guard lock(state_mutex_);
		machine_state_set_portc_input(state_, mask, value);
	}

	void ePSCPU::Next() {
		const std::lock_guard lock(state_mutex_);
		if (executing_) return;
		CpuExecutionScope execute(executing_);
		RunInstructionLocked(true);
	}

	bool ePSCPU::RunFrame(uint32_t idle_timer_cycles) {
		const std::lock_guard lock(state_mutex_);
		if (executing_) return false;
		CpuExecutionScope execute(executing_);
		if (ConsumeBreakRequestLocked())
			return true;
		constexpr uint32_t kLegacyActiveInstructions = 2000;
		constexpr uint32_t kFrameInstructions = 4000;
		bool stopped = false;
		if (machine_state_cpu_mode(state_) == MACHINE_CPU_MODE_SLEEP) {
			machine_state_advance_cycles_split(state_, kFrameInstructions, false, false);
			return false;
		}
		if (!ice_timer_scheduling_) {
			for (uint32_t i = 0; i < kFrameInstructions; ++i) {
				if (RunInstructionLocked(i < kLegacyActiveInstructions)) {
					stopped = true;
					break;
				}
			}
			return stopped;
		}
		const auto now = std::chrono::steady_clock::now();
		if (machine_state_cpu_mode(state_) == MACHINE_CPU_MODE_IDLE) {
			machine_state_advance_cycles_split(state_, kFrameInstructions, false, false);
			if (idle_timer_cycles != 0) {
				// A key may have woken the CPU during the batched keyboard tick.
				// The independent oscillator still owns this frame's time budget.
				machine_state_tick_timer1(state_, idle_timer_cycles);
			}
			else {
				constexpr auto kIdleTimerPeriod = std::chrono::milliseconds(20);
				/* Timer1 keeps running from its low-speed source while the
				 * CPU is idle, and the F-715SG firmware relies on its
				 * overflow cadence for the periodic LCD refresh and the
				 * ~7-minute auto power-off counter (0x3F increments every
				 * 4 overflows, threshold 0xD2).  Calibrate the wall-clock
				 * delivery to a 0.5 s overflow period (1280 timer cycles),
				 * i.e. 2560 cycles/s; the historical EPS6800 checkpoint
				 * delivered one cycle per period and effectively stalled
				 * Timer1 in idle. */
				const auto elapsed = now - idle_timer_checkpoint_;
				const auto ticks = static_cast<uint32_t>(elapsed / kIdleTimerPeriod);
				if (ticks != 0) {
					idle_timer_checkpoint_ += kIdleTimerPeriod * ticks;
					machine_state_tick_idle_timer1(state_, ticks *
						machine_state_idle_timer1_cycles_per_tick(state_));
				}
			}
			return false;
		}
		idle_timer_checkpoint_ = now;
		uint64_t timer1_phase = 0;
		for (uint32_t i = 0; i < kFrameInstructions; ++i) {
			std::optional<uint32_t> timer1_cycles;
			if (idle_timer_cycles != 0) {
				// Use the same oscillator budget as Idle, distributed over the
				// frame. Instruction weights must not accelerate Timer1.
				timer1_phase += idle_timer_cycles;
				timer1_cycles = static_cast<uint32_t>(timer1_phase / kFrameInstructions);
				timer1_phase %= kFrameInstructions;
			}
			if (RunInstructionLocked(true, timer1_cycles)) {
				stopped = true;
				break;
			}
		}
		return stopped;
	}

	bool ePSCPU::RunInstructionLocked(bool tick_timer, std::optional<uint32_t> timer1_cycles) {
		if (ConsumeBreakRequestLocked())
			return true;
		memory_break_pending_ = false;
		const uint32_t pc_before = machine_state_debug_program_counter(state_);
		// Check the first boundary after SetPC/reset/new breakpoint too.
		// Continues after an execution stop bypass that same address once;
		// a boundary already checked by the previous instruction is not
		// counted twice (notably for skip-count and short debugger runs).
		if (!execution_boundary_checked_ && !skip_current_breakpoint_ &&
			AtExecutionBreakpointLocked(pc_before)) {
			execution_boundary_checked_ = true;
			RecordStopLocked(Eps6800DebugStopReason::ExecutionBreakpoint, pc_before);
			debug_run_mode_ = DebugRunMode::Continue;
			return true;
		}
		execution_boundary_checked_ = false;
		skip_current_breakpoint_ = false;
		const uint8_t stack_pointer_before = machine_state_debug_stack_depth(state_);
		const uint8_t interrupt_pending = machine_state_interrupt_pending(state_);
		const uint32_t instruction = machine_state_debug_fetch_instruction(state_, pc_before);
		const uint16_t word = static_cast<uint16_t>(instruction >> 16);
		machine_debug_instruction_info instruction_info{};
		machine_state_debug_decode_instruction(state_, word, &instruction_info);
		const uint8_t base_cycles = instruction_info.cycles;
		bool advance_timer = false;
		if (!timer1_cycles && tick_timer && ++timer_cycle_phase_ >= timer_cycle_divisor_) {
			timer_cycle_phase_ = 0;
			advance_timer = true;
		}
		/* Fast timers retain the reference ice.dll instruction weights.
		 * Timer1 uses the host oscillator budget when supplied, otherwise
		 * the legacy weighted divider. Keyboard debounce remains paced
		 * per instruction. */
		const uint32_t slow_cycles = timer1_cycles.value_or(advance_timer ? base_cycles : 0);
		bool native = false;
		if (jit.Enabled()) {
			const bool observe = !memory_breakpoints_.empty() ||
				(memory_hook_ && (!memory_observed_ || memory_observed_()));
			native = jit.RunEps(state_, instruction, observe, base_cycles, tick_timer, slow_cycles);
			if (!native) ++jit.stats.interpreted;
		}
		if (!native)
			machine_state_advance_instruction_cycles(state_, base_cycles, tick_timer, slow_cycles);
		++instruction_count_;

		const uint32_t pc_after = machine_state_debug_program_counter(state_);
		uint8_t elapsed_cycles = base_cycles;
		if (elapsed_cycles == 1 && pc_after != pc_before + instruction_info.words)
			elapsed_cycles = 2; // ePS6800 control-flow / PC-write penalty.
		cycle_count_ += elapsed_cycles;
		const uint8_t stack_pointer_after = machine_state_debug_stack_depth(state_);
		RecordTraceLocked(pc_before, instruction, pc_after);
		const uint8_t accumulator = machine_state_debug_accumulator(state_);
		if (auto hook = function_hook_) {
			if (instruction_info.flags & MACHINE_DEBUG_INSTRUCTION_CALL) {
				hook(pc_after, pc_before + instruction_info.words, true, accumulator, BacktraceLocked());
			}
			else if (instruction_info.flags & MACHINE_DEBUG_INSTRUCTION_RETURN) {
				hook(pc_after, pc_after, false, accumulator, BacktraceLocked());
			}
		}
		if (auto hook = interrupt_hook_; hook && interrupt_pending && stack_pointer_after > stack_pointer_before) {
			hook((interrupt_pending & INT_LEVEL4_TIMINT) ? 4 : 1);
		}

		Eps6800DebugStopReason reason = Eps6800DebugStopReason::None;
		if (auto hook = instruction_hook_; hook && hook(pc_before, pc_after, stack_pointer_after))
			reason = Eps6800DebugStopReason::Hook;
		if (reason == Eps6800DebugStopReason::None && !ShouldStopLocked(pc_after, stack_pointer_after, reason))
			return ConsumeBreakRequestLocked();
		RecordStopLocked(reason, pc_after);
		debug_run_mode_ = DebugRunMode::Continue;
		return true;
	}

	size_t ePSCPU::RomWordCount() const {
		const std::lock_guard lock(state_mutex_);
		return rom_word_count_;
	}

	bool ePSCPU::ConsumeBreakRequestLocked() {
		if (!break_requested_.exchange(false, std::memory_order_acquire))
			return false;
		RecordStopLocked(Eps6800DebugStopReason::Break, machine_state_debug_program_counter(state_));
		debug_run_mode_ = DebugRunMode::Continue;
		return true;
	}

	bool ePSCPU::ShouldStopLocked(uint32_t pc_after, uint8_t stack_pointer_after,
		Eps6800DebugStopReason& reason) {
		if (memory_break_pending_) {
			reason = Eps6800DebugStopReason::MemoryBreakpoint;
			return true;
		}
		switch (debug_run_mode_) {
		case DebugRunMode::StepInto:
			reason = Eps6800DebugStopReason::Step;
			return true;
		case DebugRunMode::StepOver:
			if (pc_after == debug_target_pc_ && stack_pointer_after <= debug_target_stack_pointer_) {
				reason = Eps6800DebugStopReason::StepOver;
				return true;
			}
			break;
		case DebugRunMode::StepOut:
			if (pc_after == debug_target_pc_ && stack_pointer_after <= debug_target_stack_pointer_) {
				reason = Eps6800DebugStopReason::StepOut;
				return true;
			}
			break;
		case DebugRunMode::RunToAddress:
			if (pc_after == debug_target_pc_) {
				reason = Eps6800DebugStopReason::RunToAddress;
				return true;
			}
			break;
		case DebugRunMode::Continue:
			break;
		}

		execution_boundary_checked_ = true;
		if (!AtExecutionBreakpointLocked(pc_after)) return false;
		reason = Eps6800DebugStopReason::ExecutionBreakpoint;
		return true;
	}

	bool ePSCPU::AtExecutionBreakpointLocked(uint32_t pc) {
		if (!honor_execution_breakpoints_) return false;
		const auto it = execution_breakpoints_.find(pc);
		return it != execution_breakpoints_.end() && it->second.enabled &&
			++it->second.hit_count > it->second.skip_count;
	}

	void ePSCPU::RecordStopLocked(Eps6800DebugStopReason reason, uint32_t pc) {
		last_debug_stop_ = {};
		last_debug_stop_.reason = reason;
		last_debug_stop_.program_counter = pc;
		last_debug_stop_.instruction_count = instruction_count_;
		last_debug_stop_.cycle_count = cycle_count_;
		if (reason == Eps6800DebugStopReason::MemoryBreakpoint) {
			last_debug_stop_.memory_address = pending_memory_address_;
			last_debug_stop_.memory_value = pending_memory_value_;
			last_debug_stop_.memory_write = pending_memory_write_;
		}
	}

	bool ePSCPU::MemoryAccessThunk(void* user, uint32_t address, uint8_t* value, bool write, bool before) {
		return user && value
			? static_cast<ePSCPU*>(user)->OnMemoryAccessLocked(address, *value, write, before)
			: false;
	}

	bool ePSCPU::OnMemoryAccessLocked(uint32_t address, uint8_t& value, bool write, bool before) {
		if (before) {
			auto hook = memory_hook_;
			return hook ? hook(address, value, write) : false;
		}
		for (auto& breakpoint : memory_breakpoints_) {
			if (!breakpoint.enabled || breakpoint.address != address || breakpoint.write != write)
				continue;
			if (breakpoint.compare_data && ((value & breakpoint.mask) != (breakpoint.data & breakpoint.mask)))
				continue;
			++breakpoint.hit_count;
			memory_breakpoint_hits_.push_back({machine_state_debug_program_counter(state_), address, value,
				write, instruction_count_ + 1});
			if (memory_breakpoint_hits_.size() > 4096)
				memory_breakpoint_hits_.pop_front();
			if (breakpoint.break_when_hit && honor_memory_breakpoints_ &&
				breakpoint.hit_count > breakpoint.skip_count && !memory_break_pending_) {
				memory_break_pending_ = true;
				pending_memory_address_ = address;
				pending_memory_value_ = value;
				pending_memory_write_ = write;
			}
		}
		return false;
	}

	void ePSCPU::LcdChangeThunk(
		void* user, int kind, size_t offset, uint8_t old_value, uint8_t new_value) {
		if (user)
			static_cast<ePSCPU*>(user)->OnLcdChangeLocked(kind, offset, old_value, new_value);
	}

	void ePSCPU::OnLcdChangeLocked(
		int kind, size_t offset, uint8_t old_value, uint8_t new_value) {
		if (!lcd_history_enabled_)
			return;
		Eps6800LcdControl control{};
		if (!CaptureLcdControlLocked(control)) {
			lcd_history_incomplete_ = true;
			lcd_history_events_.clear();
			return;
		}
		if (kind == MACHINE_LCD_CHANGE_BYTE) {
			if (offset >= lcd_history_live_.size() || lcd_history_live_[offset] != old_value) {
				lcd_history_incomplete_ = true;
				lcd_history_events_.clear();
				if (offset < lcd_history_live_.size())
					lcd_history_live_[offset] = new_value;
				lcd_history_live_control_ = control;
				return;
			}
			AppendLcdHistoryEventLocked(static_cast<uint32_t>(offset), old_value, new_value, control);
			lcd_history_live_[offset] = new_value;
		}
		else if (!(control == lcd_history_live_control_)) {
			AppendLcdHistoryEventLocked(EpsLcdHistoryEvent::kNoByte, 0, 0, control);
		}
		lcd_history_live_control_ = control;
	}

	void ePSCPU::RecordTraceLocked(uint32_t pc_before, uint32_t instruction, uint32_t pc_after) {
		if (!trace_enabled_ || trace_capacity_ == 0)
			return;
		Eps6800TraceEntry entry{};
		entry.program_counter = pc_before;
		entry.instruction = instruction;
		entry.next_program_counter = pc_after;
		entry.stack_pointer = machine_state_debug_stack_depth(state_);
		entry.accumulator = machine_state_debug_accumulator(state_);
		entry.status = machine_state_debug_status(state_);
		entry.instruction_count = instruction_count_;
		entry.cycle_count = cycle_count_;
		if (trace_buffer_.size() >= trace_capacity_)
			trace_buffer_.pop_front();
		trace_buffer_.push_back(entry);
	}

	void ePSCPU::KeyDown(uint8_t matrix_index) {
		const std::lock_guard lock(state_mutex_);
		machine_state_keydown(state_, matrix_index);
	}

	void ePSCPU::RestoreKeyDown(uint8_t matrix_index) {
		const std::lock_guard lock(state_mutex_);
		machine_state_restore_keydown(state_, matrix_index);
	}

	void ePSCPU::KeyUp(uint8_t matrix_index) {
		const std::lock_guard lock(state_mutex_);
		machine_state_keyup(state_, matrix_index);
	}

	void ePSCPU::OnDown() {
		const std::lock_guard lock(state_mutex_);
		machine_state_ondown(state_);
	}

	void ePSCPU::OnUp() {
		const std::lock_guard lock(state_mutex_);
		machine_state_onup(state_);
	}

	size_t ePSCPU::CopyLcd(uint8_t* output, size_t size, Eps6800LcdControl* control) const {
		const std::lock_guard lock(state_mutex_);
		machine_lcd_control raw_control{};
		const auto copied = machine_state_lcd_copy_display(
			state_, output, size, control ? &raw_control : nullptr);
		if (control) {
			control->lcdarh = raw_control.lcdarh;
			control->lcdcon = raw_control.lcdcon;
			control->contrast = raw_control.contrast;
			control->display_on = (raw_control.lcdcon & BIT_LCD_ON) != 0;
			control->blanked = (raw_control.lcdcon & BIT_LCD_BLANK) != 0;
			control->all_pixels_on = raw_control.all_pixels_on != 0;
		}
		return copied;
	}

	size_t ePSCPU::LcdRawSize() const {
		return machine_state_lcd_raw_size(state_);
	}

	bool ePSCPU::CaptureLcdControlLocked(Eps6800LcdControl& control) const {
		machine_lcd_control raw_control{};
		if (!machine_state_lcd_get_control(state_, &raw_control))
			return false;
		control.lcdarh = raw_control.lcdarh;
		control.lcdcon = raw_control.lcdcon;
		control.contrast = raw_control.contrast;
		control.display_on = (raw_control.lcdcon & BIT_LCD_ON) != 0;
		control.blanked = (raw_control.lcdcon & BIT_LCD_BLANK) != 0;
		control.all_pixels_on = raw_control.all_pixels_on != 0;
		return true;
	}

	bool ePSCPU::CaptureLcdSnapshotLocked(
		std::vector<uint8_t>& raw, Eps6800LcdControl& control) const {
		const size_t size = machine_state_lcd_raw_size(state_);
		raw.resize(size);
		if (machine_state_lcd_copy_raw_memory(state_, raw.data(), raw.size()) != size ||
			!CaptureLcdControlLocked(control))
			return false;
		return true;
	}

	void ePSCPU::AppendLcdHistoryEventLocked(
		uint32_t offset, uint8_t old_value, uint8_t new_value,
		const Eps6800LcdControl& control) {
		const uint64_t seq = ++lcd_history_next_seq_;
		if (lcd_history_incomplete_ || lcd_history_events_.size() >= kLcdHistoryCapacity) {
			lcd_history_incomplete_ = true;
			lcd_history_events_.clear();
			return;
		}
		lcd_history_events_.push_back({seq, SteadyNowNs(), offset, old_value, new_value, control});
	}

	void ePSCPU::ResetLcdHistoryLocked() {
		lcd_history_events_.clear();
		lcd_history_incomplete_ = false;
		++lcd_history_epoch_;
		lcd_history_next_seq_ = 0;
		lcd_history_baseline_seq_ = 0;
		lcd_history_baseline_ns_ = SteadyNowNs();
		if (!lcd_history_enabled_) {
			lcd_history_live_.clear();
			lcd_history_baseline_.clear();
			lcd_history_scratch_.clear();
			return;
		}
		if (!CaptureLcdSnapshotLocked(lcd_history_live_, lcd_history_live_control_)) {
			lcd_history_incomplete_ = true;
			return;
		}
		lcd_history_baseline_ = lcd_history_live_;
		lcd_history_baseline_control_ = lcd_history_live_control_;
		lcd_history_scratch_.resize(lcd_history_live_.size());
	}

	void ePSCPU::SetLcdHistoryEnabled(bool enabled) {
		const std::lock_guard lock(state_mutex_);
		if (lcd_history_enabled_ == enabled)
			return;
		lcd_history_enabled_ = enabled;
		ResetLcdHistoryLocked();
	}

	bool ePSCPU::ConsumeLcdHistory(EpsLcdHistoryBatch& batch) {
		const std::lock_guard lock(state_mutex_);
		batch = {};
		if (!lcd_history_enabled_)
			return false;
		Eps6800LcdControl current_control{};
		if (!CaptureLcdSnapshotLocked(lcd_history_scratch_, current_control))
			return false;
		if (lcd_history_scratch_ != lcd_history_live_ || !(current_control == lcd_history_live_control_)) {
			lcd_history_incomplete_ = true;
			lcd_history_events_.clear();
			lcd_history_live_.swap(lcd_history_scratch_);
			lcd_history_live_control_ = current_control;
		}

		const uint64_t cutoff_ns = SteadyNowNs();
		batch.baseline = {lcd_history_baseline_, lcd_history_baseline_control_,
			lcd_history_epoch_, lcd_history_baseline_seq_, lcd_history_baseline_ns_};
		batch.events.assign(lcd_history_events_.begin(), lcd_history_events_.end());
		batch.cutoff = {lcd_history_live_, lcd_history_live_control_,
			lcd_history_epoch_, lcd_history_next_seq_, cutoff_ns};
		batch.complete = !lcd_history_incomplete_;

		lcd_history_baseline_ = lcd_history_live_;
		lcd_history_baseline_control_ = lcd_history_live_control_;
		lcd_history_baseline_seq_ = lcd_history_next_seq_;
		lcd_history_baseline_ns_ = cutoff_ns;
		lcd_history_events_.clear();
		lcd_history_incomplete_ = false;
		return true;
	}

	uint8_t ePSCPU::ReadByte(uint8_t address) {
		const std::lock_guard lock(state_mutex_);
		return machine_state_debug_read_byte(state_, address);
	}

	void ePSCPU::WriteByte(uint8_t address, uint8_t value) {
		const std::lock_guard lock(state_mutex_);
		machine_state_debug_write_byte(state_, address, value);
	}

	uint8_t ePSCPU::ReadDebugMemory(uint32_t linear_address) const {
		const std::lock_guard lock(state_mutex_);
		return machine_state_debug_peek_memory(state_, linear_address);
	}

	bool ePSCPU::WriteDebugMemory(uint32_t linear_address, uint8_t value) {
		const std::lock_guard lock(state_mutex_);
		const bool written = machine_state_debug_write_memory(state_, linear_address, value);
		return written;
	}

	uint32_t ePSCPU::DebugLinearMemorySize() const {
		const std::lock_guard lock(state_mutex_);
		return machine_state_debug_linear_memory_size(state_);
	}

	uint16_t ePSCPU::ReadCodeWord(uint32_t word_address) const {
		const std::lock_guard lock(state_mutex_);
		return machine_state_debug_read_rom_word(state_, word_address);
	}

	bool ePSCPU::WriteCodeWord(uint32_t word_address, uint16_t value) {
		const std::lock_guard lock(state_mutex_);
		return machine_state_debug_write_rom_word(state_, word_address, value);
	}

	uint8_t ePSCPU::ReadLcdMemory(size_t address) const {
		const std::lock_guard lock(state_mutex_);
		return machine_state_lcd_read_memory(state_, address);
	}

	bool ePSCPU::WriteLcdMemory(size_t address, uint8_t value) {
		const std::lock_guard lock(state_mutex_);
		return machine_state_lcd_write_memory(state_, address, value);
	}

	Eps6800DebugSnapshot ePSCPU::DebugSnapshot() const {
		const std::lock_guard lock(state_mutex_);
		machine_debug_snapshot raw{};
		machine_state_debug_get_snapshot(state_, &raw);
		Eps6800DebugSnapshot result{};
		result.program_counter = raw.pc;
		std::copy(std::begin(raw.registers), std::end(raw.registers), result.registers.begin());
		std::copy(std::begin(raw.wbk_registers), std::end(raw.wbk_registers), result.wbk_registers.begin());
		std::copy(std::begin(raw.stack), std::end(raw.stack), result.stack.begin());
		result.stack_pointer = raw.stack_pointer;
		result.instruction_count = instruction_count_;
		result.cycle_count = cycle_count_;
		return result;
	}

	std::string ePSCPU::BacktraceLocked() const {
		machine_debug_snapshot snapshot{};
		machine_state_debug_get_snapshot(state_, &snapshot);
		std::ostringstream stream;
		stream << "PC=" << std::hex << snapshot.pc;
		for (uint8_t i = snapshot.stack_pointer; i > 0; --i)
			stream << " <- " << snapshot.stack[i - 1];
		return stream.str();
	}

	std::string ePSCPU::GetBacktrace() const {
		const std::lock_guard lock(state_mutex_);
		return BacktraceLocked();
	}

	std::vector<uint8_t> ePSCPU::ExportRam() const {
		const std::lock_guard lock(state_mutex_);
		std::vector<uint8_t> data(machine_state_ram_image_size(state_));
		if (!machine_state_export_ram(state_, data.data(), data.size()))
			return {};
		return data;
	}

	bool ePSCPU::ImportRam(const std::vector<uint8_t>& data) {
		const std::lock_guard lock(state_mutex_);
		const bool imported = machine_state_import_ram(state_, data.data(), data.size());
		if (imported)
			ResetLcdHistoryLocked();
		return imported;
	}

	void ePSCPU::RequestContinue(bool honor_breakpoints) {
		const std::lock_guard lock(state_mutex_);
		skip_current_breakpoint_ = last_debug_stop_.reason == DebugStopReason::ExecutionBreakpoint &&
			last_debug_stop_.program_counter == machine_state_debug_program_counter(state_);
		execution_boundary_checked_ = false;
		debug_run_mode_ = DebugRunMode::Continue;
		honor_execution_breakpoints_ = honor_breakpoints;
		honor_memory_breakpoints_ = honor_breakpoints;
		last_debug_stop_ = {};
	}

	void ePSCPU::RequestStepInto() {
		const std::lock_guard lock(state_mutex_);
		skip_current_breakpoint_ = true;
		debug_run_mode_ = DebugRunMode::StepInto;
		honor_execution_breakpoints_ = true;
		honor_memory_breakpoints_ = true;
		last_debug_stop_ = {};
	}

	void ePSCPU::RequestStepOver() {
		const std::lock_guard lock(state_mutex_);
		const uint32_t pc = machine_state_debug_program_counter(state_);
		skip_current_breakpoint_ = true;
		const uint16_t word = machine_state_debug_read_rom_word(state_, pc);
		machine_debug_instruction_info instruction_info{};
		machine_state_debug_decode_instruction(state_, word, &instruction_info);
		last_debug_stop_ = {};
		honor_execution_breakpoints_ = true;
		honor_memory_breakpoints_ = true;
		if (!(instruction_info.flags & MACHINE_DEBUG_INSTRUCTION_CALL)) {
			debug_run_mode_ = DebugRunMode::StepInto;
			return;
		}
		debug_run_mode_ = DebugRunMode::StepOver;
		debug_target_pc_ = pc + instruction_info.words;
		debug_target_stack_pointer_ = machine_state_debug_stack_depth(state_);
	}

	bool ePSCPU::RequestStepOut() {
		const std::lock_guard lock(state_mutex_);
		uint8_t target_depth = 0;
		uint32_t return_pc = 0;
		if (!machine_state_debug_step_out_target(state_, &target_depth, &return_pc))
			return false;
		skip_current_breakpoint_ = true;
		debug_run_mode_ = DebugRunMode::StepOut;
		debug_target_stack_pointer_ = target_depth;
		debug_target_pc_ = return_pc;
		honor_execution_breakpoints_ = true;
		honor_memory_breakpoints_ = true;
		last_debug_stop_ = {};
		return true;
	}

	void ePSCPU::RequestRunToAddress(uint32_t word_address) {
		const std::lock_guard lock(state_mutex_);
		debug_run_mode_ = DebugRunMode::RunToAddress;
		debug_target_pc_ = word_address;
		honor_execution_breakpoints_ = true;
		honor_memory_breakpoints_ = true;
		last_debug_stop_ = {};
	}

	void ePSCPU::CancelDebugRun() {
		const std::lock_guard lock(state_mutex_);
		debug_run_mode_ = DebugRunMode::Continue;
		last_debug_stop_ = {};
	}

	void ePSCPU::RequestBreak() {
		break_requested_.store(true, std::memory_order_release);
	}

	void ePSCPU::AddExecutionBreakpoint(uint32_t word_address) {
		const std::lock_guard lock(state_mutex_);
		if (word_address >= rom_word_count_)
			return;
		if (execution_breakpoints_.try_emplace(word_address,
			Eps6800ExecutionBreakpoint{.address = word_address}).second &&
			word_address == machine_state_debug_program_counter(state_))
			execution_boundary_checked_ = false;
	}

	bool ePSCPU::ConfigureExecutionBreakpoint(const Eps6800ExecutionBreakpoint& breakpoint) {
		const std::lock_guard lock(state_mutex_);
		if (breakpoint.address >= rom_word_count_)
			return false;
		execution_breakpoints_[breakpoint.address] = breakpoint;
		if (breakpoint.address == machine_state_debug_program_counter(state_))
			execution_boundary_checked_ = false;
		return true;
	}

	void ePSCPU::RemoveExecutionBreakpoint(uint32_t word_address) {
		const std::lock_guard lock(state_mutex_);
		execution_breakpoints_.erase(word_address);
	}

	void ePSCPU::ClearExecutionBreakpoints() {
		const std::lock_guard lock(state_mutex_);
		execution_breakpoints_.clear();
	}

	std::vector<uint32_t> ePSCPU::ExecutionBreakpoints() const {
		const std::lock_guard lock(state_mutex_);
		std::vector<uint32_t> result;
		result.reserve(execution_breakpoints_.size());
		for (const auto& [address, breakpoint] : execution_breakpoints_)
			result.push_back(address);
		std::sort(result.begin(), result.end());
		return result;
	}

	std::vector<Eps6800ExecutionBreakpoint> ePSCPU::ExecutionBreakpointDetails() const {
		const std::lock_guard lock(state_mutex_);
		std::vector<Eps6800ExecutionBreakpoint> result;
		result.reserve(execution_breakpoints_.size());
		for (const auto& [address, breakpoint] : execution_breakpoints_)
			result.push_back(breakpoint);
		std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) {
			return lhs.address < rhs.address;
		});
		return result;
	}

	bool ePSCPU::AddMemoryBreakpoint(const Eps6800MemoryBreakpoint& breakpoint) {
		const std::lock_guard lock(state_mutex_);
		if (breakpoint.address >= machine_state_debug_linear_memory_size(state_))
			return false;
		auto it = std::find_if(memory_breakpoints_.begin(), memory_breakpoints_.end(), [&](const auto& item) {
			return item.address == breakpoint.address && item.write == breakpoint.write;
		});
		if (it == memory_breakpoints_.end()) {
			memory_breakpoints_.push_back(breakpoint);
		}
		else {
			/* Preserve the running hit/skip progress when an existing
			 * breakpoint is reconfigured. */
			const uint64_t preserved_hit_count = it->hit_count;
			*it = breakpoint;
			it->hit_count = preserved_hit_count;
		}
		++memory_breakpoint_version_;
		return true;
	}

	bool ePSCPU::RemoveMemoryBreakpoint(uint32_t address, bool write) {
		const std::lock_guard lock(state_mutex_);
		auto it = std::find_if(memory_breakpoints_.begin(), memory_breakpoints_.end(), [&](const auto& item) {
			return item.address == address && item.write == write;
		});
		if (it == memory_breakpoints_.end())
			return false;
		memory_breakpoints_.erase(it);
		++memory_breakpoint_version_;
		return true;
	}

	void ePSCPU::ClearMemoryBreakpoints() {
		const std::lock_guard lock(state_mutex_);
		memory_breakpoints_.clear();
		memory_break_pending_ = false;
		++memory_breakpoint_version_;
	}

	std::vector<Eps6800MemoryBreakpoint> ePSCPU::MemoryBreakpoints() const {
		const std::lock_guard lock(state_mutex_);
		return memory_breakpoints_;
	}

	uint64_t ePSCPU::MemoryBreakpointsVersion() const {
		const std::lock_guard lock(state_mutex_);
		return memory_breakpoint_version_;
	}

	std::vector<Eps6800MemoryBreakpointHit> ePSCPU::MemoryBreakpointHits(uint32_t address, bool write) const {
		const std::lock_guard lock(state_mutex_);
		std::vector<Eps6800MemoryBreakpointHit> result;
		for (const auto& hit : memory_breakpoint_hits_) {
			if (hit.address == address && hit.write == write)
				result.push_back(hit);
		}
		return result;
	}

	void ePSCPU::ClearMemoryBreakpointHits() {
		const std::lock_guard lock(state_mutex_);
		memory_breakpoint_hits_.clear();
	}

	Eps6800DebugStop ePSCPU::LastDebugStop() const {
		const std::lock_guard lock(state_mutex_);
		return last_debug_stop_;
	}

	void ePSCPU::EnableTrace(bool enabled) {
		const std::lock_guard lock(state_mutex_);
		trace_enabled_ = enabled;
	}

	void ePSCPU::ClearTrace() {
		const std::lock_guard lock(state_mutex_);
		trace_buffer_.clear();
	}

	void ePSCPU::SetTraceCapacity(size_t capacity) {
		const std::lock_guard lock(state_mutex_);
		trace_capacity_ = capacity;
		while (trace_buffer_.size() > trace_capacity_)
			trace_buffer_.pop_front();
	}

	std::vector<Eps6800TraceEntry> ePSCPU::TraceBuffer() const {
		const std::lock_guard lock(state_mutex_);
		return {trace_buffer_.begin(), trace_buffer_.end()};
	}

	uint32_t ePSCPU::PC() const {
		return ProgramCounter() << 1;
	}

	uint32_t ePSCPU::ProgramCounter() const {
		const std::lock_guard lock(state_mutex_);
		return machine_state_debug_program_counter(state_);
	}

	void ePSCPU::SetPC(uint32_t word_address) {
		const std::lock_guard lock(state_mutex_);
		machine_state_debug_set_program_counter(state_, word_address);
		execution_boundary_checked_ = false;
		skip_current_breakpoint_ = false;
	}

	void ePSCPU::SaveState(std::ostream& stream) const {
		size_t size = 0;
		machine_snapshot* snapshot = nullptr;
		{
			const std::lock_guard lock(state_mutex_);
			snapshot = machine_state_save_snapshot(state_, &size);
		}
		if (!snapshot || size > std::numeric_limits<uint32_t>::max()) {
			machine_snapshot_free(snapshot);
			throw std::runtime_error("Failed to capture EPS6800 snapshot");
		}

		const void* data = machine_snapshot_data(snapshot, &size);
		const uint32_t encoded_size = static_cast<uint32_t>(size);
		stream.write(reinterpret_cast<const char*>(&kSnapshotMagic), sizeof(kSnapshotMagic));
		stream.write(reinterpret_cast<const char*>(&encoded_size), sizeof(encoded_size));
		stream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
		machine_snapshot_free(snapshot);
		if (!stream)
			throw std::runtime_error("Failed to write EPS6800 snapshot");
	}

	void ePSCPU::LoadState(std::istream& stream) {
		const std::lock_guard lock(state_mutex_);
		if (executing_) throw std::logic_error("LoadState requires an instruction boundary");
		uint32_t magic = 0;
		uint32_t size = 0;
		stream.read(reinterpret_cast<char*>(&magic), sizeof(magic));
		stream.read(reinterpret_cast<char*>(&size), sizeof(size));
		if (!stream || magic != kSnapshotMagic || size == 0 || size > kMaximumSnapshotSize)
			throw std::runtime_error("Invalid EPS6800 snapshot header");

		std::vector<uint8_t> data(size);
		stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
		if (!stream)
			throw std::runtime_error("Truncated EPS6800 snapshot");

		const std::unique_ptr<machine_snapshot, decltype(&machine_snapshot_free)> snapshot(
			machine_snapshot_from_data(data.data(), data.size()), machine_snapshot_free);
		if (!snapshot)
			throw std::runtime_error("Invalid EPS6800 snapshot payload");
		machine_state_load_snapshot(state_, snapshot.get());
		jit.Flush();
		machine_state_debug_set_memory_access_callback(state_, &ePSCPU::MemoryAccessThunk, this);
		machine_state_set_lcd_change_callback(state_, &ePSCPU::LcdChangeThunk, this);
		ResetDebugSessionLocked(false);
	}
} // namespace casioemu
