// Stub used when U8JIT_DEV_GROUP selects another group (see CMakeLists.txt).
#include "Chipset/U8JitInsn.hpp"
#ifdef CASIOEMU_U8JIT_X64
#include "Chipset/U8JitEmitter.hpp"

namespace casioemu::jit {
	bool EmitBranch(Emitter&, const Insn&) { return false; }
} // namespace casioemu::jit
#endif
