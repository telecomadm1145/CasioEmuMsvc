// ???
#include <SDL_rect.h>
#include "ModelConfig.h"
#include "ModelInfo.h"
// 

#include "StartupUi.h"
#include "OnlineLoopbackServer.h"
#include "OnlineModelClient.h"
#include "OnlineModelPackage.h"
#include "UpdateChecker.h"
#include <OnlineBuildConfig.h>
#include "3rd_licenses.h"
#include "Binary.h"
#include "Config.hpp"
#include "Gui/imgui/imgui.h"
#include "Gui/imgui/imgui_impl_sdl2.h"
#include "Gui/imgui/imgui_impl_sdlrenderer2.h"
#include "Localization.h"
#include "RendererBackend.h"
#include "RomPackage.h"
#include "Romu.h"
#include "SysDialog.h"
#include "Ui.hpp"
#include "sdl_win32_extra.h"
#include <Gui.h>
#include <SDL.h>
#include <SDL_image.h>
#include <array>
#include <filesystem>
#include <imgui.h>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>

#ifdef _WIN32
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windows.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#endif
#include "Ext/Random.hpp"
#include "DiscordRPC.h"

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <limits.h>
#endif

#ifdef __IOS__
#include "Ext/IOSNativeBridge.h"
#endif
// Included unconditionally (not just #ifdef __IOS__): ShortcutLaunch.h
// provides its own internal no-op fallbacks for every other platform, via
// #ifdef IOS/#else inside the header itself, specifically so call sites
// like HandlePotentialShortcutLaunch() below don't need their own #ifdef
// guards.
#include "Ext/ShortcutLaunch.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>

#ifdef __ANDROID__
#include "../Gui/ThemeManager.h"
#include <SDL.h>
#include <SDL_system.h>
#include <android/log.h>
#include <jni.h>

static JavaVM* g_VM = nullptr;

extern "C"
{
	JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
		g_VM = vm;
		return JNI_VERSION_1_6;
	}
}

// Helper function to get JNIEnv
bool GetJNIEnv(JNIEnv** env) {
	if (g_VM == nullptr) {
		return false;
	}

	jint result = g_VM->GetEnv((void**)env, JNI_VERSION_1_6);
	if (result == JNI_EDETACHED) {
		if (g_VM->AttachCurrentThread(env, nullptr) != 0) {
			return false;
		}
	}
	else if (result != JNI_OK) {
		return false;
	}
	return true;
}

// Helper function to detach current thread from JVM
void DetachCurrentThread() {
	if (g_VM != nullptr) {
		g_VM->DetachCurrentThread();
	}
}
#endif

inline SDL_Window* window2;
inline SDL_Renderer* renderer2;
inline std::vector<UIWindow*>* windows2;

void RenderClippedSprite(SDL_Renderer* renderer, SDL_Texture* texture, const casioemu::SpriteInfo& sprite) {
	SDL_Rect srcRect = sprite.src;
	SDL_Rect destRect = sprite.dest;

	// Calculate the aspect ratio of src and dest
	float aspectRatioSrc = (float)srcRect.w / (float)srcRect.h;
	float aspectRatioDest = (float)destRect.w / (float)destRect.h;

	// Adjust the srcRect to fit within the destRect, keeping the aspect ratio
	if (aspectRatioSrc > aspectRatioDest) {
		int newHeight = srcRect.w / aspectRatioDest;
		srcRect.y += (srcRect.h - newHeight) / 2;
		srcRect.h = newHeight;
	}
	else {
		int newWidth = srcRect.h * aspectRatioDest;
		srcRect.x += (srcRect.w - newWidth) / 2;
		srcRect.w = newWidth;
	}

	// Render the texture using the adjusted source and destination rectangles
	SDL_RenderCopy(renderer, texture, &srcRect, &destRect);
}

class ModelEditor : public UIWindow {
	std::filesystem::path pth;
	casioemu::ModelInfo mi;
	std::string original_rom_path;
	std::string original_flash_path;
	int v;
	int k;
	char path1[260];
	char path2[260];
	char path3[260];
	char name[260];
	SDL_Texture* sdl_t = 0;
	ImVec2 imgSz;
	casioemu::SpriteInfo imgSp;
	float color[3];

	char buffer[260];
	char buffer2[12];

