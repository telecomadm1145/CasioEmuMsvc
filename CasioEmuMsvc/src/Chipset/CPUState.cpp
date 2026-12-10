#include "CPU.hpp"
#include "Chipset.hpp"
#include "Emulator.hpp"

namespace casioemu {

U8State CPU::CaptureState() const {
	U8State state{};
	for (size_t i = 0; i < 16; ++i) {
		state.r[i] = reg_r[i].raw;
		state.cr[i] = reg_cr[i].raw;
	}
	for (size_t i = 0; i < 4; ++i) {
		state.elr[i] = reg_elr[i].raw;
		state.ecsr[i] = reg_ecsr[i].raw;
		state.epsw[i] = reg_epsw[i].raw;
	}
	state.pc = reg_pc.raw;
	state.csr = reg_csr.raw;
	state.sp = reg_sp.raw;
	state.ea = reg_ea.raw;
	state.dsr = reg_dsr.raw;
	state.last_dsr = impl_last_dsr;
	state.fetch_addition = fetch_addition;
	state.cpu_run_stat = cpu_run_stat;
	state.mi_blocked = emulator.chipset.isMIBlocked;
	return state;
}

void CPU::RestoreState(const U8State& state) {
	for (size_t i = 0; i < 16; ++i) {
		reg_r[i].raw = state.r[i];
		reg_cr[i].raw = state.cr[i];
	}
	for (size_t i = 0; i < 4; ++i) {
		reg_elr[i].raw = state.elr[i];
		reg_ecsr[i].raw = state.ecsr[i];
		reg_epsw[i].raw = state.epsw[i];
	}
	reg_pc.raw = state.pc;
	reg_csr.raw = state.csr;
	reg_sp.raw = state.sp;
	reg_ea.raw = state.ea;
	reg_dsr.raw = state.dsr;
	impl_last_dsr = state.last_dsr;
	fetch_addition = state.fetch_addition;
	cpu_run_stat = state.cpu_run_stat;
	emulator.chipset.isMIBlocked = state.mi_blocked;
}

} // namespace casioemu
