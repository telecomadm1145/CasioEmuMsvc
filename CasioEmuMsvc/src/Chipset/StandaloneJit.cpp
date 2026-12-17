#include "StandaloneJit.hpp"
#include "T4xCore.hpp"
#include "EPS6800Core/machine.h"
#include "EPS6800Core/machine_io.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <new>

#if !defined(__EMSCRIPTEN__) && !defined(ASMJIT_NO_JIT) && !defined(ASMJIT_NO_UJIT) && \
	(defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64))
#include <asmjit/ujit.h>
#if !defined(ASMJIT_NO_UJIT)
#define CEM_STANDALONE_NATIVE
#endif
#endif

namespace casioemu {
#ifdef CEM_STANDALONE_NATIVE
namespace {
	using namespace asmjit::ujit;
	using asmjit::Imm;

	// ePS: immediate-specialized, one instruction per timer/IRQ boundary.
	// T4x: bounded straight-line blocks, ending at the first control transfer.
	// Neither path calls back into the interpreter from generated code.
	struct Block {
		machine_native_instruction fn{};
		uint8_t hot{}, length{}, cycles{}, ram_addr{};
		bool page_written{};
	};
	constexpr unsigned kMaxLength = 24;
	constexpr unsigned kCompileAt = 4;
	constexpr size_t kCodeLimit = 2 * 1024 * 1024;

	struct Errors final : asmjit::ErrorHandler {
		bool failed{};
		void handle_error(asmjit::Error, const char*, asmjit::BaseEmitter*) override { failed = true; }
	};

	// AsmJit's universal compiler lowers the same register expressions to x64
	// (Win64 or SysV) and AArch64. All guest arithmetic uses 32-bit temps.
	class Emit {
	public:
		UniCompiler u;
		Gp status, regs, mem, next, operand;
		Emit(asmjit::host::Compiler& cc, asmjit::JitRuntime& rt)
			: u(&cc, rt.cpu_features(), rt.cpu_hints()) {}

		bool Begin() {
			auto* f = u.add_func(asmjit::FuncSignature::build<uint32_t, uint8_t*,
				uint8_t*, uint8_t*, uint32_t, uint32_t>());
			if (!f) return false;
			status = u.new_gp_ptr();
			regs = u.new_gp_ptr();
			mem = u.new_gp_ptr();
			next = u.new_gp32();
			operand = u.new_gp32();
			f->set_arg(0, status);
			f->set_arg(1, regs);
			f->set_arg(2, mem);
			f->set_arg(3, next);
			f->set_arg(4, operand);
			return true;
		}
		Gp Const(uint32_t v) { auto r = u.new_gp32(); u.mov(r, Imm(v)); return r; }
		Gp Read(Mem m) { auto r = u.new_gp32(); u.load_u8(r, m); return r; }
		void Write(Mem m, Gp v) { u.store_u8(m, v); }
		Gp Reg(unsigned i) { return Read(mem_ptr(regs, int32_t(i))); }
		void Set(unsigned i, Gp v) { Write(mem_ptr(regs, int32_t(i)), v); }
		Gp Select(UniCondition cond, Gp yes, Gp no) {
			auto r = u.new_gp32(); u.select(r, yes, no, cond); return r;
		}
		Gp Flag(UniCondition cond, unsigned mask) { return Select(cond, Const(mask), Const(0)); }
		Gp Add(Gp a, Gp b) { auto r = u.new_gp32(); u.add(r, a, b); return r; }
		Gp Sub(Gp a, Gp b) { auto r = u.new_gp32(); u.sub(r, a, b); return r; }
		Gp And(Gp a, Gp b) { auto r = u.new_gp32(); u.and_(r, a, b); return r; }
		Gp Or(Gp a, Gp b) { auto r = u.new_gp32(); u.or_(r, a, b); return r; }
		Gp Xor(Gp a, Gp b) { auto r = u.new_gp32(); u.xor_(r, a, b); return r; }
		Gp Add(Gp a, unsigned b) { auto r = u.new_gp32(); u.add(r, a, Imm(b)); return r; }
		Gp Sub(Gp a, unsigned b) { auto r = u.new_gp32(); u.sub(r, a, Imm(b)); return r; }
		Gp And(Gp a, unsigned b) { auto r = u.new_gp32(); u.and_(r, a, Imm(b)); return r; }
		Gp Or(Gp a, unsigned b) { auto r = u.new_gp32(); u.or_(r, a, Imm(b)); return r; }
		Gp Xor(Gp a, unsigned b) { auto r = u.new_gp32(); u.xor_(r, a, Imm(b)); return r; }
		Gp Shl(Gp a, unsigned b) { auto r = u.new_gp32(); u.shl(r, a, Imm(b)); return r; }
		Gp Shr(Gp a, unsigned b) { auto r = u.new_gp32(); u.shr(r, a, Imm(b)); return r; }
		Gp SignedByte(Gp a) { return Sub(Xor(a, 128), 128); }
	};