	casioemu::ButtonInfo* btninfo{};
	bool init_failed = false;
	std::string selected_sprite_key;

public:
	ModelEditor(std::filesystem::path path) : UIWindow("Model Editor##114514"), pth(path) {
		try {
			std::string error;
			if (!casioemu::LoadModelInfoFromFolder(path, mi, nullptr, &error)) {
				throw std::runtime_error(error);
			}
			v = mi.csr_mask;
			k = mi.pd_value;
			strncpy(path1, mi.interface_path.c_str(), sizeof(path1) - 1);
			path1[sizeof(path1) - 1] = '\0';
			strncpy(path2, mi.rom_path.c_str(), sizeof(path2) - 1);
			path2[sizeof(path2) - 1] = '\0';
			strncpy(path3, mi.flash_path.c_str(), sizeof(path3) - 1);
			path3[sizeof(path3) - 1] = '\0';
			original_rom_path = mi.rom_path;
			original_flash_path = mi.flash_path;
			strncpy(name, mi.model_name.c_str(), sizeof(name) - 1);
			name[sizeof(name) - 1] = '\0';
			color[0] = mi.ink_color.r / 255.0f;
			color[1] = mi.ink_color.g / 255.0f;
			color[2] = mi.ink_color.b / 255.0f;
			LoadInterface();
		}
		catch (const std::exception& e) {
			std::cerr << "Failed to load ModelEditor: " << e.what() << std::endl;
			init_failed = true;
		}
	}
	~ModelEditor() override {
		if (sdl_t)
			SDL_DestroyTexture(sdl_t);
	}
	bool IsBoardModel() const {
		return !mi.board_path.empty();
	}
	static bool HasSvgExtension(const std::filesystem::path& path) {
		auto ext = path.extension().string();
		for (auto& ch : ext)
			ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		return ext == ".svg";
	}
	SDL_Surface* LoadInterfaceSurface(const std::filesystem::path& path, const casioemu::SpriteInfo& interface_sprite) {
		if (!HasSvgExtension(path))
			return IMG_Load(path.string().c_str());

		std::ifstream stream(path, std::ios::binary);
		if (!stream)
			return nullptr;
		const std::string svg{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
		if (svg.empty())
			return nullptr;

		const int width = interface_sprite.src.w > 0 ? interface_sprite.src.w : 1;
		const int height = interface_sprite.src.h > 0 ? interface_sprite.src.h : 1;
		SDL_RWops* rw = SDL_RWFromConstMem(svg.data(), static_cast<int>(svg.size()));
		if (!rw)
			return nullptr;
		SDL_Surface* surface = IMG_LoadSizedSVG_RW(rw, width, height);
		SDL_RWclose(rw);
		if (!surface)
			SDL_Log("[StartupUI][Warn] IMG_LoadSizedSVG_RW failed for editor interface SVG: %s", IMG_GetError());
		return surface;
	}
	void RenderSprite(const casioemu::SpriteInfo& sprite, ImTextureID texture_id, const ImVec2& texture_size, const ImVec2& render_size) {

		// 计算 UV 坐标
		ImVec2 uv0(
			sprite.src.x / texture_size.x,
			sprite.src.y / texture_size.y);
		ImVec2 uv1(
			(sprite.src.x + sprite.src.w) / texture_size.x,
			(sprite.src.y + sprite.src.h) / texture_size.y);
		ImVec4 tint_clr{1, 1, 1, 1};
		if (!mi.enable_new_screen) {
			tint_clr.x = mi.ink_color.r / 255.0f;
			tint_clr.y = mi.ink_color.g / 255.0f;
			tint_clr.z = mi.ink_color.b / 255.0f;
		}
		// 渲染裁剪后的图像
		ImGui::Image(
			texture_id,
			render_size,
			uv0,
			uv1, tint_clr);
	}
	void RenderSprite2(const casioemu::SpriteInfo& sprite, ImTextureID texture_id, const ImVec2& texture_size, const ImVec2& render_size) {

		// 计算 UV 坐标
		ImVec2 uv0(
			sprite.src.x / texture_size.x,
			sprite.src.y / texture_size.y);
		ImVec2 uv1(
			(sprite.src.x + sprite.src.w) / texture_size.x,
			(sprite.src.y + sprite.src.h) / texture_size.y);
		// 渲染裁剪后的图像
		ImGui::Image(
			texture_id,
			render_size,
			uv0,
			uv1);
	}
	void RenderSprite3(const casioemu::SpriteInfo& sprite, ImTextureID texture_id, const ImVec2& texture_size, const ImVec2& render_size) {

		// 计算 UV 坐标
		ImVec2 uv0(
			sprite.src.x / texture_size.x,
			sprite.src.y / texture_size.y);
		ImVec2 uv1(
			(sprite.src.x + sprite.src.w) / texture_size.x,
			(sprite.src.y + sprite.src.h) / texture_size.y);
		ImVec4 tint_clr{1, 1, 1, 1};
		tint_clr.x = mi.ink_color.r / 255.0f;
		tint_clr.y = mi.ink_color.g / 255.0f;
		tint_clr.z = mi.ink_color.b / 255.0f;
		// 渲染裁剪后的图像
		ImGui::Image(
			texture_id,
			render_size,
			uv0,
			uv1, tint_clr);
	}
	void LoadInterface() {
		if (sdl_t) {
			SDL_DestroyTexture(sdl_t);
			sdl_t = nullptr;
		}
		if (mi.sprites.find("rsd_interface") != mi.sprites.end()) {
			SDL_Surface* surface = LoadInterfaceSurface(pth / mi.interface_path, mi.sprites["rsd_interface"]);
			if (surface) {
				sdl_t = SDL_CreateTextureFromSurface(renderer2, surface);
				imgSz = {(float)surface->w, (float)surface->h};
				SDL_FreeSurface(surface);
			}
			imgSp = mi.sprites["rsd_interface"];
		}
	}
	void RenderCore() override {
		if (init_failed) {
			ImGui::TextColored({1.0f, 0.0f, 0.0f, 1.0f}, "Failed to load model configuration. The file might be corrupted.");
			if (ImGui::Button("Close")) {
				open = false;
			}
			return;
		}

		auto y = ImGui::GetCursorPosY();
		const bool is_board_model = IsBoardModel();
		const int model_width = is_board_model ? imgSp.dest.w : imgSp.src.w;
		auto scaleFactor = model_width > 0 ? (400.f / model_width) : 1.0f;
		if (sdl_t != 0) {
			ImGui::SetCursorPosX(0);
			RenderSprite2(imgSp, (ImTextureID)sdl_t, imgSz, {400, 400.0f * imgSp.dest.h / imgSp.dest.w});
			if (!is_board_model) {
				for (auto& sp : mi.sprites) {
					if (sp.first != "rsd_pixel" && sp.first != "rsd_interface") {
						ImGui::SetCursorPos({(float)sp.second.dest.x * scaleFactor, (float)sp.second.dest.y * scaleFactor + y});
						RenderSprite(sp.second, (ImTextureID)sdl_t, imgSz, {scaleFactor * (float)sp.second.dest.w, scaleFactor * (float)sp.second.dest.h});
						if (sp.first == selected_sprite_key) {
							auto min_p = ImGui::GetItemRectMin();
							auto max_p = ImGui::GetItemRectMax();
							ImGui::GetWindowDrawList()->AddRect(min_p, max_p, IM_COL32(255, 0, 0, 255), 0.0f, 0, 2.0f);
						}
					}
				}
				auto sp2 = mi.sprites["rsd_pixel"];
				if (mi.hardware_id == casioemu::HW_ES_PLUS || mi.hardware_id == casioemu::HW_FX_5800P || casioemu::IsEpsFamily(mi.hardware_id)) {
					for (size_t j = 0; j < 31; j++) {
						for (size_t i = 0; i < 96; i++) {
							ImGui::SetCursorPos({(float)(sp2.dest.x + i * sp2.dest.w) * scaleFactor, (float)(sp2.dest.y + j * sp2.dest.h) * scaleFactor + y});
							RenderSprite3(sp2, (ImTextureID)sdl_t, imgSz, {scaleFactor * (float)sp2.dest.w, scaleFactor * (float)sp2.dest.h});
						}
					}
				}
				else {
					for (size_t j = 0; j < 63; j++) {
						for (size_t i = 0; i < 192; i++) {
							ImGui::SetCursorPos({(float)(sp2.dest.x + i * sp2.dest.w) * scaleFactor, (float)(sp2.dest.y + j * sp2.dest.h) * scaleFactor + y});
							RenderSprite3(sp2, (ImTextureID)sdl_t, imgSz, {scaleFactor * (float)sp2.dest.w, scaleFactor * (float)sp2.dest.h});
						}
					}
				}
			}
		}
		else {
			ImGui::SetCursorPosX(0);
			ImGui::Dummy({400, 600});
			ImGui::SetCursorPos({0, y});
			ImGui::TextUnformatted("Failed to load interface preview.");
		}
		for (size_t button_index = 0; button_index < mi.buttons.size(); ++button_index) {
			auto& btn = mi.buttons[button_index];
			ImGui::SetCursorPos({scaleFactor * btn.rect.x, scaleFactor * btn.rect.y + y});
			ImGui::PushID(btn.kiko + 20);
			const ImVec2 button_size{scaleFactor * btn.rect.w, scaleFactor * btn.rect.h};
			const bool clicked = is_board_model
				? ImGui::InvisibleButton(btn.keyname.c_str(), button_size)
				: ImGui::Button(btn.keyname.c_str(), button_size);
			if (clicked) {
				btninfo = &btn;
				strncpy(buffer, btn.keyname.c_str(), sizeof(buffer) - 1);
				buffer[sizeof(buffer) - 1] = '\0';
				SDL_itoa(btn.kiko, buffer2, 16);
			}
			if (is_board_model && btninfo == &btn) {
				auto min_p = ImGui::GetItemRectMin();
				auto max_p = ImGui::GetItemRectMax();
				ImGui::GetWindowDrawList()->AddRect(min_p, max_p, IM_COL32(255, 0, 0, 255), 0.0f, 0, 2.0f);
			}
			ImGui::PopID();
		}
		ImGui::SetCursorPos({400, y});
		if (ImGui::BeginChild("Model Info")) {
			if (ImGui::BeginTabBar("ModelEditorTabs")) {
				if (ImGui::BeginTabItem("General")) {
					ImGui::TextUnformatted("ModelEditor.Name"_lc);
					if (ImGui::InputText("##name", name, 260)) {
						mi.model_name = name;
					}
					ImGui::TextUnformatted("ModelEditor.InterfacePath"_lc);
					if (ImGui::InputText("##path1", path1, 260)) {
						mi.interface_path = path1;
					}
					ImGui::TextUnformatted("ModelEditor.RomPath"_lc);
					if (ImGui::InputText("##path2", path2, 260)) {
						mi.rom_path = path2;
					}
					ImGui::TextUnformatted("ModelEditor.FlashDumpPath"_lc);
					if (ImGui::InputText("##path3", path3, 260)) {
						mi.flash_path = path3;
					}
					ImGui::TextUnformatted("ModelEditor.CsrMask"_lc);
					if (ImGui::SliderInt("##a", &v, 0, 15, "0x%X")) {
						mi.csr_mask = v;
					}
					ImGui::TextUnformatted("ModelEditor.PdValue"_lc);
					if (ImGui::SliderInt("##q", &k, 0, 15, "0x%X")) {
						mi.pd_value = k;
					}
					ImGui::TextUnformatted("ModelEditor.HardwareType"_lc);
					ImGui::SetNextItemWidth(80);
					const auto* selected_descriptor = casioemu::FindHardwareDescriptor(mi.hardware_id);
					if (ImGui::BeginCombo("##cb", selected_descriptor ? selected_descriptor->display_name : "Invalid")) {
						for (const auto& descriptor : casioemu::HARDWARE_DESCRIPTORS) {
							bool is_selected = (mi.hardware_id == descriptor.hardware_id);
							if (ImGui::Selectable(descriptor.display_name, is_selected)) {
								mi.hardware_id = descriptor.hardware_id;
							}
							if (is_selected)
								ImGui::SetItemDefaultFocus();
						}
						ImGui::EndCombo();
					}
					ImGui::Checkbox("ModelEditor.SampleRom"_lc, &mi.is_sample_rom);
					ImGui::Checkbox("ModelEditor.NewRenderMethod"_lc, &mi.enable_new_screen);
					ImGui::Checkbox("ModelEditor.RealRom"_lc, &mi.real_hardware);
					ImGui::Checkbox("ModelEditor.LegacyKO"_lc, &mi.legacy_ko);
					if (ImGui::ColorEdit3("ModelEditor.InkColor"_lc, color)) {
						mi.ink_color.r = color[0] * 255;
						mi.ink_color.g = color[1] * 255;
						mi.ink_color.b = color[2] * 255;
					}
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Buttons")) {
					if (is_board_model) {
						if (btninfo) {
							ImGui::TextUnformatted("Button geometry is read from board.svg.");
							if (ImGui::InputText("ModelEditor.KeyName"_lc, buffer, 260)) {
								btninfo->keyname = buffer;
							}
							if (ImGui::InputText("ModelEditor.KIKO"_lc, buffer2, 12)) {
								btninfo->kiko = SDL_strtol(buffer2, 0, 16);
							}
						}
						else {
							ImGui::Text("Select a button from the preview to edit.");
						}
					}
					else if (btninfo) {
						if (ImGui::InputText("ModelEditor.KeyName"_lc, buffer, 260)) {
							btninfo->keyname = buffer;
						}
						if (ImGui::InputText("ModelEditor.KIKO"_lc, buffer2, 12)) {
							btninfo->kiko = SDL_strtol(buffer2, 0, 16);
						}
						ImGui::InputInt("X", &btninfo->rect.x);
						ImGui::InputInt("Y", &btninfo->rect.y);
						ImGui::InputInt("W", &btninfo->rect.w);
						ImGui::InputInt("H", &btninfo->rect.h);
					}
					else {
						ImGui::Text("Select a button from the preview to edit.");
					}
					ImGui::EndTabItem();
				}
				if (!is_board_model && ImGui::BeginTabItem("Sprites")) {
					ImGui::Text("Sprite List");
					ImGui::BeginChild("SpriteList", {0, 150}, true);

					for (auto& [key, sprite] : mi.sprites) {
						if (ImGui::Selectable(key.c_str(), selected_sprite_key == key)) {
							selected_sprite_key = key;
						}
					}
					ImGui::EndChild();

					if (!selected_sprite_key.empty() && mi.sprites.count(selected_sprite_key)) {
						auto& sprite = mi.sprites[selected_sprite_key];
						ImGui::Text("Selected: %s", selected_sprite_key.c_str());
						ImGui::Separator();
						ImGui::Text("Source Rect");
						ImGui::InputInt("Src X", &sprite.src.x);
						ImGui::InputInt("Src Y", &sprite.src.y);
						ImGui::InputInt("Src W", &sprite.src.w);
						ImGui::InputInt("Src H", &sprite.src.h);

						ImGui::Text("Dest Rect");
						ImGui::InputInt("Dest X", &sprite.dest.x);
						ImGui::InputInt("Dest Y", &sprite.dest.y);
						ImGui::InputInt("Dest W", &sprite.dest.w);
						ImGui::InputInt("Dest H", &sprite.dest.h);
					}
					ImGui::EndTabItem();
				}
				if (is_board_model && ImGui::BeginTabItem("Status")) {
					if (mi.status_sprite_indexes.empty()) {
						ImGui::TextUnformatted("No status sprites configured.");
					}
					else {
						for (auto& [key, index] : mi.status_sprite_indexes) {
							ImGui::PushID(key.c_str());
							ImGui::TextUnformatted(key.c_str());
							ImGui::SameLine(160.0f);
							ImGui::SetNextItemWidth(80.0f);
							ImGui::InputInt("Index", &index);
							ImGui::PopID();
						}
					}
					ImGui::EndTabItem();
				}
				ImGui::EndTabBar();
			}

			ImGui::Separator();
			if (ImGui::Button("Button.Save"_lc)) {
				std::set<int> used_kiko;
				bool duplicate_kiko = false;
				for (const auto& button : mi.buttons) {
					if (!used_kiko.insert(button.kiko).second) {
						duplicate_kiko = true;
						break;
					}
				}
				if (duplicate_kiko) {
					SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Error", "Duplicate KIKO values are not allowed.", nullptr);
					return;
				}
				// If the user renamed the ROM/flash filename in the editor,
				// rename the physical file on disk to match so the model
				// isn't silently dropped from the list next time it's scanned
				// (StartupUi's scan skips any model whose rom_path doesn't
				// point at an existing file).
				auto RenamePhysicalFile = [&](const std::string& old_name, const std::string& new_name) {
					if (old_name.empty() || new_name.empty() || old_name == new_name)
						return;
					std::error_code ec;
					std::filesystem::path old_full = pth / old_name;
					std::filesystem::path new_full = pth / new_name;
					if (std::filesystem::exists(old_full, ec) && !std::filesystem::exists(new_full, ec)) {
						std::filesystem::rename(old_full, new_full, ec);
						if (ec) {
							SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Warning",
								("Failed to rename '" + old_name + "' to '" + new_name + "': " + ec.message()).c_str(), nullptr);
						}
					}
				};
				RenamePhysicalFile(original_rom_path, mi.rom_path);
				RenamePhysicalFile(original_flash_path, mi.flash_path);

				casioemu::SaveModelInfoJson(pth, mi);
				this->open = false;
			}
		}
		ImGui::EndChild();
	}
};

