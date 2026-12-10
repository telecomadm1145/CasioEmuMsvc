// Stub used when U8JIT_DEV_GROUP selects another group (see CMakeLists.txt).
#include "Chipset/U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_A64
#include "Chipset/U8JitEmitterA64.hpp"

namespace casioemu::jit::a64 {
	bool EmitBranch(Emitter&, const Insn&) { return false; }
} // namespace casioemu::jit::a64
#endif