	template<class Lower>
	bool Compile(asmjit::JitRuntime& rt, Block& block, size_t& bytes, Lower lower) {
		Errors errors;
		asmjit::CodeHolder code;
		if (code.init(rt.environment(), rt.cpu_features()) != asmjit::Error::kOk) return false;
		code.set_error_handler(&errors);
		asmjit::host::Compiler cc(&code);
		Emit e(cc, rt);
		if (!e.Begin()) return false;
		const auto result = lower(e);
		if (errors.failed || e.u.ret(result) != asmjit::Error::kOk ||
			e.u.end_func() != asmjit::Error::kOk || e.u.finalize() != asmjit::Error::kOk ||
			errors.failed || rt.add(&block.fn, &code) != asmjit::Error::kOk) return false;
		bytes = code.code_size();
		return true;
	}

	bool CanT4x(uint16_t word) {
		const unsigned op = word >> 10, variant = (word >> 8) & 3, index = (word >> 4) & 63;
		switch (op) {
		case 0: return word < 0x40 || variant == 2; // NOP, skip; HALT / RET stay in the core
		case 1: return variant >= 2;                  // table reads stay in the core
		case 2: case 5: return variant == 0 || variant == 2;
		case 3: case 8: case 9: case 12: case 13: return true;
		case 14: case 15: case 20: return index < 8; // never bypass RegisterEffects or a key read
		default: return (op >= 16 && op <= 29) || (op >= 32 && op <= 35) || op >= 44;
		}
	}

