/* Emulated machine runtime execution */

#include "machine_io.h"
#include "machine_internal.h"

enum {
	MACHINE_FRAME_ACTIVE_CHUNKS = 20,
	MACHINE_FRAME_IDLE_CHUNKS = 20,
	MACHINE_FRAME_CHUNK_CYCLES = 100
};

static uint16_t machine_read_rom_word(uint32_t addr, void *user) {
	struct machine_state *state = (struct machine_state *)user;
	return rom_read_word(&state->rom, addr);
}

void machine_state_bind_modules(struct machine_state *state) {
	cpu_connect_mmio_state(&state->cpu, &state->mmio);
	cpu_set_rom_reader_state(&state->cpu, machine_read_rom_word, state);
	kbd_connect_bus_state(&state->kbd, &state->cpu, &state->mmio);
	lcd_connect_mmio_state(&state->lcd, &state->mmio);
	timer_connect_bus_state(&state->timer, &state->cpu, &state->mmio);
	mmio_connect_cpu_state(&state->mmio, &state->cpu);
	mmio_connect_peripherals_state(&state->mmio, &state->kbd, &state->lcd, &state->timer);
}

static void machine_state_tick_scheduled_peripherals(
	struct machine_state *state,
	uint32_t timer_cycles,
	uint32_t keyboard_cycles,
	bool tick_fast_timers,
	uint32_t timer1_cycles
) {
	const enum cpu_mode mode = state->cpu.mode;

	if (mode == CPU_MODE_IDLE) {
		if (timer1_cycles)
			timer_tick_idle_state(&state->timer, timer1_cycles);
	}
	else if (mode != CPU_MODE_SLEEP) {
		if (tick_fast_timers)
			timer_tick_fast_state(&state->timer, timer_cycles);
		if (timer1_cycles)
			timer_tick_idle_state(&state->timer, timer1_cycles);
	}
	kbd_tick_state(&state->kbd, keyboard_cycles);
}

void machine_state_advance_cycles_split(
	struct machine_state *state,
	uint32_t cycles,
	bool tick_fast_timers,
	bool tick_timer1
) {
	if (!state)
		return;

	cpu_loop_state(&state->cpu, cycles);
	machine_state_tick_scheduled_peripherals(
		state, cycles, cycles, tick_fast_timers, tick_timer1 ? cycles : 0);
}

void machine_state_advance_instruction_cycles(
	struct machine_state *state,
	uint32_t timer_cycles,
	bool tick_fast_timers,
	uint32_t timer1_cycles
) {
	if (!state)
		return;

	cpu_loop_state(&state->cpu, 1);
	machine_state_tick_scheduled_peripherals(
		state, timer_cycles, 1, tick_fast_timers, timer1_cycles);
}

bool machine_state_try_native_instruction(
	struct machine_state *state, machine_native_instruction native,
	uint32_t instruction, uint8_t ram_addr, uint32_t timer_cycles,
	bool tick_fast_timers, uint32_t timer1_cycles
) {
	if (!state || !native || (ram_addr && ram_addr < 0x80))
		return false;
	struct cpu_state *cpu = &state->cpu;
	struct mmio_state *mmio = &state->mmio;
	/* cpu_loop_state can change PC before fetching. RPT, trace, pending
	 * interrupts and stopped clocks always use that exact path. */
	if (cpu->int_pending || cpu->rpt_target_pc || cpu->sleep_repeat_pc ||
		cpu->trace.write_fn || (cpu->mode != CPU_MODE_SLOW && cpu->mode != CPU_MODE_FAST))
		return false;
	const bool pch = eps_has_pch(mmio->variant);
	uint8_t *r = mmio->regs;
	const uint32_t mirror = r[REG_PCL] | ((uint32_t)r[REG_PCM] << 8) |
		(pch ? (uint32_t)r[REG_PCH] << 16 : 0);
	if (cpu->pc != mirror)
		return false;
	uint8_t *cell = NULL;
	if (ram_addr) {
		const uint32_t address = mmio_direct_ram_address(mmio, ram_addr);
		if (address >= MMIO_RAM_COUNT)
			return false;
		cell = &mmio->ram[address];
	}
	const uint32_t pc = native(&cpu->status, r, cell, cpu->pc + 1, instruction & 0xffffu);
	cpu->pc = pc;
	r[REG_PCL] = (uint8_t)pc;
	r[REG_PCM] = (uint8_t)(pc >> 8);
	if (pch)
		r[REG_PCH] = (uint8_t)(pc >> 16);
	machine_state_tick_scheduled_peripherals(state, timer_cycles, 1, tick_fast_timers, timer1_cycles);
	return true;
}

void machine_state_tick_timer1(struct machine_state *state, uint32_t cycles) {
	if (state && cycles != 0 && state->cpu.mode != CPU_MODE_SLEEP)
		timer_tick_idle_state(&state->timer, cycles);
}

void machine_state_tick_idle_timer1(struct machine_state *state, uint32_t cycles) {
	if (!state || cycles == 0) {
		return;
	}

	if (state->cpu.mode == CPU_MODE_IDLE) {
		timer_tick_idle_state(&state->timer, cycles);
	}
}

void machine_state_advance_cycles(struct machine_state *state, uint32_t cycles, bool tick_timer) {
	machine_state_advance_cycles_split(state, cycles, tick_timer, tick_timer);
}

static void machine_state_run_chunks(struct machine_state *state, int chunks, bool tick_timer) {
	int i;

	for (i = 0; i < chunks; i++) {
		machine_state_advance_cycles(state, MACHINE_FRAME_CHUNK_CYCLES, tick_timer);
	}
}

void machine_state_run_frame(struct machine_state *state) {
	if (!state) {
		return;
	}

	machine_state_run_chunks(state, MACHINE_FRAME_ACTIVE_CHUNKS, true);
	machine_state_run_chunks(state, MACHINE_FRAME_IDLE_CHUNKS, false);
}