inline char* stristr(const char* str1, const char* str2) {
	const char* p1 = str1;
	const char* p2 = str2;
	const char* r = *p2 == 0 ? str1 : 0;

	while (*p1 != 0 && *p2 != 0) {
		if (tolower((unsigned char)*p1) == tolower((unsigned char)*p2)) {
			if (r == 0) {
				r = p1;
			}

			p2++;
		}
		else {
			p2 = str2;
			if (r != 0) {
				p1 = r + 1;
			}

			if (tolower((unsigned char)*p1) == tolower((unsigned char)*p2)) {
				r = p1;
				p2++;
			}
			else {
				r = 0;
			}
		}

		p1++;
	}

	return *p2 == 0 ? (char*)r : 0;
}
inline std::string tohex(int n, int len) {
	std::string retval = "";
	for (int x = 0; x < len; x++) {
		retval = "0123456789ABCDEF"[n & 0xF] + retval;
		n >>= 4;
	}
	return retval;
}
inline std::string tohex(unsigned long long n, int len) {
	std::string retval = "";
	for (int x = 0; x < len; x++) {
		retval = "0123456789ABCDEF"[n & 0xF] + retval;
		n >>= 4;
	}
	return retval;
}
inline std::string sanitize_path(const std::string& input) {
	std::string result;
	for (unsigned char c : input) {
		// Allow ASCII alphanumeric, underscore, hyphen, dot, and space
		if ((c >= 'a' && c <= 'z') ||
			(c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') ||
			c == '_' || c == '-' || c == '.' || c == ' ') {
			result += c;
		}
		// Replace non-ASCII characters and unsafe characters with underscore
		else if ((unsigned char)c > 127 || c < 32) {
			result += '_';
		}
	}
	// Remove leading/trailing spaces and dots
	size_t start = result.find_first_not_of(" .");
	size_t end = result.find_last_not_of(" .");
	if (start != std::string::npos) {
		result = result.substr(start, end - start + 1);
	}
	else {
		result = "unnamed"; // Fallback if string becomes empty
	}
	// Collapse consecutive underscores
	size_t pos = 0;
	while ((pos = result.find("__", pos)) != std::string::npos) {
		result.erase(pos, 1);
	}
	return result;
}
#ifdef _WIN32
static bool CreateDesktopShortcut(const std::filesystem::path& model_path, const std::string& shortcut_name, const std::string& icon_path_str) {
	// Get the desktop path
	wchar_t desktopPath[MAX_PATH];
	if (FAILED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, desktopPath))) {
		std::cerr << "[Shortcut] Failed to get desktop path\n";
		return false;
	}

	// Get the executable path
	wchar_t exePath[MAX_PATH];
	GetModuleFileNameW(NULL, exePath, MAX_PATH);

	// Get the working directory (exe directory)
	std::filesystem::path exe_dir = std::filesystem::path(exePath).parent_path();

	// Build the argument: the model path (absolute)
	std::filesystem::path abs_model = std::filesystem::absolute(model_path);
	std::wstring arguments = L"\"" + abs_model.wstring() + L"\"";

	// Build shortcut file path
	std::wstring sanitized_name(shortcut_name.begin(), shortcut_name.end());
	std::wstring lnkPath = std::wstring(desktopPath) + L"\\" + sanitized_name + L".lnk";

	IShellLinkW* psl = nullptr;
	HRESULT hr = CoCreateInstance(CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&psl);
	if (FAILED(hr)) {
		std::cerr << "[Shortcut] CoCreateInstance failed\n";
		return false;
	}

	psl->SetPath(exePath);
	psl->SetArguments(arguments.c_str());
	psl->SetWorkingDirectory(exe_dir.wstring().c_str());
	psl->SetDescription(L"CasioEmu Model Shortcut");

	// Set custom icon if provided
	if (!icon_path_str.empty()) {
		std::filesystem::path icon_abs = std::filesystem::absolute(icon_path_str);
		if (std::filesystem::exists(icon_abs)) {
			psl->SetIconLocation(icon_abs.wstring().c_str(), 0);
		}
	}

	IPersistFile* ppf = nullptr;
	hr = psl->QueryInterface(IID_IPersistFile, (void**)&ppf);
	if (SUCCEEDED(hr)) {
		hr = ppf->Save(lnkPath.c_str(), TRUE);
		ppf->Release();
	}
	psl->Release();

	if (FAILED(hr)) {
		std::cerr << "[Shortcut] Failed to save shortcut\n";
		return false;
	}
	return true;
}
#elif defined(__ANDROID__)
static bool CreateDesktopShortcut(const std::filesystem::path& model_path, const std::string& shortcut_name, const std::string& icon_path_str) {
	JNIEnv* env = nullptr;
	if (!GetJNIEnv(&env)) {
		std::cerr << "[Shortcut] Failed to get JNI environment\n";
		return false;
	}

	jobject activity = (jobject)SDL_AndroidGetActivity();
	if (!activity) {
		std::cerr << "[Shortcut] Failed to get Android activity\n";
		return false;
	}

	jclass gameClass = env->FindClass("com/tele/u8emulator/Game");
	if (!gameClass) {
		env->DeleteLocalRef(activity);
		std::cerr << "[Shortcut] Failed to find Game class\n";
		return false;
	}

	jmethodID method = env->GetStaticMethodID(gameClass, "createModelShortcut",
		"(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
	if (!method) {
		env->DeleteLocalRef(gameClass);
		env->DeleteLocalRef(activity);
		std::cerr << "[Shortcut] Failed to find createModelShortcut method\n";
		return false;
	}

	std::filesystem::path abs_model = std::filesystem::absolute(model_path);
	jstring jModelPath = env->NewStringUTF(abs_model.string().c_str());
	jstring jName = env->NewStringUTF(shortcut_name.c_str());
	jstring jIconPath = env->NewStringUTF(icon_path_str.c_str());

	env->CallStaticVoidMethod(gameClass, method, jModelPath, jName, jIconPath);

	env->DeleteLocalRef(jIconPath);
	env->DeleteLocalRef(jName);
	env->DeleteLocalRef(jModelPath);
	env->DeleteLocalRef(gameClass);
	env->DeleteLocalRef(activity);
	return true;
}
#elif defined(__linux__)
static bool CreateDesktopShortcut(const std::filesystem::path& model_path, const std::string& shortcut_name, const std::string& icon_path_str) {
	// Get the desktop directory
	std::filesystem::path desktop_dir;
	const char* xdg_desktop = std::getenv("XDG_DESKTOP_DIR");
	if (xdg_desktop) {
		desktop_dir = xdg_desktop;
	}
	else {
		const char* home = std::getenv("HOME");
		if (!home) {
			std::cerr << "[Shortcut] HOME environment variable not set\n";
			return false;
		}
		desktop_dir = std::filesystem::path(home) / "Desktop";
	}

	if (!std::filesystem::exists(desktop_dir)) {
		std::error_code ec;
		std::filesystem::create_directories(desktop_dir, ec);
		if (ec) {
			std::cerr << "[Shortcut] Failed to create Desktop directory: " << ec.message() << "\n";
			return false;
		}
	}

	// Get executable path
	std::filesystem::path exe_path = std::filesystem::canonical("/proc/self/exe");
	std::filesystem::path abs_model = std::filesystem::absolute(model_path);

	std::string sanitized = shortcut_name;
	for (auto& c : sanitized) {
		if (c == '/' || c == '\\')
			c = '_';
	}

	std::filesystem::path shortcut_file = desktop_dir / (sanitized + ".desktop");

	std::ofstream ofs(shortcut_file);
	if (!ofs) {
		std::cerr << "[Shortcut] Failed to create .desktop file\n";
		return false;
	}

	ofs << "[Desktop Entry]\n";
	ofs << "Type=Application\n";
	ofs << "Name=" << shortcut_name << "\n";
	ofs << "Exec=\"" << exe_path.string() << "\" \"" << abs_model.string() << "\"\n";
	ofs << "Path=" << exe_path.parent_path().string() << "\n";
	if (!icon_path_str.empty()) {
		std::filesystem::path icon_abs = std::filesystem::absolute(icon_path_str);
		if (std::filesystem::exists(icon_abs)) {
			ofs << "Icon=" << icon_abs.string() << "\n";
		}
	}
	ofs << "Terminal=false\n";
	ofs << "Categories=Game;Emulator;\n";
	ofs.close();

	// Make executable
	std::filesystem::permissions(shortcut_file,
		std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec,
		std::filesystem::perm_options::add);

	return true;
}
#elif defined(MACOS)
static bool CreateDesktopShortcut(const std::filesystem::path& model_path, const std::string& shortcut_name, const std::string& icon_path_str) {

	// Get Desktop path
	const char* home = std::getenv("HOME");
	if (!home) {
		std::cerr << "[Shortcut] HOME not found\n";
		return false;
	}

	std::filesystem::path desktop = std::filesystem::path(home) / "Desktop";

	// macOS has no /proc/self/exe; resolve the real executable path via
	// _NSGetExecutablePath instead.
	uint32_t size = 0;
	_NSGetExecutablePath(nullptr, &size);
	std::string buffer(size, '\0');
	_NSGetExecutablePath(buffer.data(), &size);
	std::filesystem::path real_exe = std::filesystem::canonical(buffer);

	std::filesystem::path abs_model = std::filesystem::absolute(model_path);

	std::string sanitized = shortcut_name;
	for (auto& c : sanitized)
		if (c == ' ' || c == '/')
			c = '_';

	// .command file (click là chạy terminal)
	std::filesystem::path file = desktop / (sanitized + ".command");

	std::ofstream ofs(file);
	if (!ofs) {
		std::cerr << "[Shortcut] Failed to create macOS shortcut\n";
		return false;
	}

	ofs << "#!/bin/bash\n";
	ofs << "cd \"" << real_exe.parent_path().string() << "\"\n";
	ofs << "open \"" << real_exe.string() << "\" --args \"" << abs_model.string() << "\"\n";

	ofs.close();

	// chmod +x
	std::filesystem::permissions(file,
		std::filesystem::perms::owner_exec |
		std::filesystem::perms::group_exec |
		std::filesystem::perms::others_exec,
		std::filesystem::perm_options::add);

	return true;
}
#elif defined(__IOS__)
static bool CreateDesktopShortcut(const std::filesystem::path& model_path, const std::string& shortcut_name, const std::string& icon_path_str) {
	// Home Screen Quick Action (long-press the app's own icon to see it)
	// via UIApplication.shortcutItems -- a fully native, synchronous,
	// offline call. See IOSNativeBridge.mm (presentCreateHomeScreenShortcut)
	// for the native side, CasioEmuAppDelegate.mm for how a tap is read
	// back out of iOS, and HandlePotentialShortcutLaunch() further down in
	// this file plus the unified check in casioemu.cpp's emulator loop for
	// how that then routes into a direct model launch.
	//
	// See CreateDesktopShortcutWebClip() below for the alternative that
	// produces a genuinely separate Home Screen icon instead.
	std::string modelId = model_path.filename().string();
	if (modelId.empty()) {
		std::cerr << "[Shortcut] Cannot create a shortcut for an unnamed model path: " << model_path << "\n";
		return false;
	}
	return presentCreateHomeScreenShortcut(modelId.c_str(), shortcut_name.c_str(), icon_path_str.c_str());
}

// A genuinely separate Home Screen icon (as opposed to the Quick Action
// above, which requires a long-press on the app's *existing* icon). iOS has
// no public API for a sideloaded app to place that icon itself -- a Web
// Clip Configuration Profile (.mobileconfig), installed once through
// Settings after this opens the native "Install Profile" flow, is the only
// supported mechanism. See IOSNativeBridge.mm
// (presentCreateHomeScreenWebClip) for the native side; it targets
// casioemu://launch?model=<id>, exactly what ShortcutLaunch.h already knows
// how to decode, so nothing on the launch-handling side needed to change.
static bool CreateDesktopShortcutWebClip(const std::filesystem::path& model_path, const std::string& shortcut_name) {
	std::string modelId = model_path.filename().string();
	if (modelId.empty()) {
		std::cerr << "[Shortcut] Cannot create a shortcut for an unnamed model path: " << model_path << "\n";
		return false;
	}
	return presentCreateHomeScreenWebClip(modelId.c_str(), shortcut_name.c_str());
}
#endif

namespace casioemu {
	class StartupUi {
	public:
		std::map<std::array<char, 8>, std::string> RomNames;
		struct Model {
		public:
			std::filesystem::path path;
			std::string name;
			std::string version;
			std::string type;
			std::string id;
			std::string checksum;
			std::string checksum2;
			std::string sum_good;
			bool realhw;
			bool show_sum = true;
		};
		std::vector<Model> models;
		std::filesystem::path selected_path{};
		std::shared_ptr<ModelResourceStore> selected_resources;
		char online_api[512] = "";
		bool show_online_popup = false;
		OnlineAuthRequest online_auth{};
		std::unique_ptr<OnlineLoopbackServer> online_loopback;
		std::string online_access_token;
		bool online_authorization_pending = false;
		Uint64 online_authorization_deadline = 0;
		Uint64 online_browser_open_at = 0;
		std::string online_browser_uri;
		std::string online_approval_grant;
		std::string online_status;
		std::vector<OnlineModelEntry> online_models;
		int selected_online_model = -1;
		char online_search_txt[200]{};
		char online_filter[32] = "##";
		bool online_hide_emu = false;
		bool close_online_popup_requested = false;
		enum class OnlineOperation { Idle, StartLogin, LoadModels, PollAuthorization, Logout, DownloadModel };
		struct OnlineTaskResult {
			OnlineOperation operation = OnlineOperation::Idle;
			OnlineAuthRequest auth{};
			std::string access_token;
			std::vector<OnlineModelEntry> models;
			std::vector<uint8_t> archive;
			std::string model_id;
			std::string error;
			bool authentication_error = false;
		};
		OnlineOperation online_operation = OnlineOperation::Idle;
		std::future<OnlineTaskResult> online_task;
		UpdateChecker update_checker;
		UpdateInfo update_info;
		bool show_update = false;
		bool update_result_consumed = false;
		StartupUi() {
			update_checker.Start();
			std::ifstream api_settings{"online_api.cfg"};
			if (api_settings) {
				std::string value;
				std::getline(api_settings, value);
				if (!value.empty()) std::snprintf(online_api, sizeof(online_api), "%s", value.c_str());
			}
			// OnlineModelClient's constructor throws when the API address is
			// empty, and online_api starts empty unless online_api.cfg exists
			// (it doesn't on a fresh install). Don't construct it at all in
			// that case — there's no online API configured, so there's no
			// token to load either.
			if (online_api[0] != '\0') {
				try {
					OnlineModelClient client{online_api};
					online_access_token = LoadOnlineToken(client.ApiBase());
				}
				catch (...) {
					online_access_token.clear();
				}
			}
			else {
				online_access_token.clear();
			}
			std::ifstream ifs2{"roms.db", std::ifstream::binary};
			if (ifs2) {
				try {
					Binary::Read(ifs2, RomNames);
				}
				catch (const std::exception& e) {
					std::cerr << "[StartupUI][Warn] Failed to read \"roms.db\": " << e.what() << ". Names may be inaccurate!\n";
				}
			}
			else {
				printf("[StartupUI][Warn] \"roms.db\" not found. Names may be inaccurate!\n");
			}
			Reload();
		}
		void Reload() {
			loading = true;
			{
				std::error_code ec;
				std::filesystem::create_directory("models", ec);
				// Non-fatal if this fails — the directory_iterator inside the
				// scan thread below has its own try/catch and will just find
				// nothing to enumerate.
			}
			std::thread thd([&]() {
				models.clear();
				try {
					for (auto& dir : std::filesystem::directory_iterator("models")) {
						if (dir.path().filename() == ".online") continue;
						if (dir.is_directory()) {
							try {
								printf("[StartupUI][Info] Checking %s\n", dir.path().string().c_str());
								std::error_code ec;
								std::string load_error;
								ModelInfo mi{};
								if (!LoadModelInfoFromFolder(dir.path(), mi, nullptr, &load_error)) {
									printf("[StartupUI][Info] Unable to load model configuration for %s: %s\n", dir.path().string().c_str(), load_error.c_str());
									continue;
								}
								Model mod{};
								mod.path = dir;
								mod.name = mi.model_name;
								mod.realhw = mi.real_hardware;
								mod.type = HardwareStartupFilter(mi.hardware_id);
								{
									std::filesystem::path romPath = dir.path() / mi.rom_path;
									if (mi.rom_path.empty() || !std::filesystem::exists(romPath) || !std::filesystem::is_regular_file(romPath, ec))
										continue;
									std::ifstream ifs2(romPath, std::ios::in | std::ios::binary);
									if (!ifs2)
										continue;
									std::vector<byte> rom{std::istreambuf_iterator<char>{ifs2.rdbuf()}, std::istreambuf_iterator<char>{}};
									ifs2.close();
									std::vector<byte> flash{};

									if (!mi.flash_path.empty()) {
										std::filesystem::path flashPath = dir.path() / mi.flash_path;
										if (std::filesystem::exists(flashPath) && std::filesystem::is_regular_file(flashPath, ec)) {
											std::ifstream ifs3(flashPath, std::ios::in | std::ios::binary);
											if (ifs3)
												flash = {std::istreambuf_iterator<char>{ifs3.rdbuf()}, std::istreambuf_iterator<char>{}};
										}
									}
									else if (mi.hardware_id == HW_FX_5800P && rom.size() > 0x20000) {
										flash.assign(rom.begin() + 0x20000, rom.end());
										rom.resize(0x20000);
									}
									auto ri = rom_info(rom, flash, mi.real_hardware);
									if (ri.type != 0) {
										switch (ri.type) {
										case RomInfo::ES:
											mod.type = "ES";
											break;
										case RomInfo::ESP:
											mod.type = "ESP";
											break;
										case RomInfo::ESP2nd:
											mod.type = "ESP2nd";
											break;
										case RomInfo::CWX:
											mod.type = "CWX";
											break;
										case RomInfo::CWII:
											mod.type = "CWII";
											break;
										case RomInfo::Fx5800p:
											mod.type = "Fx5800p";
											break;
										default:
											mod.type = "???";
											break;
										}
									}
									if (ri.ok) {
										mod.version = ri.ver;
										std::array<char, 8> key{};
										memcpy(key.data(), mod.version.data(), 6);
										auto iter = RomNames.find(key);
										if (iter != RomNames.end())
											mod.name = iter->second;
										mod.checksum = tohex(ri.real_sum, 4);
										mod.checksum2 = tohex(ri.desired_sum, 4);
										mod.sum_good = ri.real_sum == ri.desired_sum ? "OK" : "NG";
										// Safely form version key and id
										std::array<char, 8> key2{};
										std::memset(key2.data(), 0, key2.size());
										std::memcpy(key2.data(), mod.version.data(), std::min<std::size_t>(6, mod.version.size()));
										mod.id = tohex(*(unsigned long long*)ri.cid, 8);
										if (ri.type == RomInfo::ES) {
											auto a = get_pd(mi.pd_value);
											mod.version += std::string(" (P") + a + ")";
										}
									}
									else {
										mod.show_sum = false;
									}
									printf("[StartupUI][Debug] Model Summary\n"
										   "[StartupUI][Debug] Name: %s\n"
										   "[StartupUI][Debug] Type: %s\n",
										mod.name.c_str(), mod.type.c_str());
								}
								models.push_back(mod);
							}
							catch (...) {
								std::cerr << "[StartupUI][Error] Failed to load model from " << dir.path().string() << std::endl;
								continue;
							}
						}
					}
				}
				catch (const std::exception& e) {
					std::cerr << "[StartupUI][Error] Failed to enumerate \"models\" directory: " << e.what() << std::endl;
				}
				catch (...) {
					std::cerr << "[StartupUI][Error] Failed to enumerate \"models\" directory (unknown exception)" << std::endl;
				}
				loading = false;
			});
			thd.detach();
		}
		std::vector<std::string> recently_used{};
		char search_txt[200]{};
		const char* current_filter = "##";
		bool not_show_emu = false;
		bool loading = false;
		bool show_shortcut_popup = false;
		std::filesystem::path shortcut_model_path{};
		char shortcut_name[260]{};

		inline std::string generate_random_string(size_t length) {
			return util::Random::random_string(length);
		}
		inline std::string create_unique_directory(const std::string& base_name) {
			std::string sanitized_name = sanitize_path(base_name);
			std::string dir_name = sanitized_name;
			while (std::filesystem::exists("./models/" + dir_name)) {
				dir_name = sanitized_name + "." + generate_random_string(6); // TODO: WTF is this dot for? Just add random string directly
			}
			return dir_name;
		}

		void SaveOnlineApiAddress() {
			std::ofstream settings{"online_api.cfg", std::ios::trunc};
			if (settings) settings << online_api;
		}

		bool OnlineBusy() const {
			return online_operation != OnlineOperation::Idle;
		}

		void BeginLoadOnlineModels() {
			if (OnlineBusy() || online_access_token.empty()) return;
			const std::string api = online_api;
			const std::string token = online_access_token;
			online_operation = OnlineOperation::LoadModels;
			online_status = "StartupUI.OnlineLoading"_lc;
			online_task = std::async(std::launch::async, [api, token] {
				OnlineTaskResult result;
				result.operation = OnlineOperation::LoadModels;
				try { result.models = OnlineModelClient{api}.ListModels(token); }
				catch (const OnlineAuthenticationError& error) { result.authentication_error = true; result.error = error.what(); }
				catch (const std::exception& error) { result.error = error.what(); }
				return result;
			});
		}

		void ClearOnlineSessionState() {
			if (online_loopback) {
				online_loopback->Stop();
				online_loopback.reset();
			}
			online_access_token.clear();
			online_authorization_pending = false;
			online_authorization_deadline = 0;
			online_browser_open_at = 0;
			online_browser_uri.clear();
			online_approval_grant.clear();
			online_auth = {};
			online_models.clear();
			selected_online_model = -1;
		}

		void InvalidateOnlineLogin() {
			ClearOnlineSessionState();
			if (online_api[0] != '\0') {
				try { ClearOnlineToken(OnlineModelClient{online_api}.ApiBase()); }
				catch (...) {}
			}
			online_status = "StartupUI.OnlineLoginExpired"_lc;
		}

		void BeginLogoutOnline() {
			if (OnlineBusy()) return;
			const std::string api = online_api;
			const std::string token = online_access_token;
			online_operation = OnlineOperation::Logout;
			online_status = "StartupUI.OnlineLoggingOut"_lc;
			online_task = std::async(std::launch::async, [api, token] {
				OnlineTaskResult result;
				result.operation = OnlineOperation::Logout;
				try { if (!token.empty()) OnlineModelClient{api}.RevokeDevice(token); }
				catch (...) {}
				return result;
			});
		}

		void BeginOnlineLogin() {
			if (OnlineBusy()) return;
#ifdef __ANDROID__
			ClearOnlineAuthorizationCallback();
#endif
			SaveOnlineApiAddress();
			if (online_api[0] == '\0') {
				online_status = "StartupUI.OnlineApiEmpty"_lc;
				return;
			}
			OnlineModelClient client{online_api};
			ClearOnlineToken(client.ApiBase());
			ClearOnlineSessionState();
#ifdef __ANDROID__
			const std::string redirect_uri = "u8emu://online-auth";
#else
			auto loopback = std::make_unique<OnlineLoopbackServer>();
			const std::string redirect_uri = loopback->RedirectUri();
			online_loopback = std::move(loopback);
#endif
			const std::string api = online_api;
			online_operation = OnlineOperation::StartLogin;
			online_status = "StartupUI.OnlineStartingLogin"_lc;
			online_task = std::async(std::launch::async, [api, redirect_uri] {
				OnlineTaskResult result;
				result.operation = OnlineOperation::StartLogin;
				try { result.auth = OnlineModelClient{api}.StartAuthorization(redirect_uri); }
				catch (const std::exception& error) { result.error = error.what(); }
				return result;
			});
		}

		void BeginCompleteOnlineLogin() {
			if (OnlineBusy() || !online_authorization_pending) return;
			const std::string api = online_api;
			const std::string approval_grant = online_approval_grant;
			online_operation = OnlineOperation::PollAuthorization;
			online_status = "StartupUI.OnlineCompletingLogin"_lc;
			online_task = std::async(std::launch::async, [api, approval_grant] {
				OnlineTaskResult result;
				result.operation = OnlineOperation::PollAuthorization;
				try { OnlineModelClient{api}.PollAuthorization(approval_grant, result.access_token); }
				catch (const std::exception& error) { result.error = error.what(); }
				return result;
			});
		}

#ifdef __ANDROID__
		void ClearOnlineAuthorizationCallback() {
			auto* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
			jobject activity = static_cast<jobject>(SDL_AndroidGetActivity());
			if (!env || !activity) return;
			jclass activity_class = env->GetObjectClass(activity);
			jmethodID method = activity_class
				? env->GetMethodID(activity_class, "clearOnlineAuthorizationCallback", "()V")
				: nullptr;
			if (method) env->CallVoidMethod(activity, method);
			if (env->ExceptionCheck()) env->ExceptionClear();
			if (activity_class) env->DeleteLocalRef(activity_class);
			env->DeleteLocalRef(activity);
		}

		bool OpenOnlineAuthorization(const std::string& uri) {
			auto* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
			jobject activity = static_cast<jobject>(SDL_AndroidGetActivity());
			if (!env || !activity) return false;
			jclass activity_class = env->GetObjectClass(activity);
			jmethodID method = activity_class
				? env->GetMethodID(activity_class, "openOnlineAuthorization", "(Ljava/lang/String;)Z")
				: nullptr;
			jstring value = env->NewStringUTF(uri.c_str());
			const bool opened = method && value && env->CallBooleanMethod(activity, method, value) == JNI_TRUE;
			if (env->ExceptionCheck()) env->ExceptionClear();
			if (value) env->DeleteLocalRef(value);
			if (activity_class) env->DeleteLocalRef(activity_class);
			env->DeleteLocalRef(activity);
			return opened;
		}

		std::optional<std::string> ConsumeOnlineAuthorizationCallback() {
			auto* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
			jobject activity = static_cast<jobject>(SDL_AndroidGetActivity());
			if (!env || !activity) return std::nullopt;
			jclass activity_class = env->GetObjectClass(activity);
			jmethodID method = activity_class
				? env->GetMethodID(activity_class, "consumeOnlineAuthorizationCallback", "()Ljava/lang/String;")
				: nullptr;
			jstring grant = method ? static_cast<jstring>(env->CallObjectMethod(activity, method)) : nullptr;
			std::optional<std::string> result;
			if (grant) {
				const char* chars = env->GetStringUTFChars(grant, nullptr);
				if (chars) { result = chars; env->ReleaseStringUTFChars(grant, chars); }
				env->DeleteLocalRef(grant);
			}
			if (env->ExceptionCheck()) env->ExceptionClear();
			if (activity_class) env->DeleteLocalRef(activity_class);
			env->DeleteLocalRef(activity);
			return result;
		}
#endif

		void PollOnlineTask() {
			if (!OnlineBusy() || !online_task.valid()
				|| online_task.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
			OnlineTaskResult result = online_task.get();
			online_operation = OnlineOperation::Idle;
			if (result.authentication_error) {
				InvalidateOnlineLogin();
				return;
			}
			if (!result.error.empty()) {
				if ((result.operation == OnlineOperation::StartLogin || result.operation == OnlineOperation::PollAuthorization)
					&& online_loopback) {
					online_loopback->Stop();
					online_loopback.reset();
				}
				if (result.operation == OnlineOperation::PollAuthorization) {
					online_authorization_pending = false;
				}
				online_status = result.error;
				return;
			}
			switch (result.operation) {
			case OnlineOperation::StartLogin:
				online_auth = std::move(result.auth);
				online_authorization_pending = true;
				online_authorization_deadline = SDL_GetTicks64() + 600000;
				online_status = "StartupUI.OnlineBrowserOpened"_lc;
				online_browser_uri = online_auth.verification_uri;
				online_browser_open_at = SDL_GetTicks64() + 250;
				break;
			case OnlineOperation::LoadModels:
				online_models = std::move(result.models);
				selected_online_model = online_models.empty() ? -1 : 0;
				online_status = std::to_string(online_models.size()) + " " + std::string("StartupUI.OnlineModelsLoaded"_lc);
				break;
			case OnlineOperation::PollAuthorization:
				online_access_token = std::move(result.access_token);
				online_authorization_pending = false;
				online_authorization_deadline = 0;
				if (online_loopback) { online_loopback->Stop(); online_loopback.reset(); }
				if (online_api[0] != '\0') {
					try { SaveOnlineToken(OnlineModelClient{online_api}.ApiBase(), online_access_token); }
					catch (...) {}
				}
				online_status = OnlineTokenPersistenceAvailable()
					? std::string("StartupUI.OnlineLoginSuccess"_lc)
					: std::string("StartupUI.OnlineLoginSessionOnly"_lc);
				BeginLoadOnlineModels();
				break;
			case OnlineOperation::Logout:
				if (online_api[0] != '\0') {
					try { ClearOnlineToken(OnlineModelClient{online_api}.ApiBase()); }
					catch (...) {}
				}
				ClearOnlineSessionState();
				online_status = "StartupUI.OnlineLoggedOut"_lc;
				break;
			case OnlineOperation::DownloadModel:
				try {
					selected_resources = LoadOnlineModelPackage(result.archive, result.model_id);
					selected_path = "memory-online-" + result.model_id;
					close_online_popup_requested = true;
				}
				catch (const std::exception& error) { online_status = error.what(); }
				break;
			default:
				break;
			}
		}

		void BeginDownloadOnlineModel() {
			if (OnlineBusy()) return;
			if (selected_online_model < 0 || selected_online_model >= static_cast<int>(online_models.size())
				|| !OnlineModelVisible(online_models[selected_online_model])) {
				online_status = "Select an online model first.";
				return;
			}
			const std::string api = online_api;
			const std::string token = online_access_token;
			const std::string model_id = online_models[selected_online_model].id;
			online_operation = OnlineOperation::DownloadModel;
			online_status = "StartupUI.OnlineDownloading"_lc;
			online_task = std::async(std::launch::async, [api, token, model_id] {
				OnlineTaskResult result;
				result.operation = OnlineOperation::DownloadModel;
				result.model_id = model_id;
				try { result.archive = OnlineModelClient{api}.DownloadModel(token, model_id); }
				catch (const OnlineAuthenticationError& error) { result.authentication_error = true; result.error = error.what(); }
				catch (const std::exception& error) { result.error = error.what(); }
				return result;
			});
		}

		bool OnlineModelVisible(const OnlineModelEntry& item) const {
			const bool matches_filter = std::strcmp(online_filter, "##") == 0 || item.model_type == online_filter;
			const bool matches_search = stristr(item.name.c_str(), online_search_txt) != nullptr || stristr(item.id.c_str(), online_search_txt) != nullptr;
			const bool matches_rom_kind = !online_hide_emu || item.real_hardware;
			return matches_filter && matches_search && matches_rom_kind;
		}

		void RenderOnlineModels() {
			if (show_online_popup) {
				ImGui::OpenPopup("StartupUI.OnlineModels"_lc);
				show_online_popup = false;
				BeginLoadOnlineModels();
			}
			PollOnlineTask();
			const Uint64 online_now = SDL_GetTicks64();
			if (!online_browser_uri.empty() && online_now >= online_browser_open_at) {
				const std::string uri = std::move(online_browser_uri);
				online_browser_uri.clear();
				online_browser_open_at = 0;
#ifdef __ANDROID__
				if (!OpenOnlineAuthorization(uri)) online_status = "Failed to open browser authorization.";
#else
				if (SDL_OpenURL(uri.c_str()) != 0)
					online_status = std::string("SDL_OpenURL failed: ") + SDL_GetError();
#endif
			}
			if (online_authorization_pending && online_authorization_deadline
				&& online_now >= online_authorization_deadline) {
				online_authorization_pending = false;
				if (online_loopback) { online_loopback->Stop(); online_loopback.reset(); }
				online_status = "StartupUI.OnlineAuthorizationExpired"_lc;
			}
			const ImVec2 viewport_size = ImGui::GetMainViewport()->WorkSize;
#ifdef CASIOEMU_MOBILE
			const ImVec2 online_popup_size(viewport_size.x * 0.96f, viewport_size.y * 0.90f);
#else
			const ImVec2 online_popup_size(
				(std::min)(1180.0f, viewport_size.x * 0.90f),
				(std::min)(820.0f, viewport_size.y * 0.88f));
#endif
			ImGui::SetNextWindowSize(online_popup_size, ImGuiCond_Appearing);
			ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg));
			if (!ImGui::BeginPopupModal("StartupUI.OnlineModels"_lc, nullptr,
				ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
				ImGui::PopStyleColor();
				return;
			}
			if (close_online_popup_requested) {
				close_online_popup_requested = false;
				ImGui::CloseCurrentPopup();
			}

			if (online_authorization_pending && !OnlineBusy() && online_loopback && online_loopback->Completed()) {
				online_approval_grant = online_loopback->ApprovalGrant();
				BeginCompleteOnlineLogin();
			}
#ifdef __ANDROID__
			if (online_authorization_pending && !OnlineBusy()) {
				if (auto grant = ConsumeOnlineAuthorizationCallback()) {
					online_approval_grant = std::move(*grant);
					BeginCompleteOnlineLogin();
				}
			}
#endif
			if (online_authorization_pending && online_loopback) {
				const auto loopback_error = online_loopback->Error();
				if (!loopback_error.empty()) online_status = loopback_error;
			}

			ImGui::TextUnformatted("StartupUI.OnlineApiAddress"_lc);
			ImGui::SetNextItemWidth(-1);
			const bool api_address_disabled = !online_access_token.empty() || online_authorization_pending || OnlineBusy();
			if (api_address_disabled) ImGui::BeginDisabled();
			if (ImGui::InputText("##OnlineApiAddress", online_api, sizeof(online_api))) {
				ClearOnlineSessionState();
				SaveOnlineApiAddress();
			}
			if (api_address_disabled) ImGui::EndDisabled();

			const bool network_controls_disabled = OnlineBusy();
			if (network_controls_disabled) ImGui::BeginDisabled();
			if (online_access_token.empty() && !online_authorization_pending && ImGui::Button("StartupUI.OnlineLogin"_lc)) {
				try { BeginOnlineLogin(); }
				catch (const std::exception& e) { online_status = e.what(); }
			}
			if (online_authorization_pending) {
				if (ImGui::Button("StartupUI.OnlineRelogin"_lc)) {
					try { BeginOnlineLogin(); }
					catch (const std::exception& e) { online_status = e.what(); }
				}
			}
			if (!online_access_token.empty() && ImGui::Button("Button.Refresh"_lc)) {
				BeginLoadOnlineModels();
			}
			if (!online_access_token.empty()) {
				ImGui::SameLine();
				if (ImGui::Button("StartupUI.OnlineLogout"_lc)) BeginLogoutOnline();
			}
			if (network_controls_disabled) ImGui::EndDisabled();

			if (!online_status.empty()) {
				if (OnlineBusy()) {
					static constexpr char spinner[] = "|/-\\";
					const int frame = static_cast<int>(ImGui::GetTime() * 8.0) & 3;
					ImGui::Text("%c", spinner[frame]);
					ImGui::SameLine();
				}
				ImGui::TextWrapped("%s", online_status.c_str());
			}
			ImGui::Separator();

			ImGui::SetNextItemWidth(220.0f);
			ImGui::InputText("StartupUI.SearchBoxHeader"_lc, online_search_txt, 200);
			ImGui::SameLine();
			std::vector<std::string> online_types{"##"};
			for (const auto& item : online_models) {
				if (std::find(online_types.begin(), online_types.end(), item.model_type) == online_types.end())
					online_types.push_back(item.model_type);
			}
			std::sort(online_types.begin() + 1, online_types.end());
			ImGui::SetNextItemWidth(110.0f);
			if (ImGui::BeginCombo("##OnlineTypeFilter", online_filter)) {
				for (const auto& type : online_types) {
					const bool is_selected = std::strcmp(online_filter, type.c_str()) == 0;
					if (ImGui::Selectable(type.c_str(), is_selected)) {
						std::snprintf(online_filter, sizeof(online_filter), "%s", type.c_str());
					}
					if (is_selected) ImGui::SetItemDefaultFocus();
				}
				ImGui::EndCombo();
			}
			ImGui::SameLine();
			ImGui::Checkbox("StartupUI.DontShowEmuRom"_lc, &online_hide_emu);

			const float list_height = (std::max)(180.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2.0f);
			if (ImGui::BeginChild("OnlineModelList", ImVec2(0, list_height), true)) {
				for (int index = 0; index < static_cast<int>(online_models.size()); ++index) {
					const auto& item = online_models[index];
					if (!OnlineModelVisible(item)) continue;
					ImGui::PushID(index);
					const std::string label = item.name + "  [" + item.id + "]  " + item.model_type;
					if (ImGui::Selectable(label.c_str(), selected_online_model == index)) selected_online_model = index;
					ImGui::PopID();
				}
			}
			ImGui::EndChild();

			const bool launch_controls_disabled = OnlineBusy();
			if (launch_controls_disabled) ImGui::BeginDisabled();
			if (ImGui::Button("StartupUI.OnlineLaunch"_lc)) BeginDownloadOnlineModel();
			ImGui::SameLine();
			if (ImGui::Button("Button.Negative"_lc)) ImGui::CloseCurrentPopup();
			if (launch_controls_disabled) ImGui::EndDisabled();
			ImGui::EndPopup();
			ImGui::PopStyleColor();
		}

		void Render() {
			if (update_checker.Ready() && !update_result_consumed) {
				update_info = update_checker.TakeResult();
				update_result_consumed = true;
				show_update = !update_info.tag.empty();
			}
			if (show_update && std::filesystem::exists("locale.txt")) {
				const ImVec2 work_size = ImGui::GetMainViewport()->WorkSize;
#ifdef CASIOEMU_MOBILE
				const ImVec2 update_popup_size(work_size.x * 0.96f, work_size.y * 0.90f);
#else
				const ImVec2 update_popup_size(
					(std::min)(1180.0f, work_size.x * 0.90f),
					(std::min)(820.0f, work_size.y * 0.88f));
#endif
				ImGui::SetNextWindowSize(update_popup_size, ImGuiCond_Appearing);
				ImGui::OpenPopup("StartupUI.UpdateAvailableTitle"_lc);
				if (ImGui::BeginPopupModal("StartupUI.UpdateAvailableTitle"_lc, &show_update)) {
					ImGui::PushTextWrapPos(0.0f);
					ImGui::TextWrapped("%s %s", "StartupUI.UpdateAvailableMessage"_lc, update_info.tag.c_str());
					if (!update_info.title.empty() && update_info.title != update_info.tag) ImGui::TextWrapped("%s", update_info.title.c_str());
					ImGui::PopTextWrapPos();
					const char* open_label = "StartupUI.OpenReleasePage"_lc;
					const char* later_label = "StartupUI.UpdateLater"_lc;
					const char* dismiss_label = "StartupUI.UpdateDismissToday"_lc;
					const ImGuiStyle& style = ImGui::GetStyle();
					const float open_width = ImGui::CalcTextSize(open_label).x + style.FramePadding.x * 2.0f;
					const float later_width = ImGui::CalcTextSize(later_label).x + style.FramePadding.x * 2.0f;
					const float dismiss_width = ImGui::CalcTextSize(dismiss_label).x + style.FramePadding.x * 2.0f;
					const float available_width = ImGui::GetContentRegionAvail().x;
					const bool first_row_fits = open_width + style.ItemSpacing.x + later_width <= available_width;
					const bool all_buttons_fit = open_width + style.ItemSpacing.x + later_width + style.ItemSpacing.x + dismiss_width <= available_width;
					const int button_rows = all_buttons_fit ? 1 : (first_row_fits ? 2 : 3);
					const float footer_height = button_rows * ImGui::GetFrameHeight() + button_rows * style.ItemSpacing.y;
					if (!update_info.notes.empty()) {
						ImGui::SeparatorText("StartupUI.ReleaseNotes"_lc);
						if (ImGui::BeginChild("UpdateReleaseNotes", ImVec2(0.0f, -footer_height), ImGuiChildFlags_Border)) {
							ImGui::PushTextWrapPos(0.0f);
							ImGui::TextWrapped("%s", update_info.notes.c_str());
							ImGui::PopTextWrapPos();
						}
						ImGui::EndChild();
					}
					if (ImGui::Button(open_label)) { SDL_OpenURL(update_info.url.c_str()); show_update = false; }
					if (first_row_fits) ImGui::SameLine();
					if (ImGui::Button(later_label)) show_update = false;
					if (all_buttons_fit) ImGui::SameLine();
					if (ImGui::Button(dismiss_label)) {
						update_checker.DismissForToday(update_info.tag);
						show_update = false;
					}
					ImGui::EndPopup();
				}
			}
			auto& io = ImGui::GetIO();

#if defined(__ANDROID__) || defined(__IOS__)
			ThemeManager::Instance().UpdateUIScale();
			auto& tm = ThemeManager::Instance();
			float scaledWidth = tm.windowWidth;
			float scaledHeight = tm.windowHeight;
			float fontScale = tm.fontScale;
			float padding = tm.padding;
			float buttonHeight = tm.buttonHeight * 1.15f; // Slightly taller, easier to tap precisely

			float contentWidth = scaledWidth * 0.95f;
			float searchBarWidth = contentWidth * 0.45f;
			float filterWidth = contentWidth * 0.25f;
			float tableHeight = scaledHeight * 0.38f; // A bit more room so rows aren't cramped
			// Three buttons (Import.../Refresh/Online Models) render on one row via
			// SameLine(), so their combined width — 3*buttonWidth plus the two gaps
			// between them — must fit inside contentWidth. A flat 0.45x multiplier
			// (3 * 0.45 = 1.35x) always overflowed off-screen regardless of fontScale.
			float buttonRowGap = padding * 4.0f; // matches the SameLine() spacing below
			float buttonWidth = (contentWidth - buttonRowGap * 2.0f) / 3.0f;
#else
			float scaledWidth = io.DisplaySize.x;
			float scaledHeight = io.DisplaySize.y;
			float fontScale = 1.0f;
			float padding = 8.0f;
			float buttonHeight = 40.0f;
			float contentWidth = scaledWidth;
			float searchBarWidth = 200.0f;
			float filterWidth = 80.0f;
			float tableHeight = 300.0f;
			float buttonWidth = 200.0f;
#endif
			ImGui::Begin("StartupUI.Title"_lc);
#if defined(__ANDROID__) || defined(__IOS__)
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padding, padding));
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(padding * 1.5f, padding));
			ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, ImVec2(padding, padding * 0.5f));