	Gp LowerT4x(Emit& e, const uint16_t* rom, uint16_t start, Block& block) {
		bool page = false;
		Gp pc;
		const auto source = [&](unsigned i) { return i ? e.Reg(i) : e.Const(0); };
		const auto bank = [&] { return e.Shl(e.And(e.Reg(0), 12), 6); };
		const auto work = [&](Gp i) { return mem_ptr(e.mem, e.u.gpz(i)); };
		const auto cursor = [&] {
			return e.Or(bank(), e.Or(e.Shl(e.And(e.Reg(3), 15), 4), e.And(e.Reg(2), 15)));
		};
		const auto lcdWriteback = [&] {
			// The interpreter forces this cell *after every instruction*. Coalesce
			// only until the next possible observer; an aliased read must see 15.
			const auto cell = mem_ptr(e.mem, 0x28a);
			e.Write(cell, e.Select(test_z(e.Reg(22), Imm(2)), e.Const(15), e.Read(cell)));
		};
		for (unsigned i = 0; i < block.length; ++i) {
			const uint16_t here = uint16_t(start + i), word = rom[here];
			const unsigned op = word >> 10, variant = (word >> 8) & 3;
			const unsigned lo = word & 15, mid = (word >> 4) & 15;
			const unsigned src = mid & 7, dst = (word >> 7) & 7, index = (word >> 4) & 63;
			const bool old_page = page;
			page = false;
			unsigned cost = 1;
			const bool touches_work = (op >= 1 && op <= 9) || op == 14 || op == 15 || (op >= 32 && op <= 35);
			if (i && touches_work) lcdWriteback();

			const auto arithmetic = [&](Gp result, Gp previous, bool compare = false) {
				const auto value = e.And(result, 15);
				const auto zero = e.Flag(test_z(compare ? result : value), 2);
				const auto carry = e.Flag(ucmp_gt(result, Imm(15)), 1);
				e.Set(0, e.Or(e.And(previous, 12), e.Or(zero, carry)));
				return value;
			};
			switch (op) {
			case 0:
				if (variant == 2) { pc = e.Add(source(lo & 7), here + 1); cost = 2; }
				break;
			case 1: {
				const auto address = cursor();
				if (variant == 2) {
					e.Write(work(address), e.Const(lo));
					e.Set(2, e.And(e.Add(e.Reg(2), mid), 15));
				} else {
					e.Write(work(e.And(address, 0x3fe)), e.Const(lo));
					e.Write(work(e.Or(address, 1)), e.Const(mid));
				}
				break;
			}
			case 2: case 3: {
				const auto cell = work(cursor());
				const auto previous = e.Reg(0), a = e.Read(cell);
				cost = 2;
				if (op == 2) {
					e.Write(cell, arithmetic(variant ? e.Sub(a, lo) : e.Add(a, lo), previous));
				} else if (variant == 3) {
					cost = 0; // The original CMP costs zero.
					arithmetic(e.Sub(a, lo), previous, true);
				} else {
					const auto v = variant == 0 ? e.And(a, lo) : variant == 1 ? e.Or(a, lo) : e.Xor(a, lo);
					e.Write(cell, v);
					e.Set(0, e.Or(e.And(previous, 13), e.Flag(test_z(v), 2)));
				}
				break;
			}
			case 5: {
				const auto dest = work(cursor()), other = work(e.Or(bank(), word & 255));
				const auto value = e.Read(other);
				if (variant == 2) e.Write(other, e.Read(dest));
				e.Write(dest, value);
				cost = variant == 2 ? 4 : 2;
				break;
			}
			case 8: case 9: case 12: case 13: {
				const auto previous = e.Reg(0), value = op < 10 ? e.Read(work(cursor())) : source(src);
				const unsigned n = (word & 3) + 1;
				const auto carry = e.Flag(test_nz(value, Imm(1u << ((op & 1) ? 4 - n : n - 1))), 1);
				if (dst) e.Set(dst, (op & 1) ? e.And(e.Shl(value, n), 15) : e.Shr(value, n));
				e.Set(0, e.Or(e.And(previous, 14), carry));
				page = dst == 7;
				break;
			}
			case 14:
				e.Set(index, e.Read(work(cursor())));
				page = index == 7;
				break;
			case 15:
				e.Write(work(cursor()), e.Reg(index));
				break;
			case 16: case 17: case 18: case 19: case 21: case 23: {
				const auto previous = e.Reg(0), a = source(src);
				auto b = (op == 16 || op == 18) ? e.Const(lo) : source(lo & 7);
				if (op == 21 || op == 23) b = e.Add(b, e.And(previous, 1));
				const auto value = arithmetic(op == 18 || op == 19 || op == 23 ? e.Sub(a, b) : e.Add(a, b), previous);
				// r0 as destination is overwritten by flags, using pre-instruction r0.
				if (dst) e.Set(dst, value);
				page = dst == 7;
				break;
			}
			case 20:
				e.Set(index, e.Const(lo));
				page = index == 7;
				break;
			case 22:
				e.Set(variant * 2, e.Const(lo));
				e.Set(variant * 2 + 1, e.Const(mid));
				page = variant == 3;
				break;
			case 24: case 25: case 26: case 27: case 28: case 29: {
				const auto previous = e.Reg(0), a = source(src), b = op & 1 ? source(lo & 7) : e.Const(lo);
				const auto v = op < 26 ? e.And(a, b) : op < 28 ? e.Or(a, b) : e.Xor(a, b);
				if (dst) e.Set(dst, v);
				e.Set(0, e.Or(e.And(previous, 13), e.Flag(test_z(v), 2)));
				page = dst == 7;
				break;
			}
			case 32: case 33: case 34: case 35:
				e.Write(work(e.Or(bank(), (word >> 4) & 255)), e.Const(lo));
				break;
			default: {
				const unsigned target = (here & 0xf000) | (word & 0xfff);
				if (op >= 60) {
					const auto dynamic = e.Or(e.Shl(e.Reg(7), 12), word & 0xfff);
					pc = i ? (old_page ? dynamic : e.Const(target))
						: e.Select(test_nz(e.operand), dynamic, e.Const(target));
				} else {
					const auto flags = e.Reg(0);
					const auto mask = Imm(op < 52 ? 2 : 1);
					const auto cond = (op & 4) ? test_nz(flags, mask) : test_z(flags, mask);
					pc = e.Select(cond, e.Const(target), e.Const(here + 1));
				}
				break;
			}
			}
			block.cycles += uint8_t(cost);
		}
		lcdWriteback();
		block.page_written = page;
		return pc.is_valid() ? pc : e.Const(start + block.length);
	}

