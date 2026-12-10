#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace casioemu {

// A value snapshot at an instruction boundary. No pointers, register names or
// debug stack. Keep the legacy register objects as the live storage until their
// public GUI/plugin users have migrated; this type does not change their ABI.
// Even 8-bit registers use uint16_t here to preserve RegisterStub::raw exactly.
// This is an internal comparison/transfer format, not the on-disk save format.
struct U8State {
	uint16_t r[16], cr[16];
	uint16_t pc, csr, elr[4], ecsr[4], epsw[4], sp, ea, dsr;
	uint8_t last_dsr;
	size_t fetch_addition;
	bool cpu_run_stat, mi_blocked;
};

static_assert(std::is_trivial_v<U8State> && std::is_standard_layout_v<U8State>);

} // namespace casioemu