#endif

			static char password[256] = "";
			static bool show_password_input = false;
			static std::filesystem::path current_file;
			static RomPackage current_rp;
			static bool password_error = false;

			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padding, buttonHeight * 0.25f));
			if (ImGui::Button("StartupUI.ImportRomPackage"_lc, ImVec2(buttonWidth, 0))) {
				SystemDialogs::OpenFileDialog([&](std::filesystem::path f) {
					try {
						std::ifstream ifs{f, std::ios::binary};
						if (!ifs) {
							throw std::runtime_error("Cannot open selected file.");
						}
						RomPackage rp{};
						Binary::Read(ifs, rp);
						if (rp.IsEncrypted) {
							show_password_input = true;
							current_file = f;
							current_rp = std::move(rp);
							password_error = false;
							std::fill((volatile char*)password, (volatile char*)password + 256, 0);
						}
						else {
							std::string filename = f.stem().string();
							std::string unique_dirname = create_unique_directory(filename);
							std::filesystem::path extract_path = "./models/" + unique_dirname;
							rp.ExtractTo(extract_path);
							Reload();
						}
					}
					catch (const std::exception& e) {
						std::cerr << "Failed to import package: " << e.what() << std::endl;
						SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Import Error", "The selected file is not a valid or supported ROM package.", nullptr);
					}
				});
			}
			ImGui::SameLine();
			if (ImGui::Button("Button.Refresh"_lc, ImVec2(buttonWidth, 0))) Reload();
			ImGui::SameLine(0.0f, padding * 4.0f);
			if (ImGui::Button("StartupUI.OnlineModels"_lc, ImVec2(buttonWidth, 0))) show_online_popup = true;
			ImGui::PopStyleVar();
			RenderOnlineModels();
			if (show_password_input) {
				ImGui::OpenPopup("StartupUI.EnterPassword"_lc);
			}