	// Match explicitly; never infer that an unknown encoding is a NOP.
	bool EpsLiteral(uint16_t w) {
		return w <= 1 || (w & 0xfffe) == 0x20 || (w & 0xe000) == 0xc000 ||
			(w >= 0x4000 && w < 0x4f00);
	}
	bool EpsDirect(uint16_t w) {
		const auto op = w >> 8;
		return (w & 0x80) && ((op >= 1 && op <= 0x2a && op != 0x27) ||
			(op >= 0x4f && op <= 0x7f));
	}

	Gp LowerEps(Emit& e, uint16_t w, eps_variant variant, bool direct) {
		const unsigned op = w >> 8, imm = w & 255;
		const auto status = mem_ptr(e.status);
		const auto cell = mem_ptr(e.mem);
		const auto f = e.Read(status);
		const auto a = e.Reg(REG_ACC);
		// Direct opcodes always have a pretranslated, unobserved RAM operand.
		// For literal instructions the native leaf never dereferences mem.
		const auto x = direct ? e.Read(cell) : e.Const(imm);
		const auto acc = [&](Gp value) { e.Set(REG_ACC, value); };
		const auto dest = [&](Gp value) {
			if (direct && (op & 1)) e.Write(cell, value);
			else acc(value);
		};
		const auto flags = [&](unsigned mask, Gp bits) {
			e.Write(status, e.Or(e.And(f, 255 ^ mask), bits));
		};
		const auto zero = [&](Gp value) { return e.Flag(test_z(value, Imm(255)), BIT_STATUS_Z); };
		const auto branch = [&](UniCondition cond) {
			return e.Select(cond, e.Or(e.And(e.next, 0xffff0000u), e.operand), e.Add(e.next, 1));
		};
		const auto swap = [&](Gp v) { return e.Or(e.Shr(v, 4), e.Shl(v, 4)); };

		if (w <= 1) {
			if (w) e.Write(status, e.Or(f, BIT_STATUS_TO | BIT_STATUS_PD));
		} else if ((w & 0xfffe) == 0x20) {
			return e.Or(e.operand, (w & 1) << 16);
		} else if ((w & 0xe000) == 0xc000) {
			return e.Or(e.And(e.next, 0xffffe000u), w & 0x1fff);
		} else if (op >= 0x58) {
			const unsigned mask = 1u << (op & 7);
			switch (op >> 3) {
			case 11: return branch(test_z(x, Imm(mask)));
			case 12: return branch(test_nz(x, Imm(mask)));
			case 13: e.Write(cell, e.And(x, 255 ^ mask)); break;
			case 14: e.Write(cell, e.Or(x, mask)); break;
			case 15: e.Write(cell, e.Xor(x, mask)); break;
			}
		} else switch (op) {
		case 0x40: e.Set(REG_TABPTRL, x); break;
		case 0x41: e.Set(REG_TABPTRM, x); break;
		case 0x42: e.Set(REG_TABPTRH, eps_get_variant_traits(variant)->cpu.full_tabptrh
			? x : e.And(x, MASK_TABPTRH)); break;
		case 0x43: e.Set(REG_BSR, eps_variant_is_6009(variant) || eps_variant_is_9500(variant)
			? e.And(x, eps_ram_page_mask(variant)) : x); break;
		case 0x4e: acc(x); break;
		case 0x20: acc(x); flags(BIT_STATUS_Z, zero(x)); break;
		case 0x21: e.Write(cell, a); break;
		case 0x24: e.Write(cell, e.Const(0)); flags(BIT_STATUS_Z, e.Const(BIT_STATUS_Z)); break;
		case 0x25: flags(BIT_STATUS_Z, zero(x)); break;
		case 0x02: case 0x03: case 0x44:
		case 0x04: case 0x05: case 0x45:
		case 0x06: case 0x07: case 0x46:
		case 0x08: case 0x09: {
			const unsigned logic = direct ? op >> 1 : op - 0x43;
			const auto v = logic == 1 ? e.Or(a, x) : logic == 2 ? e.And(a, x)
				: logic == 3 ? e.Xor(a, x) : e.Xor(x, 255);
			flags(BIT_STATUS_Z, zero(v)); dest(v);
			break;
		}
		case 0x10: case 0x11: case 0x12: case 0x13:
		case 0x16: case 0x17: case 0x18: case 0x19:
		case 0x4a: case 0x4b: case 0x4c: case 0x4d: {
			// SUB is operand minus ACC, C is no-borrow; SLE/SGE describe
			// the *wide signed* result, not the wrapped byte.
			const bool sub = direct ? op >= 0x16 : op >= 0x4c;
			const bool carry_in = direct ? (op == 0x12 || op == 0x13 || op >= 0x18) : (op & 1);
			const auto carry = carry_in ? e.And(sub ? e.Xor(f, 1) : f, 1) : e.Const(0);
			const auto combine = [&](Gp lhs, Gp rhs) {
				return sub ? e.Sub(lhs, e.Add(rhs, carry)) : e.Add(lhs, e.Add(rhs, carry));
			};
			const auto wide = combine(x, a);
			const auto digit = combine(e.And(x, 15), e.And(a, 15));
			const auto sign = combine(e.SignedByte(x), e.SignedByte(a));
			const auto c = e.Flag(sub ? ucmp_le(wide, Imm(255)) : ucmp_gt(wide, Imm(255)), BIT_STATUS_C);
			const auto dc = e.Flag(sub ? ucmp_le(digit, Imm(15)) : ucmp_gt(digit, Imm(15)), BIT_STATUS_DC);
			const auto ov = e.Flag(ucmp_gt(e.Add(sign, 128), Imm(255)), BIT_STATUS_OV);
			const auto le = e.Flag(scmp_le(sign, Imm(0)), BIT_STATUS_SLE);
			const auto ge = e.Flag(scmp_ge(sign, Imm(0)), BIT_STATUS_SGE);
			flags(0x3f, e.Or(e.Or(c, dc), e.Or(e.Or(zero(wide), ov), e.Or(le, ge))));
			dest(wide);
			break;
		}
		case 0x14: case 0x15: case 0x1a: case 0x1b: {
			// BCD uses the CPU's complement and zero-operand rules, including
			// nondecimal inputs. Do not replace it by host decimal arithmetic.
			const bool sub = op >= 0x1a;
			const auto c = e.And(f, 1);
			const auto rhs = sub ? e.And(e.Sub(e.Sub(e.Const(0), a), e.Xor(c, 1)), 255) : a;
			auto lo = e.Add(e.And(x, 15), e.And(rhs, 15));
			if (!sub) lo = e.Add(lo, c);
			auto dc = e.Flag(ucmp_ge(lo, Imm(sub ? 16 : 10)), 1);
			const auto hi = e.Add(e.Add(e.Shr(x, 4), e.Shr(rhs, 4)), dc);
			auto co = e.Flag(ucmp_ge(hi, Imm(sub ? 16 : 10)), 1);
			if (sub) {
				dc = e.Or(dc, e.Flag(test_z(rhs, Imm(15)), 1));
				co = e.Or(co, e.Flag(test_z(rhs), 1));
			}
			const auto adjust = [&](Gp v, Gp flag) {
				const auto corrected = sub ? e.Select(test_nz(flag), v, e.Sub(v, 6))
					: e.Select(test_nz(flag), e.Add(v, 6), v);
				return e.And(corrected, 15);
			};
			const auto value = e.Or(adjust(lo, dc), e.Shl(adjust(hi, co), 4));
			flags(7, e.Or(e.Or(co, e.Shl(dc, 1)), zero(value))); dest(value);
			break;
		}
		case 0x1c: case 0x1d: case 0x1e: case 0x1f: {
			const bool dec = op >= 0x1e;
			const auto v = dec ? e.Sub(x, 1) : e.Add(x, 1);
			const auto c = e.Flag(dec ? test_nz(x) : cmp_eq(x, Imm(255)), BIT_STATUS_C);
			const auto ov = e.Flag(cmp_eq(x, Imm(dec ? 128 : 127)), BIT_STATUS_OV);
			flags(BIT_STATUS_C | BIT_STATUS_Z | BIT_STATUS_OV, e.Or(c, e.Or(ov, zero(v))));
			dest(v);
			break;
		}
		case 0x0a: case 0x0b: case 0x0c: case 0x0d: case 0x22: case 0x23: {
			const bool left = op == 0x0c || op == 0x0d || op == 0x23;
			const auto c = e.And(f, 1);
			const auto result = left ? e.Or(e.Shl(x, 1), c) : e.Or(e.Shr(x, 1), e.Shl(c, 7));
			if (op < 0x20) {
				flags(1, left ? e.Shr(x, 7) : e.And(x, 1)); dest(result);
			} else acc(result);
			break;
		}
		case 0x0e: case 0x0f: dest(swap(x)); break;
		case 0x26: e.Write(cell, e.Or(e.And(x, 240), e.And(a, 15))); break;
		case 0x28: e.Write(cell, e.Or(e.And(x, 15), e.Shl(a, 4))); break;
		case 0x29: acc(e.And(x, 15)); break;
		case 0x2a: acc(e.Shr(x, 4)); break;
		case 0x01: case 0x4f: case 0x52: case 0x53:
			acc(e.Or(e.And(a, 240), op == 0x01 || op == 0x52 ? e.And(x, 15) : e.Shr(x, 4)));
			if (op == 0x01) e.Write(cell, e.Or(e.Shr(x, 4), e.Shl(a, 4)));
			if (op == 0x4f) e.Write(cell, e.Or(e.Shl(x, 4), e.And(a, 15)));
			if (op == 0x52) e.Write(cell, e.Or(e.And(x, 240), e.And(a, 15)));
			if (op == 0x53) e.Write(cell, e.Or(e.And(x, 15), e.Shl(a, 4)));
			break;
		case 0x54: e.Write(cell, a); acc(x); break;
		case 0x50: case 0x51: {
			const auto v = e.And(e.Sub(x, 1), 255);
			dest(v);
			return branch(test_nz(v));
		}
		case 0x47: case 0x55: return branch(ucmp_ge(a, x));
		case 0x48: case 0x56: return branch(ucmp_le(a, x));
		case 0x49: case 0x57: return branch(cmp_eq(a, x));
		}
		return e.next;
	}
} // namespace

struct StandaloneJit::Impl {
	asmjit::JitRuntime runtime;
	std::array<Block, 65536> slots{};
	size_t live_bytes{};
	bool populated{};

