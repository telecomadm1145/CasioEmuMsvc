#include "Chipset.hpp"

#include "5800Flash.h"
#include "Audio.h"
#include "BCDCalc.hpp"
#include "BatteryBackedRAM.hpp"
#include "CPU.hpp"
#include "Emulator.hpp"
#include "ExternalInterrupts.hpp"
#include "Flash.hpp"
#include "Hooks.h"
#include "IOPorts.hpp"
#include "InterruptSource.hpp"
#include "Keyboard.hpp"
#include "Logger.hpp"
#include "MMU.hpp"
#include "U8Jit.hpp"
#include "Miscellaneous.hpp"
#include "ModelInfo.h"
#include "Models.h"
#include "Peripheral/SD/FakeSdCard.h"
#include "PowerSupply.hpp"
#include "ROMWindow.hpp"
#include "RealTimeClock.hpp"
#include "Romu.h"
#include "Screen.hpp"
#include "StandbyControl.hpp"
#include "TickProfile.hpp"
#include "Timer.hpp"
#include "TimerBaseCounter.hpp"
#include "Uart.h"
#include "WatchdogTimer.hpp"
#include "ePSCpu.h"
#include "T4xCore.hpp"
#include <ML620Ports.h>
#include <Spi.h>
#include <algorithm>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <type_traits>

namespace casioemu {
	constexpr uint32_t EPS_RAM_SAVE_INTERVAL_MS = 10 * 1000;

	void* Chipset::QueryInterface(const char* name) {
		auto d = (void*)0;
		for (auto& phe : peripherals) {
			if ((d = phe->QueryInterface(name)))
				return d;
		}
		return nullptr;
	}
	Chipset::Chipset(Emulator& _emulator) : emulator(_emulator), cpu(*new CPU(emulator)), mmu(*new MMU(emulator)) {
		tiDiagMode = false;
		tiKey = 0;
	}

	void Chipset::SetupEpsCpu() {
		const auto* descriptor = FindHardwareDescriptor(emulator.hardware_id);
		if (!descriptor || descriptor->eps_variant == EpsVariant::None)
			PANIC("Missing EPS hardware descriptor for id %u\n", emulator.hardware_id);
		epscpu = new ePSCPU(descriptor->eps_variant);
		auto parse_byte_extra = [&](const char* name, uint8_t fallback) {
			const auto item = emulator.ModelDefinition.extra.find(name);
			if (item == emulator.ModelDefinition.extra.end())
				return fallback;
			try {
				size_t consumed = 0;
				const auto value = std::stoul(item->second, &consumed, 0);
				if (consumed != item->second.size() || value > 0xff)
					throw std::invalid_argument("invalid byte");
				return static_cast<uint8_t>(value);
			}
			catch (const std::exception&) {
				PANIC("Invalid EPS6800 %s value: %s\n", name, item->second.c_str());
			}
			return fallback;
		};
		const uint8_t port_c_input_mask = parse_byte_extra("port_c_input_mask", 0);
		const uint8_t port_c_input_value = parse_byte_extra("port_c_input_value", 0);
		const uint8_t port_b_input_mask = parse_byte_extra("port_b_input_mask", 0);
		const uint8_t port_b_input_value = parse_byte_extra("port_b_input_value", 0);
		epscpu->SetPortBInput(port_b_input_mask, port_b_input_value);
		epscpu->SetPortCInput(port_c_input_mask, port_c_input_value);
		const auto ice_timer_entry = emulator.ModelDefinition.extra.find("ice_timer_scheduling");
		const bool ice_timer_scheduling = ice_timer_entry != emulator.ModelDefinition.extra.end() &&
			ice_timer_entry->second != "0" && ice_timer_entry->second != "false";
		epscpu->SetIceTimerScheduling(ice_timer_scheduling);
		const auto timer_divisor = emulator.ModelDefinition.extra.find("timer_cycle_divisor");
		if (timer_divisor != emulator.ModelDefinition.extra.end()) {
			try {
				size_t consumed = 0;
				const auto value = std::stoul(timer_divisor->second, &consumed, 0);
				if (consumed != timer_divisor->second.size() || value == 0 ||
					value > std::numeric_limits<uint32_t>::max())
					throw std::invalid_argument("invalid timer divisor");
				epscpu->SetTimerCycleDivisor(static_cast<uint32_t>(value));
			}
			catch (const std::exception&) {
				PANIC("Invalid EPS6800 timer_cycle_divisor value: %s\n", timer_divisor->second.c_str());
			}
		}
		else if (ice_timer_scheduling && emulator.eps_timer1_source_hz != 0) {
			const auto divisor = std::max(1u,
				static_cast<uint32_t>((emulator.cycles_per_second + (emulator.eps_timer1_source_hz / 2)) /
					emulator.eps_timer1_source_hz));
			epscpu->SetTimerCycleDivisor(divisor);
		}
		epscpu->SetDebugHooks(
			[this](uint32_t pc_before, uint32_t pc_after, uint8_t stack_pointer) {
				const bool was_paused = emulator.GetPaused();
				InstructionEventArgs args{pc_before, pc_after};
				args.stack_pointer = stack_pointer;
				RaiseEvent(on_eps_instruction, args);
				RaiseEvent(on_core_instruction, *this, args);
				return args.should_break || (!was_paused && emulator.GetPaused());
			},
			[this](uint32_t pc, uint32_t lr, bool call, uint32_t accumulator, const std::string& backtrace) {
				const bool was_paused = emulator.GetPaused();
				EpsFunctionEventArgs args{{pc, lr}, accumulator, backtrace};
				RaiseCoreFunction(*this, args, call);
				if (call) {
					RaiseEvent(on_eps_call_function, args);
				}
				else {
					RaiseEvent(on_eps_function_return, args);
				}
				if (!was_paused && emulator.GetPaused()) epscpu->RequestBreak();
			},
			[this](uint32_t address, uint8_t& value, bool write) {
				MemoryEventArgs args{address, false, value};
				if (write) {
					RaiseEvent(on_eps_memory_write, args);
					RaiseEvent(on_core_memory_write, *this, args);
				}
				else {
					RaiseEvent(on_eps_memory_read, args);
					RaiseEvent(on_core_memory_read, *this, args);
				}
				value = args.value;
				return args.handled;
			},
			[this](uint8_t index) {
				InterruptEventArgs args{index};
				RaiseEvent(on_eps_interrupt, *this, args);
				RaiseEvent(on_interrupt, *this, args);
			},
			[] {
				return on_eps_memory_read || on_eps_memory_write ||
					on_core_memory_read || on_core_memory_write;
			});
	}