#if defined(__ANDROID__) || defined(__IOS__)
			ImGui::SetNextWindowSize(ImVec2(contentWidth * 0.8f, 0));
#endif

			if (ImGui::BeginPopupModal("StartupUI.EnterPassword"_lc, NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
				ImGui::TextUnformatted("StartupUI.PasswordPopupHint"_lc);

#if defined(__ANDROID__) || defined(__IOS__)
				float inputWidth = ImGui::GetContentRegionAvail().x - padding * 2;
				ImGui::PushItemWidth(inputWidth);
#endif

				ImGui::InputText("##password", password, IM_ARRAYSIZE(password), ImGuiInputTextFlags_Password);

#if defined(__ANDROID__) || defined(__IOS__)
				ImGui::PopItemWidth();
#endif

				if (password_error) {
					ImGui::TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "Password incorrect. Please try again.");
				}

#if defined(__ANDROID__) || defined(__IOS__)
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padding, buttonHeight * 0.25f));
#endif
				if (ImGui::Button("Button.Positive"_lc)) {
					try {
						if (password[0] == '\0') {
							password_error = true;
						}
						else {
							current_rp.Decrypt(password);
							std::string filename = current_file.stem().string();
							std::string unique_dirname = create_unique_directory(filename);
							std::filesystem::path extract_path = "./models/" + unique_dirname;
							current_rp.ExtractTo(extract_path);
							Reload();
							show_password_input = false;
							password_error = false;
							ImGui::CloseCurrentPopup();
						}
					}
					catch (const std::exception& e) {
						SDL_Log("Decryption failed: %s", e.what());
						password_error = true;
					}
				}
				ImGui::SameLine();
				if (ImGui::Button("Button.Negative"_lc)) {
					show_password_input = false;
					password_error = false;
					ImGui::CloseCurrentPopup();
				}