	void Clear() {
		runtime.reset();
		slots.fill({});
		live_bytes = 0;
		populated = false;
	}
	template<class Lower>
	bool Install(Block& b, StandaloneJitStats& stats, Lower lower) {
		size_t bytes = 0;
		if (!Compile(runtime, b, bytes, lower)) {
			b.fn = nullptr;
			++stats.compile_failures;
			return false;
		}
		live_bytes += bytes;
		stats.code_bytes += bytes;
		++stats.blocks;
		return true;
	}
};

bool StandaloneJit::Supported() { return true; }

void StandaloneJit::Flush() {
	// The editor can patch a whole image through consecutive byte writes.
	// Clear even cold negative entries, but only once per burst of writes.
	if (!impl || !impl->populated) return;
	impl->Clear();
	++stats.flushes;
}

unsigned StandaloneJit::RunT4x(T4xCore& core, unsigned budget) {
	auto& s = core.state;
	// The owning mutex prevents inputs, timers, debugger writes or ROM changes
	// inside a block. CPU-generated interrupts, hooks and stops require the
	// normal instruction boundary. Hardware register effects end the block.
	if (!budget || core.instruction_hook || core.memory_hook || core.tracking_memory ||
		core.run_mode != DebugStopReason::None || !core.execution_breakpoints.empty() ||
		s.halted || s.pending) return 0;
	if (impl->live_bytes >= kCodeLimit) Flush();
	auto& block = impl->slots[s.pc];
	if (!block.fn) {
		impl->populated = true;
		if (block.hot >= kCompileAt || ++block.hot < kCompileAt) return 0;
		for (unsigned i = 0; i < std::min(budget, kMaxLength); ++i) {
			const auto word = core.rom[uint16_t(s.pc + i)];
			if (!CanT4x(word)) break;
			++block.length;
			if (word >= 0xb000 || (word & 0xff00) == 0x0200) break;
		}
		if (!block.length) return 0;
		if (!impl->Install(block, stats, [&](Emit& e) {
				return LowerT4x(e, core.rom.data(), s.pc, block);
			})) return 0;
	}
	// Do not round small caller budgets up to the size of a cached block.
	if (block.length > budget) return 0;
	core.instruction_pc = uint16_t(s.pc + block.length - 1);
	s.pc = uint16_t(block.fn(nullptr, s.reg.data(), s.work.data(), 0, s.page_written));
	s.page_written = block.page_written;
	s.cycles += block.cycles;
	s.instructions += block.length;
	++stats.block_runs;
	stats.native_instructions += block.length;
	return block.length;
}

bool StandaloneJit::RunEps(machine_state* state, uint32_t instruction, bool observe_memory,
	uint8_t cycles, bool tick_timer, uint32_t timer1_cycles) {
	// Key by *fetched opcode*, not address: bank/flash writes, ROM reloads
	// and changing a branch's second word cannot leave stale translations.
	// The PC, second word and RAM bank are live inputs on every invocation.
	const uint16_t word = uint16_t(instruction >> 16);
	if (impl->live_bytes >= kCodeLimit) Flush();
	auto& block = impl->slots[word];
	if (!block.fn) {
		impl->populated = true;
		if (block.hot >= kCompileAt || ++block.hot < kCompileAt) return false;
		const bool direct = EpsDirect(word);
		if (!direct && !EpsLiteral(word)) return false;
		if (direct) block.ram_addr = uint8_t(word);
		if (!impl->Install(block, stats, [&](Emit& e) {
				return LowerEps(e, word, machine_state_variant(state), direct);
			})) return false;
	}
	if (observe_memory && block.ram_addr) return false;
	if (!machine_state_try_native_instruction(state, block.fn, instruction, block.ram_addr,
			cycles, tick_timer, timer1_cycles)) return false;
	++stats.block_runs;
	++stats.native_instructions;
	return true;
}
#else
struct StandaloneJit::Impl {};
bool StandaloneJit::Supported() { return false; }
void StandaloneJit::Flush() {}
unsigned StandaloneJit::RunT4x(T4xCore&, unsigned) { return 0; }
bool StandaloneJit::RunEps(machine_state*, uint32_t, bool, uint8_t, bool, uint32_t) { return false; }
#endif

StandaloneJit::StandaloneJit() = default;
StandaloneJit::~StandaloneJit() = default;
void StandaloneJit::SetEnabled(bool enable) {
	if (!enable && enabled) Flush();
	if (enable && Supported() && !impl) {
		impl.reset(new (std::nothrow) Impl);
		if (!impl) ++stats.compile_failures;
	}
	enabled = enable && bool(impl);
}
} // namespace casioemu
