#pragma once
#include <cstdint>

namespace casioemu {
	class Peripheral* CreateKeyboard(class Emulator& emu);

	// Forward declaration if Button struct is not fully defined here
	// struct Button;
	// Host coordinates are already in calculator-face space. The pointer id
	// identifies one contact; the mouse uses -1. A sticky right click toggles.
	class IKeyboardPointerInput {
	public:
		virtual ~IKeyboardPointerInput() = default;
		virtual void PointerButton(int x, int y, int64_t id, bool pressed, bool sticky) = 0;
		virtual bool ToggleFactoryTest() = 0;
	};

	class IKeyboardAutomation {
	public:
		/// Press or release the button matching the given KI/KO bit indices (0-based).
		virtual void Key(int ki, int ko, bool pressed) = 0;
		/// Release all non-stuck buttons programmatically.
		virtual void ReleaseAll() = 0;
		/// Press/release a button by raw kiko code byte (same encoding as ModelInfo::buttons[].kiko).
		virtual void PressCode(uint8_t code, bool pressed) = 0;
		/// Bind and drive integer host key identifiers used by the front end.
		virtual void BindKeycode(int keycode, uint8_t code) = 0;
		virtual void HandleKeycode(int keycode, bool pressed) = 0;
		/// When disabled, releases take effect immediately instead of being held for the
		/// model's minimum press time in wall-clock milliseconds. Headless tools disable
		/// it and time key presses in emulated ticks so runs are reproducible.
		virtual void SetMinimumPressFilter(bool enabled) = 0;
	};
} // namespace casioemu