#if defined(__ANDROID__) || defined(__IOS__)
				ImGui::PopStyleVar();
#endif

				ImGui::EndPopup();
			}

			if (loading) {
#if defined(__ANDROID__) || defined(__IOS__)
				ImGui::PopStyleVar(3);
#endif
				ImGui::End();
				return;
			}

			ImGui::TextUnformatted("StartupUI.ChooseModelHint"_lc);
			ImGui::Separator();
			ImGui::Spacing();
			{
				ImVec4 accent = ImGui::GetStyle().Colors[ImGuiCol_ButtonHovered];
				ImGui::TextColored(accent, "%s", "StartupUI.RecentlyUsed"_lc);
			}

			if (ImGui::BeginTable("Recently", 4, pretty_table | ImGuiTableFlags_ScrollY, ImVec2(0, tableHeight))) {
				RenderHeaders(fontScale);
				auto i = 114;
				auto ru = recently_used;
				for (auto& s : ru) {
					auto iter = std::find_if(models.begin(), models.end(), [&](const Model& x) {
						return x.path == s;
					});
					if (iter != models.end()) {
						auto& model = *iter;
						RenderModel(model, i);
					}
				}
				ImGui::EndTable();
			}
			ImGui::Spacing();

			if (ImGui::CollapsingHeader("StartupUI.AllModel"_lc)) {
				ImGui::SetNextItemWidth(searchBarWidth);
				ImGui::InputText("StartupUI.SearchBoxHeader"_lc, search_txt, 200);
				ImGui::SameLine();

				std::vector<const char*> items = {"##", "ES", "ESP", "ESP2nd"};
				for (const auto& descriptor : HARDWARE_DESCRIPTORS) {
					if (descriptor.hardware_id != HW_ES_PLUS)
						items.push_back(descriptor.startup_filter);
				}
				ImGui::SetNextItemWidth(filterWidth);
				if (ImGui::BeginCombo("##cb", current_filter)) {
					for (size_t n = 0; n < items.size(); n++) {
						bool is_selected = (current_filter == items[n]);
						if (ImGui::Selectable(items[n], is_selected))
							current_filter = items[n];
						if (is_selected)
							ImGui::SetItemDefaultFocus();
					}
					ImGui::EndCombo();
				}

				ImGui::SameLine();
				ImGui::Checkbox("StartupUI.DontShowEmuRom"_lc, &not_show_emu);

				if (ImGui::BeginTable("All", 4, pretty_table | ImGuiTableFlags_ScrollY, ImVec2(0, tableHeight))) {
					RenderHeaders(fontScale);
					auto i = 114;
					for (auto& model : models) {
						bool matches_filter = (strcmp(current_filter, "##") == 0) || (current_filter == model.type);
						bool matches_search = (stristr(model.name.c_str(), search_txt) != nullptr || stristr(model.version.c_str(), search_txt) != nullptr);
						if (matches_filter && matches_search && (not_show_emu ? model.realhw : 1)) {
							RenderModel(model, i);
						}
					}
					ImGui::EndTable();
				}
			}

			// Shortcut creation popup
			if (show_shortcut_popup) {
				ImGui::OpenPopup("StartupUI.CreateShortcutTitle"_lc);
				show_shortcut_popup = false;
			}

			ImVec2 center = ImGui::GetMainViewport()->GetCenter();
			ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
			if (ImGui::BeginPopupModal("StartupUI.CreateShortcutTitle"_lc, NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
				ImGui::TextUnformatted("StartupUI.ShortcutNameHint"_lc);
				ImGui::SetNextItemWidth(300);
				ImGui::InputText("##shortcut_name", shortcut_name, sizeof(shortcut_name));

				ImGui::Spacing();
				ImGui::Separator();
				ImGui::Spacing();

#if defined(__IOS__)
				if (ImGui::Button("StartupUI.CreateQuickAction"_lc, ImVec2(160, 0))) {
#else
				if (ImGui::Button("Button.Positive"_lc, ImVec2(120, 0))) {
#endif
					std::string name_str = shortcut_name;
					std::string icon_str; // icon path field removed; always use the default icon
					if (!name_str.empty()) {
						try {
							bool ok = CreateDesktopShortcut(shortcut_model_path, name_str, icon_str);
							if (ok) {
								SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION,
									"StartupUI.CreateShortcutTitle"_lc,
									"StartupUI.ShortcutCreated"_lc, nullptr);
							}
							else {
								SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
									"StartupUI.CreateShortcutTitle"_lc,
									"StartupUI.ShortcutFailed"_lc, nullptr);
							}
						}
						catch (const std::exception& e) {
							std::cerr << "[Shortcut] Error: " << e.what() << std::endl;
							SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
								"StartupUI.CreateShortcutTitle"_lc,
								"StartupUI.ShortcutFailed"_lc, nullptr);
						}
						ImGui::CloseCurrentPopup();
					}
				}
