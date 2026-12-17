#pragma once
// nX-U8 basic-block JIT (x86-64). Blocks run inside Chipset::RunCpuBatch only,
// where no peripheral, clock or interrupt event is due before the batch span
// ends. Instruction i of a block executes at batch tick t0 + i * step, exactly
// as the batch interpreter loop would execute it.
//
// A block ends after any instruction that branches, changes PSW wholesale or
// may block interrupts, and after any instruction whose bus access left direct
// pages (that access synchronized the machine; the batch must recompute its
// deadline). Instructions without a native emitter run through the interpreter
// (CPU::Next) from inside the block, so every instruction is always supported.
//
// Blocks are linked: a block that ends at a native branch or runs off its unit
// limit jumps straight into the compiled block at the new CSR:PC, while budget
// remains and no interrupt is pending. Any other exit returns to the batch
// loop. One Run call may therefore execute a chain of blocks.
//
// Blocks are compiled from the code bytes as they are at compile time and are
// not re-checked when they run. Anything that changes code (ROM patches, flash
// programming, ROM reloads) must call Chipset::InvalidateCode().
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>

namespace casioemu {
	class Emulator;
	struct U8JitStats;
	class U8Jit;

	// Passed to every compiled block. Generated code reads and writes fields
	// by offset; keep it standard-layout.
	struct U8JitContext {
		Emulator* emulator = nullptr;
		uint64_t t0 = 0, step = 1;  // batch tick of instruction 0, ticks per instruction
		uint32_t max_insns = 0;     // the chain exits once this many instructions ran
		uint32_t done = 0;          // instructions run by earlier blocks of this chain
		uint8_t exit = 0;           // set by helpers: end the block after this instruction
		uint8_t chain = 0;          // blocks may jump straight to the next block
		uint8_t pending = 0;        // a (dormant) interrupt is pending: PSW writes return
		std::exception_ptr error;   // exception caught in a helper, rethrown by Run
		U8JitStats* stats = nullptr;
		const U8Jit* owner = nullptr; // check debugger changes after a slow helper
		uint64_t generation = 0;
		uint8_t mapping = 0;
		int interpreter = 0;
	};

	struct U8JitStats {
		uint64_t blocks = 0, block_insns = 0, native_insns = 0; // compiled
		uint64_t runs = 0, executed = 0, interpreted = 0;       // executed in blocks
		uint64_t uncompilable = 0, code_bytes = 0, flushes = 0;
		uint64_t slow_accesses = 0;                             // data accesses through the MMU
	};

	class U8Jit {
	public:
		explicit U8Jit(Emulator& emulator);
		~U8Jit();
		U8Jit(const U8Jit&) = delete;
		U8Jit& operator=(const U8Jit&) = delete;

		// True on hosts with a code generator (x86-64, not WebAssembly).
		static bool Supported();
		// Whether blocks may run now: no hooks, debugger, stack tracking, debug
		// memory or other per-instruction observers that blocks would bypass.
		bool Eligible() const;
		// Runs the block at CSR:PC, and blocks linked after it, for at most
		// max_insns (>= 1) instructions. Returns the number executed, or 0 if no
		// block applies (the caller interprets one instruction).
		uint32_t Run(U8JitContext& ctx, uint32_t max_insns);
		// Drops every compiled block.
		void Flush();
		const U8JitStats& Stats() const { return stats; }

		struct Impl;

	private:
		using Fn = uint32_t (*)(U8JitContext*);
		// Returns the entry (null if nothing compiles) and the address linked
		// blocks jump to (past the entry's prolog).
		Fn Compile(uint16_t csr, uint16_t pc, const void*& body);
		Emulator& emulator;
		U8JitStats stats;
		uint64_t generation = 0;
		uint8_t mapping = 0;
		std::unique_ptr<Impl> impl;
	};
} // namespace casioemu
