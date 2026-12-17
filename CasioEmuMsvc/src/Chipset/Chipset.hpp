#pragma once
#include "Config.hpp"

#include "Ext/AbsLoader.h"
#include "ChipsetHost.hpp"
#include "InterruptSource.hpp"
#include "ICpuCore.hpp"
#include "MMURegion.hpp"

#include "Peripheral/ExternalInterrupts.hpp"
#include "Peripheral/IOPorts.hpp"
#include <condition_variable>
#include <filesystem>
#include <forward_list>
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace casioemu {
	class Emulator;
	class CPU;
	class MMU;
	class Peripheral;
	class U8Jit;

	class Chipset {
		enum InterruptIndex {
			INT_CHECKFLAG,
			INT_RESET,
			INT_BREAK,
			INT_EMULATOR,
			INT_NONMASKABLE,
			INT_MASKABLE,
			INT_SOFTWARE = 64,
			INT_COUNT = 128
		};

	public:
		enum RunMode {
			RM_STOP,
			RM_HALT,
			RM_RUN,
			RM_DEEP_HALT,
			RM_HALT_H
		};
		RunMode run_mode;

	private:
		std::forward_list<Peripheral*> peripherals;
		ChipsetHost host;
		void SetupU8Internals();
		void SetupEpsInternals();
		void ResetU8();
		void BreakU8();
		void TickU8();
		uint64_t RunU8Slice(uint64_t budget);
		uint64_t NextIdleEventIn() const;
		uint64_t ClockCallsIn(int clock, uint64_t ticks) const;
		void AdvanceQuietClocks(uint64_t ticks);
		void SaveU8State(std::ostream& os);
		void LoadU8State(std::istream& is);
		friend class U8CpuCore;
		friend class EpsCpuCore;
		friend class T4xCpuCore;

		/**
		 * A bunch of internally used methods for encapsulation purposes.
		 */
		size_t pending_interrupt_count;
		bool interrupts_active[INT_COUNT];
		void AcceptInterrupt();
		// The interrupt AcceptInterrupt handles now (0 if none is active) and
		// whether it would raise it; AcceptInterrupt applies this choice.
		size_t SelectInterrupt(bool& taken) const;
		void EnterStandby(RunMode mode);
		bool HasWakeRequest(RunMode mode) const;
		void LoadStateUnchecked(std::istream& is);
		bool AdvanceStandbyWake();
		uint64_t standby_wake_ticks = 0;
		template<typename Transfer>
		void TransferTiState(Transfer transfer) {
			transfer(run_mode, standby_wake_ticks, data_int_mask, data_int_pending,
				interrupts_active, pending_interrupt_count, isMIBlocked,
				data_FCON, data_FCON1, data_LTBR, data_HTBR, data_LTBADJ,
				ClockDiv, LSCLKMode, LSCLKTickCounter, HSCLKTickCounter,
				HSCLKTimeCounter, SYSCLKTickCounter, LSCLKTimeCounter,
				LSCLKThresh, LSCLKFreqAddition, LSCLK_output, HSCLK_output,
				LSCLKTick, HSCLKTick, SYSCLKTick, OSCLKTick, LTBCReset, HTBCReset,
				tiKey, tiDiagMode, SegmentAccess, remap);
		}
		void RaiseSoftware(size_t index);

		void ConstructPeripherals();
		void DestructPeripherals();
		void SetupEpsCpu();

		void ConstructClockGenerator();
		void GenerateTickForClock();
		void ResetClockGenerator();
		void DestructClockGenerator();

		void ConstructInterruptSFR();
		void ResetInterruptSFR();
		void DestructInterruptSFR();
		MMURegion region_int_mask, region_int_pending;
		uint64_t data_int_mask, data_int_pending;
		static const size_t managed_interrupt_base = 4;

		MMURegion region_BLKCON;

		MMURegion region_FCON, region_FCON1, region_LTBR, region_HTBR, region_LTBADJ;
		int LSCLKFreq{};

		long long LSCLKTickCounter{}, HSCLKTickCounter, HSCLKTimeCounter, SYSCLKTickCounter, LSCLKTimeCounter, LSCLKThresh;
		int LSCLKFreqAddition{};

		bool real_hardware;
		std::thread eps_ram_save_thread;
		std::mutex eps_ram_save_thread_mutex;
		std::condition_variable eps_ram_save_thread_cv;
		bool eps_ram_save_thread_stop{};
		/* Serializes PersistEpsRam with other RAM operations and teardown. */
		std::mutex eps_ram_save_mutex;

	public:
		void* QueryInterface(const char* name);
		Chipset(Emulator& emulator);
		void Setup(); // must be called after emulator.hardware_id is initialized
		~Chipset();

		Emulator& emulator;
		CPU& cpu;
		MMU& mmu;
		class ePSCPU* epscpu = 0;
		class T4xCore* t4x = nullptr;
		ICpuCore& Core() { return *core; }
		// Legacy debugger entry point retained through P7.
		bool StepTiMultiView(unsigned instructions = 1);

		std::vector<unsigned char> rom_data;
		std::vector<unsigned char> flash_data;
		AbsFormat rom_format = AbsFormat::Unknown;
		std::string rom_target_name, rom_source;
		std::optional<uint32_t> rom_entry;
		std::optional<std::filesystem::path> rom_file_override;
		void PublishRomMetadata(RomImage& image);
		std::vector<AbsSymbol> abs_symbols;

		bool remap = false;

		InterruptSource* MaskableInterrupts = nullptr;
		size_t EffectiveMICount = 0;

		// Reserve these pointers to make it easy for other peripherals to input to pins.
		IOPorts* ioport = nullptr;
		ExternalInterrupts* EXIhandle = nullptr;

		bool WDT_enabled = false;

		uint8_t data_BLKCON, BLKCON_mask;
		uint8_t data_EXICON;

		uint8_t data_FCON, data_FCON1, data_LTBR, data_HTBR;
		uint16_t data_LTBADJ;

		// 0.5Hz-64Hz Low Speed Clock output.Corresponding bit is set to 1 on output and got reset on the next LSCLK tick.
		uint8_t LSCLK_output;

		// 64Hz-8kHz output.
		uint8_t HSCLK_output;

		int ClockDiv;
		bool LSCLKMode;

		bool LSCLKTick, HSCLKTick, SYSCLKTick;
		bool OSCLKTick = false;
		bool LTBCReset, HTBCReset;

		const int HTBROutputCount = 128;
		// HSCLK_output bits with an observer (WatchdogTimer: 256Hz input). Other
		// HTBR output pulses are unobserved, so quiet spans may cross them.
		static constexpr uint8_t HTBRObservedOutputs = 0x20;

		/*
		 * Pin levels.0 for L level, 1 for H level.
		 * The external interrupts are controlled by Keyboard and ExternalInterrupts.These values could still be accessed by other peripherals.
		 * P00 should be used as keyboard ki/ko.
		 * We dont know the name of the port controlled by F220h.
		 */
		bool Port0Inputlevel[3], Port1Inputlevel[7];			 // The actual pin level inputted to the chip
		bool Port0Outputlevel[3], Port1Outputlevel[7];			 // The pin level that could be directly read from the pins
		bool UserInput_level_Port0[3], UserInput_level_Port1[7]; // The voltage attached directly to the pins
		bool UserInput_state_Port0[3], UserInput_state_Port1[7]; // Marks if there is user input

		bool SegmentAccess = false;

		bool isMIBlocked;

		// TI things.
		bool tiDiagMode;
		int tiKey;

		/**
		 * This exists because the Emulator that owns this Chipset is not ready
		 * to supply a ROM path upon construction. It has to call `LoadROM` later
		 * in its constructor.
		 */
		void SetupInternals();

		/**
		 * See 1.3.7 in the nX-U8 manual.
		 */
		void Reset();
		void Break();
		void Halt();
		void DeepHalt();
		void HaltH();
		void Stop();
		bool GetRunningState();
		void RaiseEmulator();
		void RequestNonmaskable();
		void RaiseNonmaskable();
		void ResetNonmaskable();
		void RaiseMaskable(size_t index);
		void ResetMaskable(size_t index);
		void SetInterruptPendingSFR(size_t index, bool val);
		bool GetInterruptPendingSFR(size_t index);
		void InputToPort(int, int, bool);
		void RemovePortInput(int, int);

		void Tick();
		void Run(uint64_t budget);
		enum class Scheduler { Tick, Events };
		void SetScheduler(Scheduler value) { scheduler = value; }
		Scheduler GetScheduler() const { return scheduler; }
		// U8 chipset ticks only. The caller bounds slices at external input and
		// EmulatorTick boundaries. Returns the exact number consumed before pause.
		uint64_t RunSlice(uint64_t budget);
		struct ScheduleStats {
			uint64_t ticks = 0, skipped_ticks = 0, idle_spans = 0;
			// Ticks covered by CPU batches, the batches, and their instructions.
			uint64_t batched_ticks = 0, batch_spans = 0, batch_instructions = 0;
			// Instructions inside batches whose bus accesses resynchronized the
			// machine, and bus accesses that advanced only the register's owner.
			uint64_t batch_syncs = 0, batch_owner_syncs = 0;
			// Interrupts accepted inside CPU batches.
			uint64_t batch_interrupts = 0;
			// Ordinary ticks while the CPU runs (RM_RUN), by why no batch ran:
			// a pending reset/break/emulator interrupt or other ineligibility, a
			// deadline closer than 8 ticks, or the probe backoff after such a miss.
			uint64_t run_ticks_ineligible = 0, run_ticks_near_event = 0, run_ticks_backoff = 0;
		};
		// While a CPU batch runs, peripherals and clocks lag behind the CPU. The
		// MMU calls this before every access it cannot serve from a direct page:
		// it advances them to the tick of the executing instruction and ends the
		// JIT block; the batch recomputes its deadline after that instruction.
		// For a region with a sync_owner it advances only that peripheral, and
		// the MMU calls CheckBatchOwner after the access.
		void SyncCpuBatch(Peripheral* owner = nullptr);
		// Ends the JIT block if the owner's deadline, taken from the executing
		// tick, now falls inside the batch span, or if the access stopped the CPU.
		void CheckBatchOwner(const Peripheral& owner);
		// Test harness only: allow CPU batches while instruction or memory hooks
		// are installed. Hooks then observe batched execution; GetScheduleStats()
		// ticks still matches the reference tick of each instruction.
		void SetObservedBatches(bool value) { observed_batches = value; }
		// U8Jit helpers: the batch tick of the instruction executing in a block,
		// and whether a bus access has synchronized the batch since it started.
		void SetBatchTick(uint64_t tick) {
			cpu_batch.now = tick;
			schedule_stats.ticks = cpu_batch.base + tick - 1;
		}
		bool BatchDirty() const { return cpu_batch.dirty; }
		bool InterruptPending() const { return pending_interrupt_count != 0; }
		// True if an interrupt is pending that AcceptInterrupt could take now.
		// Pending maskable interrupts while MIE is clear or ELEVEL > 1 are
		// dormant: AcceptInterrupt leaves them pending and changes nothing
		// until PSW changes (or another interrupt arrives).
		bool InterruptAcceptable() const { return pending_interrupt_count && AnyInterruptAcceptable(); }
		bool AnyInterruptAcceptable() const;
		// True if MaskableInterrupts[source].TryRaise() would change nothing:
		// the request is latched and either masked or already pending, and no
		// interrupt hook observes the raise. Peripherals that re-raise a level
		// interrupt every tick use it to report no event. Deadlines that depend
		// on it are recomputed when the flags change: through the bus (synced
		// accesses) or when a CPU batch accepts an interrupt.
		bool MaskableRaiseIsIdle(size_t source) const;
		// Code bytes changed (ROM patch, flash programming, ROM reload). The JIT
		// drops its blocks before it runs again. Safe to call from bus handlers.
		void InvalidateCode() { ++code_generation; }
		uint64_t CodeGeneration() const { return code_generation; }
		uint8_t CodeMappingBits() const { return uint8_t(remap) | (uint8_t(SegmentAccess) << 1); }
		// A legacy plug-in can retain/edit this pointer without notifying the
		// machine. Adapters which cache executable bytes must account for it.
		void* ExposeLegacyRom();
		bool HasLegacyRomView() const { return legacy_rom_exposed; }
		bool WriteCodeBytes(size_t address, std::span<const uint8_t> bytes);
		// The JIT, once CPU::Interpreter::Jit has run a batch; null otherwise.
		U8Jit* Jit() { return jit.get(); }
		const ScheduleStats& GetScheduleStats() const { return schedule_stats; }
		void SaveTimingState(std::ostream& os);
		void EmulatorTick();
		// Host presentation may visit devices in composition order.
		template<typename Visitor> void VisitPeripherals(Visitor&& visit) {
			for (auto* peripheral : peripherals) visit(*peripheral);
		}
		void SaveStateAll(std::ostream& os);
		void LoadStateAll(std::istream& is);
		void PersistEpsRam();
		bool ReloadRom(std::string& error);
		bool ReloadRomFromBytes(std::vector<uint8_t> raw, std::string& error, std::string_view source_hint = {});
		bool ReloadRomFromFile(const std::filesystem::path& path, std::string& error);
		std::function<void()> on_rom_changed;

		template <typename T>
		T* QueryInterface() {
			auto i = this->QueryInterface(typeid(T).name());
			if (i)
				return (T*)i;
			return nullptr;
		}

		friend class CPU;
	private:
		std::unique_ptr<ICpuCore> core;
		Scheduler scheduler = Scheduler::Events;
		ScheduleStats schedule_stats;
		struct CpuBatch {
			// Batch ticks: clocks and peripherals are synced to `synced` (owners
			// of accessed registers may be ahead by their batch_lead); `limit` is
			// the span of the instruction or block that is executing.
			uint64_t base = 0, synced = 0, now = 0, limit = 0;
			bool dirty = false;
		} cpu_batch;
		std::unique_ptr<U8Jit> jit;
		uint64_t code_generation = 0;
		bool legacy_rom_exposed = false;
		bool cpu_executing = false;
		bool observed_batches = false;
		bool CanBatchCpu() const;
		// False while a reset, break or emulator interrupt is pending: CPU
		// batches leave those to TickU8 and accept only NMI, maskable and
		// software interrupts.
		bool BatchTakesInterrupts() const;
		// Accepts pending interrupts in a CPU batch at the ticks from `from` up
		// to the next CPU tick (and span), as TickU8 would at the start of each;
		// may shorten span. Returns false if TickU8 must handle one, with end
		// set to the last batched tick.
		bool AcceptBatchInterrupts(uint64_t from, uint64_t cpu_tick, uint64_t& span, uint64_t& end);
		uint64_t RunCpuBatch(uint64_t span);
		void AdvanceQuiet(uint64_t ticks);
		// Inside a batch: brings every peripheral (from its own lead) and the
		// clocks up to batch tick `to`.
		void SyncBatchTo(uint64_t to);
	};
} // namespace casioemu