#if defined(__IOS__)
				ImGui::SameLine();
				if (ImGui::Button("StartupUI.CreateHomeScreenIcon"_lc, ImVec2(200, 0))) {
					std::string name_str = shortcut_name;
					if (!name_str.empty()) {
						try {
							bool ok = CreateDesktopShortcutWebClip(shortcut_model_path, name_str);
							if (!ok) {
								SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
									"StartupUI.CreateShortcutTitle"_lc,
									"StartupUI.ShortcutFailed"_lc, nullptr);
							}
							// On success there's no "created" message box here
							// (unlike the Quick Action button above): iOS's own
							// "Install Profile" sheet is about to take over the
							// screen, so a message box would just be another
							// dialog stacked underneath it.
						}
						catch (const std::exception& e) {
							std::cerr << "[Shortcut] Error: " << e.what() << std::endl;
							SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
								"StartupUI.CreateShortcutTitle"_lc,
								"StartupUI.ShortcutFailed"_lc, nullptr);
						}
						ImGui::CloseCurrentPopup();
					}
				}
				if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
					ImGui::SetTooltip("%s", "StartupUI.CreateHomeScreenIconHint"_lc);
				}
#endif
				ImGui::SameLine();
				if (ImGui::Button("Button.Negative"_lc, ImVec2(120, 0))) {
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}

#if defined(__ANDROID__) || defined(__IOS__)
			ImGui::PopStyleVar(3);
#endif
			ImGui::End();
		}
		void RenderHeaders(float scale = 1.0f) {
			ImGui::TableSetupColumn("StartupUI.RomName"_lc, ImGuiTableColumnFlags_WidthStretch, 200 * scale);
			ImGui::TableSetupColumn("StartupUI.RomVer"_lc, ImGuiTableColumnFlags_WidthFixed, 120 * scale);
			ImGui::TableSetupColumn("StartupUI.RomSum"_lc, ImGuiTableColumnFlags_WidthFixed, 130 * scale);
			ImGui::TableSetupColumn("StartupUI.RomType"_lc, ImGuiTableColumnFlags_WidthFixed, 70 * scale);
			// ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 80);
			ImGui::TableHeadersRow();
		}

		void RenderModel(const Model& model, int& i) {
			static char password[60]{};
			static bool pwd_op = true;
			ImGui::TableNextRow();
			ImGui::PushID(i++);
			ImGui::TableNextColumn();
			if (ImGui::Selectable(model.name.c_str())) {
				ImGui::OpenPopup("ContextMenu");
				pwd_op = false;
			}
			if (ImGui::BeginPopup("ContextMenu")) {
				if (pwd_op) {
					ImGui::InputText("##input_pwd", password, 60);

#if defined(__ANDROID__)
					if (ImGui::MenuItem("StartupUI.Export"_lc)) {
						RomPackage rp{};
						try {
							rp.Load(model.path);
							if (*password != 0) {
								rp.Encrypt(password);
							}
							else {
								rp.Encrypt("0x0d000721");
								std::cout << "Using default password 0x0d000721\n";
							}
							memset(password, 0, 60);

							SystemDialogs::SaveFileDialog(model.name + ".package",
								[rp](std::filesystem::path fl) {
									JNIEnv* env = nullptr;
									if (!GetJNIEnv(&env)) {
										std::cerr << "Failed to get JNI environment" << std::endl;
										return;
									}

									try {
										std::vector<unsigned char> buffer;
										{
											std::stringstream ss;
											Binary::Write(ss, rp);
											std::string str = ss.str();
											buffer.assign(str.begin(), str.end());
										}

										jobject activity = (jobject)SDL_AndroidGetActivity();
										if (!activity) {
											throw std::runtime_error("Failed to get Android activity");
										}

										jclass gameClass = env->FindClass("com/tele/u8emulator/Game");
										if (!gameClass) {
											env->DeleteLocalRef(activity);
											throw std::runtime_error("Failed to find Game class");
										}

										jmethodID exportMethod = env->GetStaticMethodID(gameClass, "exportData", "([BLandroid/net/Uri;)V");
										if (!exportMethod) {
											env->DeleteLocalRef(gameClass);
											env->DeleteLocalRef(activity);
											throw std::runtime_error("Failed to find exportData method");
										}

										jbyteArray jdata = env->NewByteArray(buffer.size());
										env->SetByteArrayRegion(jdata, 0, buffer.size(), (jbyte*)buffer.data());

										jclass uriClass = env->FindClass("android/net/Uri");
										if (!uriClass) {
											env->DeleteLocalRef(jdata);
											env->DeleteLocalRef(gameClass);
											env->DeleteLocalRef(activity);
											throw std::runtime_error("Failed to find Uri class");
										}

										jmethodID parseMethod = env->GetStaticMethodID(uriClass, "parse",
											"(Ljava/lang/String;)Landroid/net/Uri;");
										if (!parseMethod) {
											env->DeleteLocalRef(jdata);
											env->DeleteLocalRef(uriClass);
											env->DeleteLocalRef(gameClass);
											env->DeleteLocalRef(activity);
											throw std::runtime_error("Failed to find parse method");
										}

										jstring jpath = env->NewStringUTF(fl.string().c_str());
										jobject uri = env->CallStaticObjectMethod(uriClass, parseMethod, jpath);

										// Export the data
										env->CallStaticVoidMethod(gameClass, exportMethod, jdata, uri);

										// Cleanup
										env->DeleteLocalRef(jdata);
										env->DeleteLocalRef(jpath);
										env->DeleteLocalRef(uri);
										env->DeleteLocalRef(uriClass);
										env->DeleteLocalRef(gameClass);
										env->DeleteLocalRef(activity);

										// Close popup after successful export
										ImGui::CloseCurrentPopup();
									}
									catch (const std::exception& e) {
										std::cerr << "Export failed: " << e.what() << std::endl;
										SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Export Error", e.what(), nullptr);
									}
								});
						}
						catch (const std::exception& e) {
							std::cerr << "Export preparation failed: " << e.what() << std::endl;
							SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Export Error", e.what(), nullptr);
						}
					}
#else
					if (ImGui::MenuItem("StartupUI.Export"_lc)) {
						RomPackage rp{};
						try {
							rp.Load(model.path);
							if (*password != 0) {
								rp.Encrypt(password);
							}
							else {
								rp.Encrypt("0x0d000721");
								std::cout << "Using default password 0x0d000721\n";
							}
							memset(password, 0, 60);

							SystemDialogs::SaveFileDialog(model.name + ".package",
								[rp](std::filesystem::path fl) {
									try {
										std::ofstream ofs(fl, std::ios::binary);
										if (!ofs) {
											throw std::runtime_error("Cannot create output file");
										}
										Binary::Write(ofs, rp);
										ofs.close();
									}
									catch (const std::exception& e) {
										std::cerr << "Export failed: " << e.what() << std::endl;
										SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Export Error", e.what(), nullptr);
									}
								});
						}
						catch (const std::exception& e) {
							std::cerr << "Export preparation failed: " << e.what() << std::endl;
							SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Export Error", e.what(), nullptr);
						}
					}
#endif
				}
				else {
					if (ImGui::MenuItem("StartupUI.Launch"_lc)) {
#if defined(__ANDROID__) || defined(__IOS__)
						ThemeManager::Instance().LoadSettings();
#endif
						selected_path = model.path;
						auto iter = std::find_if(recently_used.begin(), recently_used.end(),
							[&](auto& x) {
								return x == model.path.string();
							});
						if (iter != recently_used.end())
							recently_used.erase(iter);
						recently_used.insert(recently_used.begin(), model.path.string());
						if (recently_used.size() > 5) {
							recently_used.resize(5);
						}
					}
#ifdef _WIN32
					if (ImGui::MenuItem("StartupUI.Reveal"_lc)) {
						std::wstring wpath = std::filesystem::path(model.path).wstring();
						ShellExecuteW(NULL, L"open", L"explorer.exe", wpath.c_str(), NULL, SW_SHOWNORMAL);
					}
#endif
					if (ImGui::MenuItem("StartupUI.Edit"_lc)) {
						try {
							auto* editor = new ModelEditor(model.path);
							editor->open = true;
							windows2->push_back(editor);
						}
						catch (const std::exception& e) {
							SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Error", "Failed to open model editor.", nullptr);
						}
					}
					if (ImGui::MenuItem("StartupUI.CreateShortcut"_lc)) {
						strncpy(shortcut_name, model.name.c_str(), sizeof(shortcut_name) - 1);
						shortcut_name[sizeof(shortcut_name) - 1] = '\0';
						shortcut_model_path = model.path;
						show_shortcut_popup = true;
					}
					if (ImGui::MenuItem("StartupUI.Export"_lc)) {
						ImGui::EndPopup();
						ImGui::OpenPopup("ContextMenu");
						pwd_op = true;
						goto ed;
					}
				}
				ImGui::EndPopup();
			}
		ed:
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(model.version.c_str());
			ImGui::TableNextColumn();
			if (model.realhw) {
				if (model.show_sum) {
					ImGui::Text("%s (%s) %s", model.checksum.c_str(), model.checksum2.c_str(), model.sum_good.c_str());
				}
				else {
					ImGui::TextUnformatted("Table.NotAvailable"_lc);
				}
			}
			else {
				ImGui::TextUnformatted("StartupUI.EmulatorRom"_lc);
			}
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(model.type.c_str());
			ImGui::SameLine();
			ImGui::Dummy({0, ImGui::GetTextLineHeightWithSpacing()});
			ImGui::PopID();
		}
	};
} // namespace casioemu
class LicenseWindow : public UIWindow {
public:
	LicenseWindow() : UIWindow("License") {
	}
	void RenderCore() override {
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(licenses_str);
		ImGui::PopTextWrapPos();
	}
	void Render() override {
		if (!open)
			return;
		auto& io = ImGui::GetIO();
		ImGui::SetNextWindowSize({io.DisplaySize.x, io.DisplaySize.y}, ImGuiCond_Appearing);
		ImGui::SetNextWindowPos({});
		if (ImGui::Begin(name, &open, flags)) {
			RenderCore();
		}
		ImGui::End();
	}
};
class CopyrightWatermark : public UIWindow {
	std::vector<UIWindow*>* windows3;
	bool first_render = true;

public:
	CopyrightWatermark(std::vector<UIWindow*>* windows3) : UIWindow("Copyright Warning"), windows3(windows3) {
		// sui_loop() docks the "StartupUI.Title" window into the central
		// dock node of the viewport's DockSpace via SetNextWindowDockID.
		// Without NoDocking, ImGui also auto-docks THIS window into the
		// same node, where it ends up hidden *behind* the StartupUI tab
		// — that's why the Copyright Warning was invisible on both
		// iOS and Android in this fork even though push_back ran.
		// NoResize / NoMove / NoCollapse pin the overlay to the screen.
		flags = ImGuiWindowFlags_NoDocking
		      | ImGuiWindowFlags_NoResize
		      | ImGuiWindowFlags_NoMove
		      | ImGuiWindowFlags_NoCollapse;
	}
	void RenderCore() override {
		ImGui::TextWrapped(startup_copyright_warn);
		if (ImGui::Button("CopyrightWatermark.Dismiss"_lc))
			open = false;
		if (ImGui::Button("CopyrightWatermark.Licenses"_lc)) {
			windows3->push_back(new LicenseWindow());
		}
		if (ImGui::Button("CopyrightWatermark.VisitOfficialRepo"_lc)) {
			SDL_OpenURL("https://github.com/telecomadm1145/CasioEmuMsvc");
		}
	}
	void Render() override {
		if (!open)
			return;
		// Use the viewport's *Work* rect (already shrunk for the iOS
		// safe area by sui_loop) so the overlay isn't clipped by the
		// notch / Dynamic Island / home indicator on iOS. On Android,
		// Work == DisplaySize, so behaviour is unchanged there.
		ImGuiViewport* vp = ImGui::GetMainViewport();
		if (vp && vp->WorkSize.x > 0.0f && vp->WorkSize.y > 0.0f) {
			ImGui::SetNextWindowSize(vp->WorkSize, ImGuiCond_Always);
			ImGui::SetNextWindowPos(vp->WorkPos, ImGuiCond_Always);
		} else {
			// First-frame fallback (viewport not laid out yet): use the
			// raw SDL display size so the window still gets a non-zero
			// size and isn't collapsed to nothing by ImGui.
			auto& io = ImGui::GetIO();
			ImGui::SetNextWindowSize({io.DisplaySize.x, io.DisplaySize.y}, ImGuiCond_Always);
			ImGui::SetNextWindowPos({0.0f, 0.0f}, ImGuiCond_Always);
		}
		// Grab focus on the very first render so the overlay is drawn
		// on top of the docked StartupUI.Title window instead of being
		// buried under it. Modal popups (LanguageChooser) still go on
		// top of this — that's expected and they close once a
		// language is picked.
		if (first_render) {
			ImGui::SetNextWindowFocus();
			first_render = false;
		}
		if (ImGui::Begin(name, &open, flags)) {
			RenderCore();
		}
		ImGui::End();
	}
};