	void Chipset::Setup() {
		for (size_t ix = 0; ix != INT_COUNT; ++ix)
			interrupts_active[ix] = false;
		pending_interrupt_count = 0;

		real_hardware = emulator.ModelDefinition.real_hardware;

		if (!IsEpsFamily(emulator.hardware_id) && emulator.hardware_id != HW_TI_MULTI_VIEW) {
			cpu.SetMemoryModel(emulator.hardware_id == HW_SOLARII ? CPU::MM_SMALL : CPU::MM_LARGE);
			cpu.SetCPUModel(emulator.hardware_id == HW_CLASSWIZ || emulator.hardware_id == HW_CLASSWIZ_II || emulator.hardware_id == HW_TI_MATH_PRINT ? CPU::CM_NX_U16 : CPU::CM_NX_U8);

            std::initializer_list<int> segments_solar{0}, segments_es_plus{0, 1, 2, 8}, segments_fx_5800p{
                0, 1, 4, 8, 9, 10, 11, 12, 13, 14, 15
            }, segments_classwiz{0, 1, 2, 3, 4, 5}, segments_classwiz_ii{
                0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
            };
            for (auto segment_index: emulator.hardware_id == HW_SOLARII
                                         ? segments_solar
                                         : emulator.hardware_id == HW_ES_PLUS
                                               ? segments_es_plus
                                               : emulator.hardware_id == HW_FX_5800P
                                                     ? segments_fx_5800p
                                                     : emulator.hardware_id == HW_CLASSWIZ
                                                           ? segments_classwiz
                                                           : segments_classwiz_ii)
				mmu.GenerateSegmentDispatch(segment_index);
		}
		else if (emulator.hardware_id == HW_TI_MULTI_VIEW) {
			const auto banks = emulator.ModelDefinition.extra.find("ti_dram_banks");
			unsigned dram_banks = 8;
			if (banks != emulator.ModelDefinition.extra.end()) {
				const auto& value = banks->second;
				const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), dram_banks);
				if (error != std::errc{} || end != value.data() + value.size() || dram_banks < 1 || dram_banks > 14)
					PANIC("Invalid ti_dram_banks '%s': expected an integer from 1 to 14\n", value.c_str());
			}
			t4x = new T4xCore(dram_banks);
		}
		else {
			SetupEpsCpu();
		}
		core = MakeCpuCore(*this);
		ConstructPeripherals();
	}

	Chipset::~Chipset() {
		{
			const std::lock_guard lock(eps_ram_save_thread_mutex);
			eps_ram_save_thread_stop = true;
		}
		eps_ram_save_thread_cv.notify_all();
		if (eps_ram_save_thread.joinable())
			eps_ram_save_thread.join();
		PersistEpsRam();
		mmu.Unseal();
		DestructPeripherals();
		core->Shutdown();
		const std::lock_guard lock(eps_ram_save_mutex);
		mmu.SetDebugMemory(nullptr);
		core.reset();
		t4x = nullptr;
		epscpu = nullptr;
		delete& mmu;
		delete& cpu;
	}

	void Chipset::PersistEpsRam() {
	#ifdef CASIOEMU_DISABLE_RAM_IMAGE
		return;
	#else
		const std::lock_guard lock(eps_ram_save_mutex);
		if (!epscpu)
			return;
		try {
			emulator.WriteModelSessionResource("ram.dmp", epscpu->ExportRam());
			logger::Info("[EPS][Info] RAM image saved to ram.dmp\n");
		}
		catch (const std::exception& error) {
			logger::Info("[EPS][Warn] Failed to save RAM image: %s\n", error.what());
		}
	#endif
	}

	bool Chipset::ReloadRom(std::string& error) {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (rom_file_override) return ReloadRomFromFile(*rom_file_override, error);
		std::vector<unsigned char> data;
		try {
			data = emulator.ReadModelResource(emulator.ModelDefinition.rom_path);
		}
		catch (const std::exception&) {
			error = "Failed to open ROM file";
			return false;
		}
		return ReloadRomFromBytes(std::move(data), error, emulator.ModelDefinition.rom_path);
	}

	bool Chipset::ReloadRomFromBytes(std::vector<uint8_t> raw, std::string& error, std::string_view source_hint) {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (cpu_executing) {
			error = "ROM reload requires a quiescent emulator";
			return false;
		}
		auto image = DecodeRomImage(std::move(raw), emulator.hardware_id,
			emulator.ModelDefinition.real_hardware, source_hint, error);
		if (!image) return false;
		if (image->format != AbsFormat::Raw && image->rom.size() > rom_data.size()) {
			error = "Program image exceeds the model ROM mapping";
			return false;
		}
		if (!core->ReloadRom(std::move(image->rom), error)) return false;
		PublishRomMetadata(*image);

		InvalidateCode();
		Reset();
		if (on_rom_changed) on_rom_changed();
		error.clear();
		return true;
	}

	bool Chipset::ReloadRomFromFile(const std::filesystem::path& path, std::string& error) {
		std::ifstream stream(path, std::ios::binary);
		if (!stream) {
			error = "Failed to open ROM file: " + path.string();
			return false;
		}
		std::vector<uint8_t> raw{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
		const auto selected = path;
		const std::lock_guard execution_lock(emulator.access_mx);
		if (!ReloadRomFromBytes(std::move(raw), error, selected.string()))
			return false;
		rom_file_override = selected;
		return true;
	}

	void* Chipset::ExposeLegacyRom() {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (!legacy_rom_exposed) {
			legacy_rom_exposed = true;
			InvalidateCode();
		}
		return rom_data.data();
	}

	bool Chipset::WriteCodeBytes(size_t address, std::span<const uint8_t> bytes) {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (t4x) return WriteTiCode(address, bytes);
		if (epscpu) {
			bool written = false;
			for (size_t i = 0; i < bytes.size(); ++i) {
				if (address > UINT32_MAX || i > UINT32_MAX - address) break;
				const size_t byte = address + i;
				const auto word_address = static_cast<uint32_t>(byte >> 1);
				const auto word = epscpu->ReadCodeWord(word_address);
				const unsigned shift = unsigned(byte & 1u) * 8;
				const auto value = static_cast<uint16_t>((word & ~(0xFFu << shift)) | (unsigned(bytes[i]) << shift));
				if (!epscpu->WriteCodeWord(word_address, value)) break;
				if (!epscpu->WriteRomImageWord(rom_data, word_address, value) &&
					word_address >= 0x18000)
					epscpu->WriteFlashImageWord(flash_data, word_address - 0x18000, value);
				written = true;
			}
			if (written && on_rom_changed) on_rom_changed();
			return written;
		}
		if (address >= rom_data.size() || bytes.empty()) return false;
		auto dst = rom_data.begin() + static_cast<std::ptrdiff_t>(address);
		auto data = bytes.first(std::min(bytes.size(), rom_data.size() - address));
		if (!std::equal(data.begin(), data.end(), dst)) {
			std::copy(data.begin(), data.end(), dst);
			InvalidateCode();
			if (on_rom_changed) on_rom_changed();
		}
		return true;
	}

	bool Chipset::WriteTiCode(size_t address, std::span<const uint8_t> bytes) {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (!t4x || !emulator.GetPaused() || address >= rom_data.size()) return false;
		const size_t count = std::min(bytes.size(), rom_data.size() - address);
		if (!count) return false;
		for (size_t i = 0; i < count; ++i) {
			t4x->WriteCodeByte(static_cast<unsigned>(address + i), bytes[i]);
			rom_data[address + i] = bytes[i];
		}
		InvalidateCode();
		if (on_rom_changed) on_rom_changed();
		return true;
	}

	void Chipset::ConstructInterruptSFR() {
		if (emulator.hardware_id == HW_TI_MATH_PRINT) {
			WDT_enabled = true;
			EffectiveMICount = 59;
			MaskableInterrupts = new InterruptSource[59];
			// Source i represents IE/IRQ bit i+1. TI vectors use the bit
			// number, unlike the CASIO vector numbering (see AcceptInterrupt).
			for (size_t i = 0; i < EffectiveMICount; i++)
				MaskableInterrupts[i].Setup(i + INT_MASKABLE, emulator);
			region_int_mask.Setup(
				0xF010, 8, "Chipset/InterruptMask", this,
				[](MMURegion* region, size_t offset) {
					offset -= region->base;
					Chipset* chipset = (Chipset*)region->userdata;
					return (uint8_t)((chipset->data_int_mask >> (offset * 8)) & 0xFF);
				},
				[](MMURegion* region, size_t offset, uint8_t data) {
					offset -= region->base;
					Chipset* chipset = (Chipset*)region->userdata;
					const uint64_t mask = (uint64_t{1} << (chipset->EffectiveMICount + 1)) - (chipset->WDT_enabled ? 1 : 2);
					chipset->data_int_mask = (chipset->data_int_mask & (~(static_cast<unsigned long long>(0xFF) << (offset * 8)))) | (static_cast<unsigned long long>(data) << (offset * 8));
					chipset->data_int_mask &= mask;
					for (size_t i = 0; i < chipset->EffectiveMICount; i++) {
						chipset->MaskableInterrupts[i].SetEnabled(chipset->data_int_mask & (static_cast<unsigned long long>(1) << (i + 1)));
					}
					// WDTINT is non-maskable; IE0 does not gate it on TI.
				},
				emulator);
			region_int_pending.Setup(
				0xF010 + 0x8, 0x8, "Chipset/InterruptPending", this,
				[](MMURegion* region, size_t offset) {
					offset -= region->base;
					Chipset* chipset = (Chipset*)region->userdata;
					return (uint8_t)((chipset->data_int_pending >> (offset * 8)) & 0xFF);
				},
				[](MMURegion* region, size_t offset, uint8_t data) {
					offset -= region->base;
					Chipset* chipset = (Chipset*)region->userdata;
					uint64_t mask = (uint64_t{1} << (chipset->EffectiveMICount + 1)) - 1;
					chipset->data_int_pending = (chipset->data_int_pending & (~(uint64_t{0xFF} << (offset * 8)))) | (uint64_t{data} << (offset * 8));
					chipset->data_int_pending &= mask;
					for (size_t i = 0; i < chipset->EffectiveMICount; i++) {
						if (chipset->data_int_pending & (static_cast<unsigned long long>(1) << (i + 1)))
							chipset->MaskableInterrupts[i].TryRaise();
						else
							chipset->MaskableInterrupts[i].ResetInt();
					}
					if (chipset->data_int_pending & 1) {
						chipset->RaiseNonmaskable();
					}
					else {
						chipset->ResetNonmaskable();
					}
				},
				emulator);
			return;
		}
		EffectiveMICount = emulator.hardware_id == HW_ES_PLUS ? 12 : emulator.hardware_id == HW_CLASSWIZ ? 17
			: 21;
		MaskableInterrupts = new InterruptSource[EffectiveMICount];
		for (size_t i = 0; i < EffectiveMICount; i++) {
			MaskableInterrupts[i].Setup(i + INT_MASKABLE, emulator);
		}
		isMIBlocked = false;

		// WDTINT is unused
		auto mask_len = 4;
		region_int_mask.Setup(
			0xF010, mask_len, "Chipset/InterruptMask", this,
			[](MMURegion* region, size_t offset) {
				offset -= region->base;
				Chipset* chipset = (Chipset*)region->userdata;
				return (uint8_t)((chipset->data_int_mask >> (offset * 8)) & 0xFF);
			},
			[](MMURegion* region, size_t offset, uint8_t data) {
				offset -= region->base;
				Chipset* chipset = (Chipset*)region->userdata;
				size_t mask = (static_cast<size_t>(1) << (chipset->EffectiveMICount + 1)) - (chipset->WDT_enabled ? 1 : 2);
				chipset->data_int_mask = (chipset->data_int_mask & (~(static_cast<unsigned long long>(0xFF) << (offset * 8)))) | (static_cast<unsigned long long>(data) << (offset * 8));
				chipset->data_int_mask &= mask;
				for (size_t i = 0; i < chipset->EffectiveMICount; i++) {
					chipset->MaskableInterrupts[i].SetEnabled(chipset->data_int_mask & (static_cast<unsigned long long>(1) << (i + 1)));
				}
				if (chipset->data_int_mask & 1) {
					if (chipset->GetInterruptPendingSFR(4))
						chipset->RaiseNonmaskable();
				}
				else {
					chipset->ResetNonmaskable();
				}
			},
			emulator);

		region_int_pending.Setup(
			0xF010 + mask_len, mask_len, "Chipset/InterruptPending", this,
			[](MMURegion* region, size_t offset) {
				offset -= region->base;
				Chipset* chipset = (Chipset*)region->userdata;
				return (uint8_t)((chipset->data_int_pending >> (offset * 8)) & 0xFF);
			},
			[](MMURegion* region, size_t offset, uint8_t data) {
				offset -= region->base;
				Chipset* chipset = (Chipset*)region->userdata;
				size_t mask = (1 << (chipset->EffectiveMICount + 1)) - (chipset->WDT_enabled ? 1 : 2);
				chipset->data_int_pending = (chipset->data_int_pending & (~(0xFF << (offset * 8)))) | (data << (offset * 8));
				chipset->data_int_pending &= mask;
				for (size_t i = 0; i < chipset->EffectiveMICount; i++) {
					if (chipset->data_int_pending & (static_cast<unsigned long long>(1) << (i + 1)))
						chipset->MaskableInterrupts[i].TryRaise();
					else
						chipset->MaskableInterrupts[i].ResetInt();
				}
				if (chipset->data_int_pending & 1) {
					if (chipset->data_int_mask & 1)
						chipset->RaiseNonmaskable();
				}
				else {
					chipset->ResetNonmaskable();
				}
			},
			emulator);
	}

	void Chipset::ResetInterruptSFR() {
		data_int_mask = 0;
		data_int_pending = 0;
		for (size_t i = 0; i < EffectiveMICount; i++) {
			MaskableInterrupts[i].SetEnabled(false);
			MaskableInterrupts[i].ResetInt();
		}
		ResetNonmaskable();
	}

	void Chipset::DestructInterruptSFR() {
		region_int_pending.Kill();
		region_int_mask.Kill();
	}

	void Chipset::ConstructClockGenerator() {
		LSCLKFreq = emulator.hardware_id == HW_TI_MATH_PRINT ? 32768 : 16384;

		ResetClockGenerator();
		if (emulator.hardware_id == HW_TI_MATH_PRINT) {
			region_FCON.Setup(
				0xF002, 1, "ClockGenerator/FCON0", this,
				[](MMURegion* region, size_t) {
					Chipset* chipset = (Chipset*)region->userdata;
					return chipset->data_FCON;
				},
				[](MMURegion* region, size_t, uint8_t data) {
					Chipset* chipset = (Chipset*)region->userdata;
					uint8_t OSCLK = data & 0x7;
					chipset->data_FCON = data & 0b11111;
					chipset->ClockDiv = 1 << std::min<int>(OSCLK, 5);
				},
				emulator);
			region_FCON1.Setup(
				0xF003, 1, "ClockGenerator/FCON1", this,
				[](MMURegion* region, size_t) {
					Chipset* chipset = (Chipset*)region->userdata;
					return chipset->data_FCON1;
				},
				[](MMURegion* region, size_t, uint8_t data) {
					Chipset* chipset = (Chipset*)region->userdata;
					chipset->data_FCON1 = data & 0b11010111;
					// Disabling RC oscillation automatically selects LSCLK.
					if (!(chipset->data_FCON1 & 0x02)) chipset->data_FCON1 &= ~uint8_t{0x01};
					chipset->LSCLKMode = !(chipset->data_FCON1 & 0x1);
				},
				emulator);
			region_LTBR.Setup(
				0xf060, 1, "TimerBaseCounter/LTBR", this,
				[](MMURegion* region, size_t) {
					Chipset* chipset = (Chipset*)region->userdata;
					return chipset->data_LTBR;
				},
				[](MMURegion* region, size_t, uint8_t data) {
					Chipset* chipset = (Chipset*)region->userdata;
					chipset->data_LTBR = 0;
					chipset->LTBCReset = true;
					chipset->LSCLKTick = true;
					chipset->LSCLKTickCounter = 0;
					chipset->LSCLKTimeCounter = 0;
					chipset->LSCLKFreqAddition = 0;
				},
				emulator);
			region_LTBADJ.Setup(
				0xF062, 2, "TimerBaseCounter/LTBADJ", this,
				[](MMURegion* region, size_t offset) {
					Chipset* chipset = (Chipset*)region->userdata;
					offset -= region->base;
					return (uint8_t)((chipset->data_LTBADJ & 0x7FF) >> offset * 8);
				},
				[](MMURegion* region, size_t offset, uint8_t data) {
					Chipset* chipset = (Chipset*)region->userdata;
					offset -= region->base;
					chipset->data_LTBADJ = (chipset->data_LTBADJ & (~(0xFF << offset * 8))) | (data << offset * 8);
					chipset->data_LTBADJ &= 0x7FF;
					if (chipset->data_LTBADJ != 0)
						chipset->LSCLKThresh = (chipset->LSCLKFreq * (1 + 2097152 / (short)chipset->data_LTBADJ)) / chipset->emulator.GetCyclesPerSecond();
					else
						chipset->LSCLKThresh = 0;
				},
				emulator);
		}
		else {
			region_FCON.Setup(
				0xF00A, 1, "ClockGenerator/FCON", this, [](MMURegion* region, size_t) {
					Chipset* chipset = (Chipset*)region->userdata;
					return chipset->data_FCON; }, [](MMURegion* region, size_t, uint8_t data) {
						Chipset* chipset = (Chipset*)region->userdata;
						uint8_t OSCLK = (data & 0x70) >> 4;
						chipset->data_FCON = data & 0x73;
						chipset->ClockDiv = static_cast<int>(std::pow(2, OSCLK == 0 ? OSCLK : OSCLK - 1));
						chipset->LSCLKMode = (chipset->data_FCON & 0x03) == 1 ? true : false; }, emulator);
			region_LTBR.Setup(
				0xF00C, 1, "TimerBaseCounter/LTBR", this, [](MMURegion* region, size_t) {
					Chipset* chipset = (Chipset*)region->userdata;
					return chipset->data_LTBR; }, [](MMURegion* region, size_t, uint8_t data) {
						Chipset* chipset = (Chipset*)region->userdata;
						chipset->data_LTBR = 0;
						chipset->LTBCReset = true;
						chipset->LSCLKTick = true;
						chipset->LSCLKTickCounter = 0;
						chipset->LSCLKTimeCounter = 0;
						chipset->LSCLKFreqAddition = 0; }, emulator);
			region_HTBR.Setup(
				0xF00D, 1, "ClockGenerator/HTBR", this, [](MMURegion* region, size_t) {
					Chipset* chipset = (Chipset*)region->userdata;
					return chipset->data_HTBR; }, [](MMURegion* region, size_t, uint8_t data) {
						Chipset* chipset = (Chipset*)region->userdata;
						chipset->data_HTBR = 0;
						chipset->HSCLK_output = 0xFF;
						chipset->HTBCReset = true;
						chipset->HSCLKTick = true;
						chipset->HSCLKTickCounter = 0; }, emulator);
			region_LTBADJ.Setup(
				0xF006, 2, "TimerBaseCounter/LTBADJ", this, [](MMURegion* region, size_t offset) {
					Chipset* chipset = (Chipset*)region->userdata;
					offset -= region->base;
					return (uint8_t)((chipset->data_LTBADJ & 0x7FF) >> offset * 8); }, [](MMURegion* region, size_t offset, uint8_t data) {
						Chipset* chipset = (Chipset*)region->userdata;
						offset -= region->base;
						chipset->data_LTBADJ = (chipset->data_LTBADJ & (~(0xFF << offset * 8))) | (data << offset * 8);
						chipset->data_LTBADJ &= 0x7FF;
						if (chipset->data_LTBADJ != 0)
							chipset->LSCLKThresh = (chipset->LSCLKFreq * (1 + 2097152 / (short)chipset->data_LTBADJ)) / chipset->emulator.GetCyclesPerSecond();
						else
							chipset->LSCLKThresh = 0; }, emulator);
		}
	}

	void Chipset::GenerateTickForClock() {
		if (emulator.hardware_id == HW_TI_MATH_PRINT) {
			// Both SmartView scheduling paths use the same clock domains.
			// Standby gates clocks without rewriting the firmware configuration.
			const bool high_speed = run_mode == RM_RUN || run_mode == RM_HALT;
			OSCLKTick = high_speed && (data_FCON1 & 0x06);
			if (OSCLKTick && ++HSCLKTickCounter >= ClockDiv) {
				HSCLKTickCounter = 0;
				HSCLKTick = true;
			}
			if (run_mode != RM_STOP && ++LSCLKTickCounter >= emulator.GetCyclesPerSecond() / LSCLKFreq) {
				LSCLKTickCounter = 0;
				LSCLKTick = true;
			}
			SYSCLKTick = LSCLKMode ? LSCLKTick : HSCLKTick;
			return;
		}
		// if (!real_hardware) {
		// if (++SYSCLKTickCounter >= 2) {
		//	SYSCLKTick = true;
		//	SYSCLKTickCounter = 0;
		// }
		// HSCLKTick = LSCLKTick = SYSCLKTick;
		// return;
		//}

		// Generate HSCLK Tick
		if (run_mode != RM_STOP) {
			if (++HSCLKTickCounter >= ClockDiv) {
				HSCLKTick = true;
				HSCLKTickCounter = 0;
				if (++SYSCLKTickCounter >= 2) {
					SYSCLKTick = true;
					SYSCLKTickCounter = 0;
				}
				if (HTBCReset) {
					HTBCReset = false;
				}
				else {
					HSCLK_output = 0;
					if (++HSCLKTimeCounter >= HTBROutputCount) {
						data_HTBR++;
						HSCLK_output = (data_HTBR - 1) & (~data_HTBR);
						HSCLKTimeCounter = 0;
					}
				}
			}
		}

		// Generate LSCLK Tick
		if (LSCLKMode) {
			if (++LSCLKTickCounter >= emulator.GetCyclesPerSecond() / LSCLKFreq + LSCLKFreqAddition) {
				LSCLKTick = true;
				LSCLKTickCounter = 0;
				if (LSCLKFreqAddition != 0) {
					LSCLKFreqAddition = 0;
				}
				if (LSCLKThresh > 0) {
					if (++LSCLKTimeCounter >= LSCLKThresh)
						LSCLKFreqAddition = 1;
				}
				else if (LSCLKThresh < 0) {
					if (++LSCLKTimeCounter >= -LSCLKThresh)
						LSCLKFreqAddition = -1;
				}
			}
		}
	}

	void Chipset::ResetClockGenerator() {
		const bool ti = emulator.hardware_id == HW_TI_MATH_PRINT;
		data_FCON = ti ? 0x13 : 0;
		data_FCON1 = ti ? 0x03 : 0;
		data_LTBR = 0;
		data_HTBR = 0;
		LSCLK_output = 0;
		HSCLK_output = 0;
		data_LTBADJ = 0;

		ClockDiv = ti ? 8 : 1;
		LSCLKMode = false;

		LSCLKTick = false;
		HSCLKTick = false;
		SYSCLKTick = false;
		OSCLKTick = false;
		standby_wake_ticks = 0;
		LTBCReset = false;
		HTBCReset = false;

		LSCLKTickCounter = 0;
		LSCLKTimeCounter = 0;
		LSCLKFreqAddition = 0;
		LSCLKThresh = 0;
		HSCLKTickCounter = 0;
		HSCLKTimeCounter = 0;
		SYSCLKTickCounter = 0;
	}

	void Chipset::DestructClockGenerator() {
		region_FCON.Kill();
		region_LTBR.Kill();
		region_LTBADJ.Kill();
		if (emulator.hardware_id == HW_TI_MATH_PRINT)
			region_FCON1.Kill();
		else
			region_HTBR.Kill();
	}

	void Chipset::ConstructPeripherals() {
		if (IsEpsFamily(emulator.hardware_id) || emulator.hardware_id == HW_TI_MULTI_VIEW) {
			peripherals.push_front(CreateScreen(emulator));
			peripherals.push_front(CreateKeyboard(emulator));
			return;
		}
		// Only tested on fx-991cnx
		if (emulator.hardware_id != HW_TI_MATH_PRINT) {
			BLKCON_mask = emulator.hardware_id == HW_CLASSWIZ ? 0x1F : 0xFF;
			region_BLKCON.Setup(
				0xF028, 1, "Chipset/BLKCON0", this, [](MMURegion* region, size_t) {
					Chipset* chipset = (Chipset*)region->userdata;
					return (uint8_t)(chipset->data_BLKCON & chipset->BLKCON_mask); }, [](MMURegion* region, size_t, uint8_t data) {
						Chipset* chipset = (Chipset*)region->userdata;
						data &= chipset->BLKCON_mask;
						chipset->data_BLKCON = data;
						for (auto peripheral : chipset->peripherals) {
							int block_bit = peripheral->block_bit;
							if (block_bit == -1)
								continue;
							if ((1 << block_bit) > chipset->BLKCON_mask)
								PANIC("Invalid BLKCON0 bit %d\n", block_bit);
							if (data & (1 << block_bit))
								peripheral->PowerOff();
							else
								peripheral->PowerOn();
						} }, emulator);
		}

		ioport = new IOPorts(emulator);
		EXIhandle = new ExternalInterrupts(emulator);
		if (emulator.hardware_id != HW_TI_MATH_PRINT) {
			peripherals.push_front(ioport);
			peripherals.push_front(EXIhandle);
		}
		peripherals.push_front(CreateRomWindow(emulator));
		peripherals.push_front(CreateBatteryBackedRAM(emulator));
		peripherals.push_front(CreateScreen(emulator));
		peripherals.push_front(CreateKeyboard(emulator));
		peripherals.push_front(CreateStbCtrl(emulator));
		peripherals.push_front(CreateMiscellaneous(emulator));
		if (emulator.hardware_id == HW_TI_MATH_PRINT) {
			peripherals.push_front(CreateTimer(emulator));
			peripherals.push_front(CreateWatchdog(emulator));
			peripherals.push_front(CreateTimerBaseCounter(emulator));
			peripherals.push_front(CreateML620Ports(emulator));
		}
		else {
			peripherals.push_front(CreateTimer(emulator));
			if (emulator.hardware_id != HW_FX_5800P) // 0x100000
				peripherals.push_front(CreatePowerSupply(emulator));
			if (emulator.hardware_id == HW_FX_5800P)
				peripherals.push_front(CreateFx5800Flash(emulator));
			if (emulator.hardware_id == HW_CLASSWIZ_II) {
				peripherals.push_front(CreateUart(emulator));
			}
			peripherals.push_front(CreateBuzzerDriver(emulator));
			peripherals.push_front(CreateTimerBaseCounter(emulator));
			peripherals.push_front(CreateRtc(emulator));
			peripherals.push_front(CreateWatchdog(emulator));
			if (emulator.hardware_id == HW_CLASSWIZ_II) {
				peripherals.push_front(CreateBcdCalc(emulator));
				peripherals.push_front(CreateSpi(emulator));
			}
			if (emulator.hardware_id == HW_CLASSWIZ)
				peripherals.push_front(CreateFlash(emulator));
		}
		// auto spi = QueryInterface<ISpiProvider>();
		// if (spi)
		//	new FakeSdCard(spi);
	}

	void Chipset::DestructPeripherals() {
		if (!IsEpsFamily(emulator.hardware_id) && emulator.hardware_id != HW_TI_MULTI_VIEW &&
			emulator.hardware_id != HW_TI_MATH_PRINT)
			region_BLKCON.Kill();

		for (auto& peripheral : peripherals) {
			peripheral->Uninitialise();
			delete peripheral;
		}
	}

	void Chipset::PublishRomMetadata(RomImage& image) {
		rom_format = image.format;
		rom_target_name = std::move(image.target_name);
		rom_source = std::move(image.source);
		rom_entry = image.has_entry ? std::optional<uint32_t>{image.entry_address} : std::nullopt;
		abs_symbols = std::move(image.symbols);
	}

	void Chipset::SetupInternals() {
		std::vector<uint8_t> raw;
		try {
			raw = emulator.ReadModelResource(emulator.ModelDefinition.rom_path);
		}
		catch (const std::exception& error) {
			PANIC("Failed to read ROM: %s\n", error.what());
		}
		std::string error;
		auto image = DecodeRomImage(std::move(raw), emulator.hardware_id,
			emulator.ModelDefinition.real_hardware, emulator.ModelDefinition.rom_path, error);
		if (!image)
			PANIC("Failed to decode ROM '%s': %s\n", emulator.ModelDefinition.rom_path.c_str(), error.c_str());
		rom_data = std::move(image->rom);
		PublishRomMetadata(*image);
		core->SetupInternals();
	}

	void Chipset::SetupEpsInternals() {
		const auto unpacked_entry = emulator.ModelDefinition.extra.find("is_unpacked_nibbles");
		const bool is_unpacked_nibbles = unpacked_entry != emulator.ModelDefinition.extra.end() &&
			unpacked_entry->second != "0" && unpacked_entry->second != "false";
		const auto rom_format = is_unpacked_nibbles ? Eps6800RomFormat::UnpackedNibbles :
			Eps6800RomFormat::PackedLittleEndian;
		if (!epscpu || !epscpu->LoadRom(rom_data, rom_format))
			PANIC("Invalid EPS6800 ROM for configured format %s\n", Eps6800RomFormatName(rom_format));
		if (!emulator.ModelDefinition.flash_path.empty()) {
			try {
				flash_data = emulator.ReadModelResource(emulator.ModelDefinition.flash_path);
			}
			catch (const std::exception& error) {
				PANIC("Failed to read EPS flash: %s\n", error.what());
			}
			constexpr size_t eps_flash_bytes = 0x10000;
			if (flash_data.size() < eps_flash_bytes)
				PANIC("Invalid EPS flash size %zu (expected at least %zu bytes)\n",
					flash_data.size(), eps_flash_bytes);
			flash_data.resize(eps_flash_bytes);
			if (!epscpu->LoadFlash(flash_data))
				PANIC("Failed to load EPS flash image\n");
		}
	#ifndef CASIOEMU_DISABLE_RAM_IMAGE
		if (emulator.HasModelResource("ram.dmp")) {
			try {
				const auto saved_ram = emulator.ReadModelResource("ram.dmp");
				if (!epscpu->ImportRam(saved_ram))
					logger::Info("[EPS][Warn] Ignoring ram.dmp with unsupported size %zu\n", saved_ram.size());
				else
					logger::Info("[EPS][Info] RAM image loaded from ram.dmp\n");
			}
			catch (const std::exception& error) {
				logger::Info("[EPS][Warn] Failed to load RAM image: %s\n", error.what());
			}
		}
		eps_ram_save_thread_stop = false;
		eps_ram_save_thread = std::thread([this] {
			std::unique_lock lock(eps_ram_save_thread_mutex);
			while (!eps_ram_save_thread_stop) {
				if (eps_ram_save_thread_cv.wait_for(
						lock,
						std::chrono::milliseconds(EPS_RAM_SAVE_INTERVAL_MS),
						[this] { return eps_ram_save_thread_stop; }))
					break;
				lock.unlock();
				PersistEpsRam();
				lock.lock();
			}
		});
	#endif
		for (auto& peripheral : peripherals)
			peripheral->Initialise();
		// Keep legacy memory clients working without EPS knowledge in MMU.
		mmu.SetDebugMemory(&core->Debug());
		mmu.SetupInternals();
	}

	void Chipset::SetupU8Internals() {
		if (emulator.hardware_id == HW_FX_5800P) {
			if (emulator.ModelDefinition.flash_path.empty())
				PANIC("FX-5800P requires a separate flash image\n");
			try {
				flash_data = emulator.ReadModelResource(emulator.ModelDefinition.flash_path);
			}
			catch (const std::exception& error) {
				PANIC("Failed to read flash: %s\n", error.what());
			}
			constexpr size_t fx5800p_flash_bytes = 0x80000;
			if (flash_data.size() != fx5800p_flash_bytes)
				PANIC("Invalid FX-5800P flash size %zu (expected %zu bytes)\n",
					flash_data.size(), fx5800p_flash_bytes);
			//memset(&flash_data[0x20000], 0xff, 0x10000); // TODO: check clear ram flag
			//memset(&flash_data[0x30000], 0, 0x8000);
			//memset(&flash_data[0x38000], 0xff, 0x8000);
			//flash_data[0x37FFE] = 0xff;
			//flash_data[0x37FFF] = 0x44;
		}
#ifndef TEST_BUILD
		{
			auto ri = rom_info(rom_data, flash_data);
			if (ri.ok) {
				printf("[Chipset][Info] Model:       %s\n", ri.ver);
				printf("[Chipset][Info] CalcID:      %llx\n", *(unsigned long long*)ri.cid);
				printf("[Chipset][Info] Target SUM:  %02x ,Calculated SUM: %02x\n", ri.desired_sum, ri.real_sum);
				auto res = (ri.real_sum == ri.desired_sum);
				if (res != real_hardware)
					printf("[Chipset][Warn] SUM %s!\n", res ? "OK" : "NG");
			}
		}
#endif
		GetRamSize(emulator.hardware_id);
		for (auto& peripheral : peripherals)
			peripheral->Initialise();

		ConstructInterruptSFR();
		ConstructClockGenerator();

		cpu.SetupInternals();
		mmu.SetupInternals();
		// Every region is installed now; peripherals only gate power from here on.
		mmu.Seal();
	}

	void Chipset::Reset() { core->Reset(); }

	void Chipset::ResetU8() {
		InvalidateCode();
		if (emulator.hardware_id == HW_TI_MATH_PRINT) {
			std::fill_n(interrupts_active, INT_COUNT, false);
			pending_interrupt_count = 0;
		}
		ResetInterruptSFR();
		isMIBlocked = false;

		ResetClockGenerator();

		SegmentAccess = false;
		data_BLKCON = 0;

		RaiseEvent(on_reset, *this);

		for (auto& peripheral : peripherals)
			peripheral->Reset();
		cpu.Reset();

		interrupts_active[INT_RESET] = true;
		pending_interrupt_count = 1;

		run_mode = RM_RUN;
		emulator.qr_code.Reset(false);
	}

	void Chipset::Break() { core->Break(); }

	void Chipset::BreakU8() {
		if (cpu.GetExceptionLevel() > 1) {
			Reset();
			return;
		}

		InterruptEventArgs iea{};
		iea.index = INT_BREAK;
		RaiseEvent(on_brk, *this, iea);
		if (iea.handled)
			return;

		if (interrupts_active[INT_BREAK])
			return;
		interrupts_active[INT_BREAK] = true;
		pending_interrupt_count++;
	}

	void Chipset::Halt() {
		EnterStandby(RM_HALT);
	}

	void Chipset::DeepHalt() {
		EnterStandby(RM_DEEP_HALT);
	}

	void Chipset::HaltH() {
		if (!LSCLKMode) EnterStandby(RM_HALT_H);
	}

	bool Chipset::HasWakeRequest(RunMode mode) const {
		const uint64_t wake_mask = mode == RM_STOP ? (data_int_mask & 0xFF00) : (data_int_mask | uint64_t{1});
		return (data_int_pending & wake_mask) != 0 ||
			interrupts_active[INT_RESET] || interrupts_active[INT_BREAK] || interrupts_active[INT_EMULATOR];
	}

	void Chipset::EnterStandby(RunMode mode) {
		// An already enabled request inhibits standby, independently of MIE.
		if (emulator.hardware_id == HW_TI_MATH_PRINT && HasWakeRequest(mode)) return;
		standby_wake_ticks = 0;
		run_mode = mode;
	}

	bool Chipset::AdvanceStandbyWake() {
		if (run_mode == RM_RUN) return true;
		if (!standby_wake_ticks) {
			if (!HasWakeRequest(run_mode)) return false;
			// Q416A/Q418A RC reference: DEEP-HALT waits 23 LSCLK
			// cycles + 256 OSCLK + 2 OSCLK; HALT-H takes ~70 us.
			// TI silicon and PLL/crystal restart timing are not confirmed.
			const uint64_t rate = emulator.GetCyclesPerSecond();
			if (run_mode == RM_DEEP_HALT || run_mode == RM_STOP) {
				const unsigned low_cycles = run_mode == RM_STOP ? 43 : 23;
				standby_wake_ticks = (low_cycles * rate + LSCLKFreq - 1) / LSCLKFreq + (LSCLKMode ? 0 : 258);
			}
			else if (run_mode == RM_HALT_H)
				standby_wake_ticks = (70 * rate + 999999) / 1000000;
			else
				standby_wake_ticks = 1;
		}
		if (--standby_wake_ticks) return false;
		run_mode = RM_RUN;
		return true;
	}

	void Chipset::Stop() {
		EnterStandby(RM_STOP);
		emulator.qr_code.HandleStop(emulator);
	}

	bool Chipset::GetRunningState() {
		if (run_mode == RM_RUN)
			return true;
		return false;
	}

	void Chipset::RaiseEmulator() {
		if (interrupts_active[INT_EMULATOR])
			return;
		interrupts_active[INT_EMULATOR] = true;
		pending_interrupt_count++;
	}

	void Chipset::RequestNonmaskable() {
		SetInterruptPendingSFR(INT_NONMASKABLE, true);
		if (emulator.hardware_id == HW_TI_MATH_PRINT || (data_int_mask & 1))
			RaiseNonmaskable();
	}

	void Chipset::RaiseNonmaskable() {

		InterruptEventArgs iea{};
		iea.index = INT_MASKABLE;
		RaiseEvent(on_interrupt, *this, iea);
		if (iea.handled)
			return;

		if (interrupts_active[INT_NONMASKABLE])
			return;
		interrupts_active[INT_NONMASKABLE] = true;
		pending_interrupt_count++;
	}

	void Chipset::ResetNonmaskable() {
		if (!interrupts_active[INT_NONMASKABLE])
			return;
		interrupts_active[INT_NONMASKABLE] = false;
		pending_interrupt_count--;
	}

	void Chipset::RaiseMaskable(size_t index) {
		if (index < INT_MASKABLE || index >= INT_SOFTWARE)
			printf("[Chipset][Warn] %zu is not a valid maskable interrupt index\n", index);

		InterruptEventArgs iea{};
		iea.index = static_cast<uint8_t>(index); // this conversion is guaranteed
		RaiseEvent(on_interrupt, *this, iea);
		if (iea.handled)
			return;

		if (interrupts_active[index])
			return;

		interrupts_active[index] = true;
		pending_interrupt_count++;
	}

	void Chipset::ResetMaskable(size_t index) {
		if (index < INT_MASKABLE || index >= INT_SOFTWARE)
			printf("[Chipset][Warn] %zu is not a valid maskable interrupt index\n", index);
		if (!interrupts_active[index])
			return;
		interrupts_active[index] = false;
		pending_interrupt_count--;
	}

	void Chipset::RaiseSoftware(size_t index) {
		if (emulator.ModelDefinition.hardware_id == HW_TI_MATH_PRINT) {
			// ER0, not a firmware-specific RAM address, identifies the SWI
			// display payload. Leave real hardware exception handling intact.
			if (index == 4 || (index == 1 && !emulator.ModelDefinition.real_hardware)) {
				if (auto* display = QueryInterface<ITiSvDisplay>()) {
					const uint16_t address = static_cast<uint16_t>(cpu.reg_r[0]) |
						(static_cast<uint16_t>(cpu.reg_r[1]) << 8);
					if (index == 4) {
						uint32_t status = 0;
						for (unsigned i = 0; i < 4; ++i)
							status |= uint32_t(mmu.ReadData(static_cast<uint16_t>(address + i), false)) << (i * 8);
						display->SetTiSvStatus(status);
					}
					else {
						std::array<uint8_t, ITiSvDisplay::FrameBytes> frame{};
						for (size_t i = 0; i < frame.size(); ++i)
							frame[i] = mmu.ReadData(static_cast<uint16_t>(address + i), false);
						display->SetTiSvFrame(frame);
					}
				}
			}
			if ((tiDiagMode || !emulator.ModelDefinition.real_hardware) && index == 0x02) {
				int dl = 500;
				while (dl > 0 && tiKey == 0) {
					SDL_Delay(24);
					dl -= 24;
				}
				emulator.chipset.cpu.reg_r[1] = 0;
				emulator.chipset.cpu.reg_r[0] = tiKey;
				tiKey = 0;
				return;
			}
			if (!emulator.ModelDefinition.real_hardware) {
				emulator.chipset.cpu.reg_r[1] = 0;
				emulator.chipset.cpu.reg_r[0] = 0;
				return;
			}
		}
		index += 0x40;
		if (interrupts_active[index])
			return;
		interrupts_active[index] = true;
		pending_interrupt_count++;
	}

	size_t Chipset::SelectInterrupt(bool& taken) const {
		const size_t old_exception_level = cpu.reg_psw.raw & CPU::PSW_ELEVEL;

		size_t index = 0;
		bool acceptable = true;
		// * Reset has priority over everything.
		if (interrupts_active[INT_RESET])
			index = INT_RESET;
		// * Software interrupts are immediately accepted.
		if (!index)
			for (size_t ix = INT_SOFTWARE; ix != INT_COUNT; ++ix)
				if (interrupts_active[ix]) {
					index = ix;
					break;
				}
		// * No need to check the old exception level as NMICI has an exception level of 3.
		if (!index && interrupts_active[INT_EMULATOR])
			index = INT_EMULATOR;
		// * No need to check the old exception level as BRK initiates a reset if
		//   the currect exception level is greater than 1.
		if (!index && interrupts_active[INT_BREAK])
			index = INT_BREAK;
		if (!index && interrupts_active[INT_NONMASKABLE]) {
			index = INT_NONMASKABLE;
			if (old_exception_level > 2) {
				acceptable = false;
			}
		}
		if (!index) {
			for (size_t ix = INT_MASKABLE; ix != INT_SOFTWARE; ++ix) {
				if (interrupts_active[ix]) {
					index = ix;
					if (old_exception_level > 1) {
						acceptable = false;
					}
					break;
				}
			}
		}

		if (index >= INT_MASKABLE && index < INT_SOFTWARE)
			taken = (cpu.reg_psw.raw & CPU::PSW_MIE) && acceptable && !isMIBlocked;
		else if (index == INT_NONMASKABLE)
			taken = acceptable;
		else
			taken = true;
		return index;
	}

	void Chipset::AcceptInterrupt() {
		bool taken;
		const size_t index = SelectInterrupt(taken);
		if (index >= INT_SOFTWARE && cpu.GetExceptionLevel() > 1)
			logger::Info("software interrupt while exception level was greater than 1\n"); // test on real hardware shows that SWI seems to be raised normally when ELEVEL=2

		size_t exception_level;
		switch (index) {
		case INT_RESET:
			exception_level = 0;
			break;

		case INT_BREAK:
		case INT_NONMASKABLE:
			exception_level = 2;
			break;

		case INT_EMULATOR:
			exception_level = 3;
			break;

		default:
			exception_level = 1;
			break;
		}

		if (taken) {
			if (index >= INT_MASKABLE && index < INT_SOFTWARE) {
				SetInterruptPendingSFR(index, false);
				cpu.Raise(exception_level, emulator.hardware_id == HW_TI_MATH_PRINT ? index - managed_interrupt_base : index);
			}
			else {
				cpu.Raise(exception_level, index);
				if (index == INT_NONMASKABLE) SetInterruptPendingSFR(INT_NONMASKABLE, false);
			}
			interrupts_active[index] = false;
			pending_interrupt_count--;
		}

		if (emulator.hardware_id != HW_TI_MATH_PRINT) run_mode = RM_RUN;
	}

	bool Chipset::GetInterruptPendingSFR(size_t index) {
		return data_int_pending & (static_cast<unsigned long long>(1) << (index - managed_interrupt_base));
	}

	void Chipset::SetInterruptPendingSFR(size_t index, bool val) {
		if (val)
			data_int_pending |= (static_cast<unsigned long long>(1) << (index - managed_interrupt_base));
		else
			data_int_pending &= ~(static_cast<unsigned long long>(1) << (index - managed_interrupt_base));
	}

	void Chipset::InputToPort(int port, int pin, bool value) {
		if (port == 0) {
			if (pin < 1 || pin > 3)
				PANIC("Trying to input to invalid pin %d of Port0!", pin);
			UserInput_level_Port0[pin - 1] = value;
			UserInput_state_Port0[pin - 1] = true;
			ioport->AcceptInput(0, pin - 1);
		}
		else if (port == 1) {
			if (pin < 0 || pin > 6)
				PANIC("Trying to input to invalid pin %d of Port1!", pin);
			UserInput_level_Port1[pin] = value;
			UserInput_state_Port1[pin] = true;
			ioport->AcceptInput(1, pin);
		}
		else {
			PANIC("Trying to input to invalid port %d!", port);
		}
	}

	void Chipset::RemovePortInput(int port, int pin) {
		if (port == 0) {
			if (pin < 1 || pin > 3)
				PANIC("Trying to remove input from invalid pin %d of Port0!", pin);
			UserInput_level_Port0[pin - 1] = false;
			UserInput_state_Port0[pin - 1] = false;
			ioport->AcceptInput(0, pin - 1);
		}
		else if (port == 1) {
			if (pin < 0 || pin > 6)
				PANIC("Trying to remove input from invalid pin %d of Port1!", pin);
			UserInput_level_Port1[pin] = false;
			UserInput_state_Port1[pin] = false;
			ioport->AcceptInput(1, pin);
		}
		else {
			PANIC("Trying to remove input from invalid port %d!", port);
		}
	}

	void Chipset::Frame() {
		for (auto peripheral : peripherals)
			peripheral->Frame();
	}

	void Chipset::Tick() {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (cpu_executing) return;
		CpuExecutionScope execute(cpu_executing);
		core->Tick();
	}

	void Chipset::Run(uint64_t budget) {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (cpu_executing) return;
		CpuExecutionScope execute(cpu_executing);
		core->Run(budget);
	}

	void Chipset::TickU8() {
		// * TODO: decrement delay counter, return if it's not 0

		const bool ti = emulator.hardware_id == HW_TI_MATH_PRINT;
		if (real_hardware || ti) {
			GenerateTickForClock();

			for (auto& peripheral : peripherals) {
				switch (peripheral->clock_type) {
				case CLOCK_UNDEFINED:
					peripheral->Tick();
					break;
				case CLOCK_LSCLK:
					if (LTBCReset)
						peripheral->ResetLSCLK();
					if (LSCLKTick)
						peripheral->Tick();
					break;
				case CLOCK_HSCLK:
					if (HSCLKTick)
						peripheral->Tick();
					break;
				case CLOCK_SYSCLK:
					if (SYSCLKTick)
						peripheral->Tick();
					break;
				default:
					break;
				}
			}
		}
		else {
			for (auto& peripheral : peripherals) {
				switch (peripheral->clock_type) {
				case CLOCK_UNDEFINED:
				case CLOCK_HSCLK:
				case CLOCK_SYSCLK:
					peripheral->Tick();
					break;
				default:
					break;
				}
			}
			HSCLKTick = SYSCLKTick = true;
		}

		const bool awake = !ti || AdvanceStandbyWake();
		if (pending_interrupt_count && awake) {
			AcceptInterrupt();
			for (auto peripheral : peripherals)
				peripheral->TickAfterInterrupts();
		}

		if (run_mode == RM_RUN && SYSCLKTick) {
#ifdef CASIOEMU_TICK_PROFILE
			if (tick_profile::enabled) {
				const auto start = tick_profile::Now();
				cpu.Next();
				tick_profile::cpu_cycles += tick_profile::Now() - start;
				++tick_profile::cpu_calls;
			}
			else
#endif
				cpu.Next();
		}

		LSCLKTick = false;
		LTBCReset = false;
		HSCLKTick = false;
		SYSCLKTick = false;
		OSCLKTick = false;
		++schedule_stats.ticks;
	}
	bool Chipset::StepTiMultiView(unsigned instructions) {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (cpu_executing) return false;
		CpuExecutionScope execute(cpu_executing);
		return core->Step(instructions);
	}

	void Chipset::EmulatorTick() {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (emulator.hardware_id == HW_TI_MATH_PRINT) return;
		for (auto& peripheral : peripherals) {
			switch (peripheral->clock_type) {
			case CLOCK_LSCLK:
			case CLOCK_EMUCLK:
				peripheral->Tick();
				break;
			default:
				break;
			}
		}
	}

	void Chipset::UIEvent(SDL_Event event) {
		const std::lock_guard execution_lock(emulator.access_mx);
		for (auto peripheral : peripherals)
			peripheral->UIEvent(event);
	}

	void Chipset::SaveStateAll(std::ostream& os) {
		const std::lock_guard execution_lock(emulator.access_mx);
		if (emulator.hardware_id == HW_TI_MATH_PRINT) {
			Binary::Write(os, uint32_t{0x53560002});
			TransferTiState([&](auto&... fields) { (Binary::Write(os, fields), ...); });
		}
		core->SaveState(os);
	}

	void Chipset::SaveU8State(std::ostream& os) {
		for (auto& peripheral : peripherals)
			peripheral->SaveState(os);
		Binary::Write(os, cpu.reg_r);
		Binary::Write(os, cpu.reg_cr);
		Binary::Write(os, cpu.reg_psw);
		Binary::Write(os, cpu.reg_pc);
		Binary::Write(os, cpu.reg_csr);
		Binary::Write(os, cpu.reg_epsw);
		Binary::Write(os, cpu.reg_elr);
		Binary::Write(os, cpu.reg_ecsr);
		Binary::Write(os, cpu.reg_sp);
		Binary::Write(os, cpu.reg_ea);
		Binary::Write(os, cpu.reg_dsr);
	}

	void Chipset::LoadStateAll(std::istream& is) {
		const std::lock_guard execution_lock(emulator.access_mx);
		// TI peripherals restore independently. Keep a complete rollback image so
		// a later validation failure cannot leave the CPU and LCD at different times.
		if (!core->TransactionalState()) {
			LoadStateUnchecked(is);
			return;
		}
		std::ostringstream backup(std::ios::binary);
		SaveStateAll(backup);
		try {
			LoadStateUnchecked(is);
			if (!is) throw std::runtime_error("Truncated TI snapshot");
		}
		catch (...) {
			std::istringstream restore(backup.str(), std::ios::binary);
			LoadStateUnchecked(restore);
			throw;
		}
	}

	void Chipset::LoadStateUnchecked(std::istream& is) {
		if (emulator.hardware_id == HW_TI_MATH_PRINT) {
			uint32_t version = 0;
			Binary::Read(is, version);
			if (!is || version != 0x53560002) throw std::runtime_error("Unsupported SmartView snapshot version");
			const auto read_bool = [&](bool& value) {
				uint8_t byte = 0;
				Binary::Read(is, byte);
				if (!is || byte > 1) throw std::runtime_error("Invalid SmartView boolean state");
				value = byte != 0;
			};
			const auto read_field = [&](auto& field) {
				using T = std::remove_reference_t<decltype(field)>;
				if constexpr (std::is_same_v<T, bool>) read_bool(field);
				else if constexpr (std::is_array_v<T> && std::is_same_v<std::remove_extent_t<T>, bool>)
					for (auto& value : field) read_bool(value);
				else Binary::Read(is, field);
			};
			TransferTiState([&](auto&... fields) { (read_field(fields), ...); });
			if (!is || run_mode < RM_STOP || run_mode > RM_HALT_H ||
				pending_interrupt_count != std::count(std::begin(interrupts_active), std::end(interrupts_active), true) ||
				ClockDiv < 1 || ClockDiv > 32 || (ClockDiv & (ClockDiv - 1)))
				throw std::runtime_error("Invalid SmartView chipset state");
			// Loading state must not raise new requests through SetEnabled().
			for (size_t i = 0; i < EffectiveMICount; ++i)
				MaskableInterrupts[i].enabled = data_int_mask & (uint64_t{1} << (i + 1));
		}
		core->LoadState(is);
	}

	void Chipset::LoadU8State(std::istream& is) {
		// Snapshot readers may restore flash and the code map independently.
		// Defer reclaiming executable memory until no block is running.
		InvalidateCode();
		cpu.Debug().Reset();
#ifdef DBG
		cpu.stack.get()->clear();
#endif
		for (auto& peripheral : peripherals)
			peripheral->LoadState(is);
		Binary::Read(is, cpu.reg_r);
		Binary::Read(is, cpu.reg_cr);
		Binary::Read(is, cpu.reg_psw);
		Binary::Read(is, cpu.reg_pc);
		Binary::Read(is, cpu.reg_csr);
		Binary::Read(is, cpu.reg_epsw);
		Binary::Read(is, cpu.reg_elr);
		Binary::Read(is, cpu.reg_ecsr);
		Binary::Read(is, cpu.reg_sp);
		Binary::Read(is, cpu.reg_ea);
		Binary::Read(is, cpu.reg_dsr);
	}
} // namespace casioemu
