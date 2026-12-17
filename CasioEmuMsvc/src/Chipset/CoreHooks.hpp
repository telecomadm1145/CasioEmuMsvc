#pragma once
#include "Chipset/Chipset.hpp"
#include <functional>
#include <string>

// this is the new cpp style hook library
// for script & ui

struct FunctionEventArgs {
	uint32_t pc{};
	uint32_t lr{};
};
struct MemoryEventArgs {
	uint32_t offset{};
	bool handled{};
	uint8_t value{};
};
struct InterruptEventArgs {
	uint8_t index{};
	bool handled{};
};
struct InstructionEventArgs {
	uint32_t pc_before;
	uint32_t pc_after;
	bool should_break{};
	uint8_t stack_pointer{};
};
struct StandaloneFunctionEventArgs {
	FunctionEventArgs function{};
	uint32_t accumulator{};
	std::string backtrace;
};

using EpsFunctionEventArgs = StandaloneFunctionEventArgs;
// Shared hooks use the machine as sender. Legacy symbols remain for plugins.
extern std::function<void(casioemu::Chipset&, InstructionEventArgs&)> on_core_instruction;
extern std::function<void(casioemu::Chipset&, MemoryEventArgs&)> on_core_memory_read;
extern std::function<void(casioemu::Chipset&, MemoryEventArgs&)> on_core_memory_write;
extern std::function<void(casioemu::Chipset&, const StandaloneFunctionEventArgs&, bool)> on_core_function;
using CoreFunctionHook = std::function<void(casioemu::Chipset&, const StandaloneFunctionEventArgs&, bool)>;
// Optional consumers can unsubscribe without disturbing plugin hook chains.
uint64_t SubscribeCoreFunction(CoreFunctionHook hook);
void UnsubscribeCoreFunction(uint64_t token);
bool HasCoreFunctionHooks();
void RaiseCoreFunction(casioemu::Chipset& chip, const StandaloneFunctionEventArgs& args, bool call);
extern std::function<void(casioemu::Chipset&, const casioemu::MemoryBreakpointHit&)> on_core_memory_hit;
extern std::function<void(const StandaloneFunctionEventArgs&)> on_t4x_call_function;
extern std::function<void(const StandaloneFunctionEventArgs&)> on_t4x_function_return;

extern std::function<void(casioemu::CPU&, InstructionEventArgs&)> on_instruction;

extern std::function<void(casioemu::CPU&, const FunctionEventArgs&)> on_call_function;
extern std::function<void(casioemu::CPU&, const FunctionEventArgs&)> on_function_return;

extern std::function<void(casioemu::MMU&, MemoryEventArgs&)> on_memory_read;
extern std::function<void(casioemu::MMU&, MemoryEventArgs&)> on_memory_write;

extern std::function<void(casioemu::Chipset&, InterruptEventArgs&)> on_brk;
extern std::function<void(casioemu::Chipset&, InterruptEventArgs&)> on_interrupt;

extern std::function<void(casioemu::Chipset&)> on_reset;

// EPS6800-neutral hooks avoid pretending that the EPS core is the nX-U8 CPU/MMU.
extern std::function<void(InstructionEventArgs&)> on_eps_instruction;
extern std::function<void(const EpsFunctionEventArgs&)> on_eps_call_function;
extern std::function<void(const EpsFunctionEventArgs&)> on_eps_function_return;
extern std::function<void(MemoryEventArgs&)> on_eps_memory_read;
extern std::function<void(MemoryEventArgs&)> on_eps_memory_write;
extern std::function<void(casioemu::Chipset&, InterruptEventArgs&)> on_eps_interrupt;

#define RaiseEvent(func, ...)                              \
	do {                                                    \
		if (auto raised_event_callback = (func))             \
			raised_event_callback(__VA_ARGS__);               \
	} while (false)

template <class... TArgs>
inline void SetupHook(std::function<void(TArgs...)>& func, auto lambda) {
	if (!func) {
		func = lambda;
	}
	else {
		func = [orig = func, lambda](TArgs... args) {
			orig(args...);
			lambda(args...);
		};
	}
}