// Checks whether an SDL event is our Home Screen shortcut calling back into
// the app -- either a Quick Action tap (TakePendingShortcutModel(), set by
// CasioEmuAppDelegate.mm) or, for backward compatibility, a tap on a
// shortcut created by an older build of this app (the casioemu:// URL
// scheme, resolved via ResolveShortcutLaunchEvent()) -- and if so sets
// ui.selected_path so the startup loop below exits straight into that
// model, the same way tapping a LiveContainer web clip drops you straight
// into the contained app instead of LiveContainer's own app list. See
// Ext/ShortcutLaunch.h: casioemu.cpp needs this same check while a
// *different* model is already running, see the comment at the top of that
// header.
static inline void HandlePotentialShortcutLaunch(const SDL_Event& event, casioemu::StartupUi& ui) {
	std::string pending = TakePendingShortcutModel();
	if (!pending.empty()) {
		ui.selected_path = pending;
		return;
	}
	auto resolved = ResolveShortcutLaunchEvent(event);
	if (!resolved.empty())
		ui.selected_path = resolved;
}

void HandleStartupEvent(const SDL_Event& event) {
#ifdef __ANDROID__
	if (event.type == SDL_TEXTINPUT) {
		ThemeManager::Instance().RegisterInputGlyphs(event.text.text);
	}
#endif
	ImGui_ImplSDL2_ProcessEvent(&event);
}

StartupSelection sui_loop() {
	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
		SDL_Log("SDL_Init failed in StartupUI: %s", SDL_GetError());
		return {};
	}
	if (IMG_Init(IMG_INIT_PNG) != IMG_INIT_PNG) {
		SDL_Log("IMG_Init failed in StartupUI: %s", IMG_GetError());
		SDL_Quit();
		return {};
	}
	SDL_SetHint(SDL_HINT_IME_SHOW_UI, "1");
	windows2 = new std::vector<UIWindow*>();
	casioemu::StartupUi ui;
	{
		std::ifstream ifs1{"recent.bin", std::ifstream::binary};
		if (ifs1) {
			try {
				Binary::Read(ifs1, ui.recently_used);
			}
			catch (const std::exception& e) {
				std::cerr << "[StartupUI][Warn] Failed to read \"recent.bin\": " << e.what() << ". Starting with no recent files.\n";
				ui.recently_used.clear();
			}
		}
	}
	window2 = SDL_CreateWindow(
		"CasioEmuMsvc",
		SDL_WINDOWPOS_UNDEFINED,
		SDL_WINDOWPOS_UNDEFINED,
		1200, 800,
		SDL_WINDOW_SHOWN | (SDL_WINDOW_RESIZABLE));
	casioemu::SetPreferredRendererDriverHint();
	renderer2 = SDL_CreateRenderer(window2, -1, SDL_RENDERER_PRESENTVSYNC | SDL_RENDERER_ACCELERATED);
#ifdef _WIN32
	EnableDarkTitleBar(GetSDLWindowHandle(window2));
#endif
	SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "best");
	if (renderer2 == nullptr) {
		SDL_Log("Error creating SDL_Renderer!");
		if (window2)
			SDL_DestroyWindow(window2);
		IMG_Quit();
		SDL_Quit();
		return {};
	}
	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	// RebuildFont();
	io.WantCaptureKeyboard = true;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
	ThemeManager::Instance().ApplyDefaultTheme();
	ImGui::GetStyle().Colors[ImGuiCol_WindowBg].w = 1.0f;
#if defined(__ANDROID__) || defined(__IOS__)
	windows2->push_back(new CopyrightWatermark(windows2));
#endif
	ImGui_ImplSDL2_InitForSDLRenderer(window2, renderer2);
	ImGui_ImplSDLRenderer2_Init(renderer2);
	ThemeManager::Instance().RequestFontRebuild();
	ThemeManager::Instance().ProcessFontRebuild();
	auto frame_event = SDL_RegisterEvents(1);
	std::atomic<bool> exited = {false};
	std::thread t3([&]() {
		SDL_Event se{};
		se.type = frame_event;
		if (window2)
			se.user.windowID = SDL_GetWindowID(window2);
		while (!exited) {
			if (window2)
				SDL_PushEvent(&se);
			SDL_Delay(24); // ~40fps
		}
	});
	bool done = false;
	bool once = true;
	std::vector<std::string> languages;
	int selected_language_index = 0;
	bool needs_render = true;
	while (!done) {
		SDL_Event event;
		if (SDL_WaitEvent(&event)) {
			HandleStartupEvent(event);
			if (event.type == SDL_QUIT) {
				done = true;
			}
			if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE && event.window.windowID == SDL_GetWindowID(window2)) {
				done = true;
			}
			if (event.type == frame_event) {
				needs_render = true;
			}
			HandlePotentialShortcutLaunch(event, ui);
			while (SDL_PollEvent(&event)) {
				HandleStartupEvent(event);
				if (event.type == SDL_QUIT) {
					done = true;
				}
				if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE && event.window.windowID == SDL_GetWindowID(window2)) {
					done = true;
				}
				if (event.type == frame_event) {
					needs_render = true;
				}
				HandlePotentialShortcutLaunch(event, ui);
			}
		}
		if (needs_render) {
			ImGui_ImplSDLRenderer2_NewFrame();
			ImGui_ImplSDL2_NewFrame();
			ImGui::NewFrame();
			
			ImGuiViewport* viewport = ImGui::GetMainViewport();
			{
				// Dùng DisplaySize — luôn là kích thước SDL window thực tế,
				// đúng trong cả Split View / Slide Over trên iPadOS.
				// SDL_GetDisplayUsableBounds trả về bounds màn hình vật lý,
				// sai trong mọi windowed/split-screen context.
				auto& io2 = ImGui::GetIO();
				viewport->WorkPos  = ImVec2(0.0f, 0.0f);
				viewport->WorkSize = ImVec2(io2.DisplaySize.x, io2.DisplaySize.y);
			}
#ifdef __IOS__
			{
				// Đẩy WorkPos và thu hẹp WorkSize để ImGui nằm trong safe area
				float sT = getSafeTop();
				float sB = getSafeBottom();
				float sL = getSafeLeft();
				float sR = getSafeRight();
				viewport->WorkPos.x  += sL;
				viewport->WorkPos.y  += sT;
				viewport->WorkSize.x -= (sL + sR);
				viewport->WorkSize.y -= (sT + sB);
			}
#endif
			ImGui::DockSpaceOverViewport(0, viewport, ImGuiDockNodeFlags_PassthruCentralNode);
			ImGui::SetNextWindowDockID(ImGui::GetCurrentContext()->DockContext.Nodes.Data[0].key, ImGuiCond_FirstUseEver); // TODO: ????????
			ui.Render();
			// static std::once_flag size_once;
			// std::call_once(size_once, []() {
			//	ImGui::DockBuilderSetNodeSize(ImGui::GetWindowDockID(), ImGui::GetMainViewport()->Size);
			// });
			for (auto& wind : *windows2) {
				wind->Render();
			}
			if (once && !std::filesystem::exists("locale.txt")) {
				if (languages.empty()) {
					const std::string locales_dir = "./locales/";
#if defined(__ANDROID__)
					// Android assets cannot be listed via directory_iterator.
					// build.gradle writes locales/index.txt with one "<stem>.lc" per line.
					const std::string index_path = locales_dir + "index.txt";
					if (std::filesystem::exists(index_path)) {
						std::ifstream idx(index_path);
						std::string line;
						while (std::getline(idx, line)) {
							if (!line.empty()) {
								auto dot = line.rfind(".lc");
								if (dot != std::string::npos && dot == line.size() - 3)
									line = line.substr(0, dot);
								languages.push_back(line);
							}
						}
					}
#else
					if (std::filesystem::exists(locales_dir)) {
						for (const auto& entry : std::filesystem::directory_iterator(locales_dir)) {
							if (entry.is_regular_file() && entry.path().extension() == ".lc") {
								languages.push_back(entry.path().stem().string());
							}
						}
					}
#endif
					if (languages.empty()) {
						languages.push_back("en_US");
					}
				}
				ImGui::OpenPopup("LanguageChooser");
				once = false;
			}
			ImVec2 center = ImGui::GetMainViewport()->GetCenter();
			ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
			if (ImGui::BeginPopupModal("LanguageChooser", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
				ImGui::Text("Please choose your language to continue");
				ImGui::Separator();
				ImGui::Spacing();
				if (!languages.empty()) {
					const char* preview_value = languages[selected_language_index].c_str();
					if (ImGui::BeginCombo("Language", preview_value)) {
						for (int n = 0; n < languages.size(); n++) {
							const bool is_selected = (selected_language_index == n);
							if (ImGui::Selectable(languages[n].c_str(), is_selected)) {
								selected_language_index = n;
							}
							if (is_selected) {
								ImGui::SetItemDefaultFocus();
							}
						}
						ImGui::EndCombo();
					}
				}
				ImGui::Spacing();
				ImGui::Separator();
				ImGui::Spacing();
				if (ImGui::Button("Ok", ImVec2(120, 0))) {
					if (!languages.empty() && selected_language_index < languages.size()) {
						const std::string& selected_lang = languages[selected_language_index];
						g_local.ChangeLanguage(selected_lang);
						ThemeManager::Instance().RequestFontRebuild();
						ImGui::CloseCurrentPopup();
						DiscordRPC::UpdatePresence("");
					}
				}
				ImGui::EndPopup();
			}
			ImGui::EndFrame();
			ImGui::Render();
			SDL_RenderSetScale(renderer2, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
			SDL_SetRenderDrawColor(renderer2, 0, 0, 0, 255);
			SDL_RenderClear(renderer2);
			ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData());
			SDL_RenderPresent(renderer2);

			needs_render = false;
		}
		DiscordRPC::Update();
		ThemeManager::Instance().ProcessFontRebuild();
		if (!ui.selected_path.empty()) {
			done = true;
		}
	}
	exited = true;
	if (t3.joinable()) {
		t3.join();
	}
	ImGui_ImplSDLRenderer2_Shutdown();
	ImGui_ImplSDL2_Shutdown();
	ImGui::DestroyContext();
	for (auto& wind : *windows2) {
		delete wind;
	}
	delete windows2;
	SDL_DestroyRenderer(renderer2);
	SDL_DestroyWindow(window2);
	std::ofstream ofs{"recent.bin", std::ofstream::binary};
	if (ofs)
		Binary::Write(ofs, ui.recently_used);
	else {
		std::cout << "[Warn] Cannot write to recent.bin.\n";
	}
	IMG_Quit();
	SDL_Quit();
	return {ui.selected_path.string(), std::move(ui.selected_resources)};
}
