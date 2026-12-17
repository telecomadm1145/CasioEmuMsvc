#pragma once

#include <SDL_rect.h>
#include "ModelInfo.h"

// Bridge UI geometry explicitly. The model's Rect is identical in every
// translation unit, including clients built without SDL headers.
inline constexpr SDL_Rect ToSdlRect(Rect rect) noexcept {
	return {rect.x, rect.y, rect.w, rect.h};
}
