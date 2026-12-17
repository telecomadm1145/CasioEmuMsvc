#include "CoreHooks.hpp"

std::function<void(casioemu::Chipset&, InstructionEventArgs&)> on_core_instruction;
std::function<void(casioemu::Chipset&, MemoryEventArgs&)> on_core_memory_read;
std::function<void(casioemu::Chipset&, MemoryEventArgs&)> on_core_memory_write;
std::function<void(casioemu::Chipset&, const StandaloneFunctionEventArgs&, bool)> on_core_function;
std::function<void(casioemu::Chipset&, const casioemu::MemoryBreakpointHit&)> on_core_memory_hit;

std::function<void(casioemu::CPU&, InstructionEventArgs&)> on_instruction;

std::function<void(casioemu::CPU&, const FunctionEventArgs&)> on_call_function;
std::function<void(casioemu::CPU&, const FunctionEventArgs&)> on_function_return;

std::function<void(casioemu::MMU&, MemoryEventArgs&)> on_memory_read;
std::function<void(casioemu::MMU&, MemoryEventArgs&)> on_memory_write;

std::function<void(casioemu::Chipset&, InterruptEventArgs&)> on_brk;
std::function<void(casioemu::Chipset&, InterruptEventArgs&)> on_interrupt;

std::function<void(casioemu::Chipset&)> on_reset;

std::function<void(InstructionEventArgs&)> on_eps_instruction;
std::function<void(const EpsFunctionEventArgs&)> on_eps_call_function;
std::function<void(const EpsFunctionEventArgs&)> on_eps_function_return;
std::function<void(MemoryEventArgs&)> on_eps_memory_read;
std::function<void(MemoryEventArgs&)> on_eps_memory_write;
std::function<void(casioemu::Chipset&, InterruptEventArgs&)> on_eps_interrupt;

std::function<void(const StandaloneFunctionEventArgs&)> on_t4x_call_function;
std::function<void(const StandaloneFunctionEventArgs&)> on_t4x_function_return;

namespace {
std::map<uint64_t, CoreFunctionHook> core_function_subscriptions;
uint64_t next_core_function_token = 1;
}
uint64_t SubscribeCoreFunction(CoreFunctionHook hook) {
	const auto token = next_core_function_token++;
	core_function_subscriptions.emplace(token, std::move(hook));
	return token;
}
void UnsubscribeCoreFunction(uint64_t token) { core_function_subscriptions.erase(token); }
bool HasCoreFunctionHooks() { return bool(on_core_function) || !core_function_subscriptions.empty(); }
void RaiseCoreFunction(casioemu::Chipset& chip, const StandaloneFunctionEventArgs& args, bool call) {
	RaiseEvent(on_core_function, chip, args, call);
	// A callback may unsubscribe itself; copy active observers before delivery.
	if (!core_function_subscriptions.empty()) {
		const auto observers = core_function_subscriptions;
		for (const auto& [token, hook] : observers) if (hook) hook(chip, args, call);
	}
}
