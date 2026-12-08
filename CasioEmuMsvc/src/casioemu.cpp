#include "Config.hpp"
#include "Gui/PopUpDisplay.h"
#include "Gui/ThemeManager.h"
#include "Ui.hpp"
#include "imgui_impl_sdl2.h"
#include "Gui/PopUpDisplay.h"

#include "Emulator.hpp"
#include "Localization.h"
#include "Logger.hpp"
#include "SDL_events.h"
#include "SDL_keyboard.h"
#include "SDL_mouse.h"
#include "SDL_video.h"
#include <SDL.h>
#include <SDL_image.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <ostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <cctype>
#if _WIN32
#include <Windows.h>
#include <combaseapi.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#include "sdl_win32_extra.h"
#endif

#if defined(__ANDROID__) || defined(__APPLE__)
#include <unistd.h>
#endif
#ifdef ENABLE_SENTRY
#include <sentry.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <unistd.h>
#endif
#include "StartupUi/StartupUi.h"
#include <Gui.h>
#include <Plugin/PluginMan.h>
#include <ThemeManager.h>
#include "DiscordRPC.h"

#include "TouchMouseTranslator.h"

#ifdef __IOS__
#include "Ext/IOSNativeBridge.h"
#endif
// Included unconditionally (not just #ifdef __IOS__): ShortcutLaunch.h provides
// its own internal no-op fallbacks for every other platform, via
// #ifdef __IOS__/#else inside the header itself, specifically so the checks in
// the loops below don't need their own #ifdef guards.
#include "Ext/ShortcutLaunch.h"

using namespace casioemu;
SDL_Surface* background;
SDL_Texture* bg_txt;
bool low_perf_ext = false;

// Driver chain tried in order after a crash: default (auto) → opengl → software
static const char* kRendererDrivers[] = {"default", "opengl", "software"};
static const int kRendererDriverCount = 3;
static const char* kCrashLockFile = ".crash.switch_renderer";
static const char* kRendererHintFile = ".renderer_hint.cfg";

static std::string ReadRendererHint() {
	std::ifstream f(kRendererHintFile);
	if (!f.is_open())
		return "default";
	std::string s;
	std::getline(f, s);
	for (int i = 0; i < kRendererDriverCount; ++i)
		if (s == kRendererDrivers[i])
			return s;
	return "default";
}

static void WriteRendererHint(const std::string& driver) {
	std::ofstream f(kRendererHintFile, std::ios::trunc);
	if (f.is_open())
		f << driver;
}

static std::string NextRendererDriver(const std::string& current) {
	for (int i = 0; i < kRendererDriverCount - 1; ++i)
		if (current == kRendererDrivers[i])
			return kRendererDrivers[i + 1];
	return kRendererDrivers[kRendererDriverCount - 1];
}

static void TouchCrashLock() {
	std::ofstream f(kCrashLockFile, std::ios::trunc);
}

static void RemoveCrashLock() {
	std::error_code ec;
	std::filesystem::remove(kCrashLockFile, ec);
}

static bool IsPointInImGuiWindow(float x, float y) {
	ImGuiContext* ctx = ImGui::GetCurrentContext();
	if (!ctx) {
		return false;
	}
	ImGuiContext& g = *ctx;
	ImVec2 p(x, y);

	ImGuiIO& io = ImGui::GetIO();

	if (io.WantCaptureMouse || ImGui::IsAnyItemActive()) {
		return true;
	}
	if (y < top_bar_size)
		return true;

	for (int i = g.Windows.Size - 1; i >= 0; --i) {
		ImGuiWindow* window = g.Windows[i];

		if (!window) {
			continue;
		}

		if (!window->WasActive || window->Hidden) {
			continue;
		}

		if (window->Flags & ImGuiWindowFlags_NoMouseInputs) {
			continue;
		}

		ImRect rect = window->OuterRectClipped;

		if (rect.Contains(p)) {
			return true;
		}
	}

	return false;
}

static Uint32 GetEventWindowId(const SDL_Event& event) {
	switch (event.type) {
	case SDL_WINDOWEVENT:
		return event.window.windowID;
	case SDL_KEYDOWN:
	case SDL_KEYUP:
		return event.key.windowID;
	case SDL_TEXTEDITING:
	case SDL_TEXTINPUT:
		return event.text.windowID;
	case SDL_MOUSEMOTION:
		return event.motion.windowID;
	case SDL_MOUSEBUTTONDOWN:
	case SDL_MOUSEBUTTONUP:
		return event.button.windowID;
	case SDL_MOUSEWHEEL:
		return event.wheel.windowID;
	default:
		return 0;
	}
}

#ifdef __ANDROID__
// Reads a file bundled in the APK (SDL resolves relative names against the assets).
static bool ReadApkAsset(const std::string& assetPath, std::string& out) {
	SDL_RWops* rw = SDL_RWFromFile(assetPath.c_str(), "rb");
	if (!rw) return false;
	out.clear();
	char buffer[8192];
	size_t got;
	while ((got = SDL_RWread(rw, buffer, 1, sizeof(buffer))) > 0)
		out.append(buffer, got);
	SDL_RWclose(rw);
	return true;
}

// Copies locales/*.lc from the APK into ./locales (cwd = app storage), replacing
// a file only when its content differs, via temp file + rename so a killed app
// can never leave a half-written .lc behind.
static void SyncBundledLocalesFromApk() {
	std::vector<std::string> names;
	std::string index;
	if (ReadApkAsset("locales/index.txt", index)) {
		std::istringstream lines(index);
		std::string line;
		while (std::getline(lines, line)) {
			while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
			if (line.size() > 3 && line.compare(line.size() - 3, 3, ".lc") == 0
				&& line.find('/') == std::string::npos && line.find('\\') == std::string::npos
				&& line.find("..") == std::string::npos)
				names.push_back(line);
		}
	}
	if (names.empty()) {
		names = { "de_DE.lc", "en_US.lc", "es_ES.lc", "fr_FR.lc", "ja_JP.lc",
			"ko_KR.lc", "ru_RU.lc", "vi_VN.lc", "zh_CN.lc" };
	}
	std::error_code ec;
	std::filesystem::create_directories("locales", ec);
	int written = 0, present = 0;
	for (const std::string& name : names) {
		std::string data;
		if (!ReadApkAsset("locales/" + name, data) || data.empty()) continue;
		const std::string target = "locales/" + name;
		{
			std::ifstream existing(target, std::ios::binary);
			if (existing) {
				std::string current((std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
				if (current == data) { ++present; continue; }
			}
		}
		const std::string temp = target + ".tmp";
		{
			std::ofstream out(temp, std::ios::binary | std::ios::trunc);
			out.write(data.data(), static_cast<std::streamsize>(data.size()));
			out.flush();
			if (!out) { SDL_Log("[Locale] failed to write %s", temp.c_str()); continue; }
		}
		std::filesystem::rename(temp, target, ec);
		if (ec) { SDL_Log("[Locale] rename %s failed: %s", target.c_str(), ec.message().c_str()); continue; }
		++written;
	}
	SDL_Log("[Locale] bundled locales synced: %d written, %d already current", written, present);
}
#endif

static void ProcessImGuiEvent(const SDL_Event& event) {
#ifdef __ANDROID__
	if (event.type == SDL_TEXTINPUT) {
		ThemeManager::Instance().RegisterInputGlyphs(event.text.text);
	}
#endif
	ImGui_ImplSDL2_ProcessEvent(&event);
}

static bool IsScreenMirrorWindowEvent(const SDL_Event& event) {
	const Uint32 windowId = GetEventWindowId(event);
	if (windowId == 0) {
		return false;
	}
	SDL_Window* eventWindow = SDL_GetWindowFromID(windowId);
	return eventWindow && SDL_GetWindowData(eventWindow, SCREEN_MIRROR_WINDOW_DATA_KEY);
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
	timeBeginPeriod(1);
	SetConsoleCP(65001); // Set to UTF8
	SetConsoleOutputCP(65001);
	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
#endif //  _WIN32
#ifdef ENABLE_SENTRY
	sentry_options_t* options = sentry_options_new();
	sentry_options_set_dsn(options, "https://335230bc5e18c7b25464556638c4cfdc@o4510804732018688.ingest.us.sentry.io/4510805048950784");
	// This is also the default-path. For further information and recommendations:
	// https://docs.sentry.io/platforms/native/configuration/options/#database-path
	sentry_options_set_database_path(options, ".sentry");
	sentry_options_set_release(options, "CasioEmuMsvc@" EMULATOR_VERSION);
	sentry_options_set_debug(options, 1);
	sentry_init(options);
#endif
#ifdef __ANDROID__
	{
		// chdir(NULL) fails silently: if external storage is not available yet (right
		// after the process was killed/restarted) the cwd stayed "/", so locales/ and
		// locale.txt were not found and every string showed its raw key.
		const char* externalDir = SDL_AndroidGetExternalStoragePath();
		const char* workDir = (externalDir && access(externalDir, W_OK) == 0)
			? externalDir : SDL_AndroidGetInternalStoragePath();
		if (workDir && chdir(workDir) == 0)
			SDL_Log("[Locale] working directory: %s", workDir);
		else
			SDL_Log("[Locale] WARNING: could not enter a writable working directory");
	}
#elif defined(MACOS)
	{
		const char* home = getenv("HOME");
		if (home) {
			std::string path = std::string(home) + "/CasioEmuMsvc";
			std::error_code ec;
			std::filesystem::create_directories(path, ec);
			chdir(path.c_str());
    
            std::filesystem::path src =
                "/Applications/CasioEmuMsvc.app/Contents/Resources";
    
            try {
                for (auto& entry : std::filesystem::directory_iterator(src)) {
                    if (entry.path().filename() == "AppIcons.icns")
                        continue;
            
                    auto dst = std::filesystem::path(path) / entry.path().filename();
            
                    std::filesystem::copy(
                        entry.path(),
                        dst,
                        std::filesystem::copy_options::recursive |
                        std::filesystem::copy_options::overwrite_existing
                    );
                }
            }
            catch (const std::exception& e) {
                fprintf(stderr, "Resource copy failed: %s\n", e.what());
            }
        }
    }
#elif defined(__IOS__)
	// NOTE: the actual resource copy + chdir for iOS happens further below,
	// right after SDL_Init(), where SDL_GetBasePath() can reliably resolve
	// the app bundle's Resources directory. SDL does not chdir into the
	// bundle on its own (see SDL's own docs: the working directory is left
	// as whatever the launching process used), so relying on relative paths
	// like "models" here — before SDL_Init() establishes anything — silently
	// resolves against the wrong directory and leaves the app without any
	// models, locales, or fonts after the chdir() below runs.
#elif defined(__APPLE__)
	char path[1024];
	uint32_t size = sizeof(path);
	if (_NSGetExecutablePath(path, &size) == 0) {
		char* last_slash = strrchr(path, '/');
		if (last_slash) {
			*last_slash = '\0';
			chdir(path);
		}
	}
#endif
#ifndef __IOS__
#ifdef __ANDROID__
	{
		// FIX (raw keys on start, ~10 s slow start, back again after killing the app):
		// we used to poll for up to 10 s until the Java side (Game.extractAssets) had
		// copied locales/*.lc, and Load() simply ran with no translations when that
		// did not happen in time. The locale files are bundled in the APK, so read
		// them from there directly: no race, no waiting, always up to date.
		SyncBundledLocalesFromApk();
		// Only if even that failed (no bundled assets), give the Java side a short grace period.
		for (int attempt = 0; attempt < 40 && !std::filesystem::exists("./locales/en_US.lc"); ++attempt)
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
#endif
	g_local.Load();
	ThemeManager::Instance().LoadSettings();
#endif

	DiscordRPC::Init();
  DiscordRPC::UpdatePresence("");

#if !defined(__ANDROID__) && !defined(__IOS__)
	std::string rendererDriver = ReadRendererHint();
	bool previouslyCrashed = std::filesystem::exists(kCrashLockFile);
	if (previouslyCrashed) {
		rendererDriver = NextRendererDriver(rendererDriver);
		WriteRendererHint(rendererDriver);
		printf("[Startup][Warn] Previous session crashed. Switching renderer to: %s\n", rendererDriver.c_str());

		char msg[256];
		snprintf(msg, sizeof(msg),
			"The previous session crashed.\n"
			"Automatically switching to the '%s' renderer backend.\n"
			"If crashes persist, try updating your GPU drivers.\n"
			"If you think this is a error, delete .renderer_hint.cfg to reset to default.",
			rendererDriver.c_str());
		SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "CasioEmuMsvc - Renderer Fallback", msg, nullptr);

		RemoveCrashLock();
	}
	if (rendererDriver != "default") {
		// SDL_RENDER_DRIVER is checked by SDL when creating a renderer
		SDL_SetHint(SDL_HINT_RENDER_DRIVER, rendererDriver.c_str());
		printf("[Startup][Info] Renderer hint set to: %s\n", rendererDriver.c_str());
	}
#endif

	std::map<std::string, std::string> argv_map;
	for (int ix = 1; ix != argc; ++ix) {
		std::string key, value;
		char* eq_pos = strchr(argv[ix], '=');
		if (eq_pos) {
			key = std::string(argv[ix], eq_pos);
			value = eq_pos + 1;
		}
		else {
			key = "model";
			value = argv[ix];
		}

		if (argv_map.find(key) == argv_map.end())
			argv_map[key] = value;
		else
			logger::Info("[argv][Info] #%i: key '%s' already set\n", ix, key.c_str());
	}
	bool headless = argv_map.find("headless") != argv_map.end();
	std::shared_ptr<casioemu::ModelResourceStore> startup_resources;
	int sdlFlags = SDL_INIT_VIDEO | SDL_INIT_TIMER;
	if (SDL_Init(sdlFlags) != 0)
		PANIC("SDL_Init failed: %s\n", SDL_GetError());
#ifdef __IOS__
	InitShortcutWakeEvent();
#endif

#ifdef __IOS__
	{
		// Diagnostic logging for a bug report: locale.txt (the saved
		// language choice) appears to sometimes not survive a kill-and-
		// relaunch even without reinstalling the app, and SDL_Log alone
		// isn't visible without Xcode/Console.app (which the reporter
		// doesn't have access to — no Mac). Writing the same diagnostics to
		// a plain text file works around that: UIFileSharingEnabled is
		// already set in Info.plist, so ~/Documents/CasioEmuMsvc is
		// directly browsable through the iOS Files app (On My iPad/iPhone >
		// CasioEmuMsvc) without any cable or Mac. Appends across launches
		// (separated by a timestamp) so "right after picking a language"
		// can be compared against "next launch" in one file. This is
		// intentionally temporary — strip it once the actual failure point
		// is identified from a real log.
		auto diagLog = [](std::ofstream& f, const char* fmt, ...) {
			char buf[512];
			va_list args;
			va_start(args, fmt);
			vsnprintf(buf, sizeof(buf), fmt, args);
			va_end(args);
			SDL_Log("%s", buf);
			if (f.is_open()) f << buf << "\n";
		};

		// SDL_GetBasePath() is the reliable way to find the app bundle's
		// Resources directory on iOS/macOS — it does NOT depend on the
		// process's working directory at launch (which SDL leaves
		// untouched, see SDL's own docs). Calling this only works after
		// SDL_Init(), hence why this whole block lives here instead of at
		// the top of main().
		char* basePathRaw = SDL_GetBasePath();
		std::string basePath = basePathRaw ? basePathRaw : "";
		if (basePathRaw) SDL_free(basePathRaw);

		const char* home = getenv("HOME");
		std::string diagLogPath = home ? (std::string(home) + "/Documents/CasioEmuMsvc/locale_diag.log") : "";
		std::ofstream diagFile;
		if (!diagLogPath.empty()) {
			std::error_code mkEc;
			std::filesystem::create_directories(std::string(home) + "/Documents/CasioEmuMsvc", mkEc);
			diagFile.open(diagLogPath, std::ios::app);
		}

		{
			auto now = std::chrono::system_clock::now();
			auto t = std::chrono::system_clock::to_time_t(now);
			char timebuf[64];
			std::strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
			diagLog(diagFile, "\n===== [LocaleDiag] launch at %s =====", timebuf);
		}

		diagLog(diagFile, "[LocaleDiag] SDL_GetBasePath() = '%s'", basePath.c_str());
		diagLog(diagFile, "[LocaleDiag] getenv(HOME) = '%s'", home ? home : "(null)");

		if (home && !basePath.empty()) {
			std::string path = std::string(home) + "/Documents/CasioEmuMsvc";
			diagLog(diagFile, "[LocaleDiag] target path = '%s'", path.c_str());
			std::error_code ec;
			std::filesystem::create_directories(path, ec);
			if (ec) diagLog(diagFile, "[LocaleDiag] create_directories FAILED: %s", ec.message().c_str());

			// NOTE: overwrite_existing, not skip_existing. These are
			// read-only assets shipped with THIS build of the app, not user
			// data -- they must always match the binary. skip_existing was
			// a one-way trap: if an earlier install had ever left this
			// directory partially populated (an interrupted copy, or an
			// older build whose bundle was missing some locale files), the
			// destination directory would already "exist" from that point
			// on, and no future update would ever be allowed to add the
			// missing files -- e.g. locales/*.lc staying incomplete forever
			// once bad, silently breaking every "..."_lc lookup into
			// printing the raw key instead of translated text.
			//
			// Each copy now checks/logs its own error_code (previously all
			// five shared one unchecked `ec`, so a failure on any single
			// call besides the last was invisible).
			auto copyAndLog = [&](const std::string& what, const std::string& src, const std::string& dst) {
				std::error_code copyEc;
				bool srcExists = std::filesystem::exists(src);
				std::filesystem::copy(src, dst, std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, copyEc);
				diagLog(diagFile, "[LocaleDiag] copy %s: src_exists=%d src='%s' dst='%s' -> %s",
					what.c_str(), srcExists ? 1 : 0, src.c_str(), dst.c_str(),
					copyEc ? copyEc.message().c_str() : "ok");
			};
			copyAndLog("models", basePath + "models", path + "/models");
			copyAndLog("locales", basePath + "locales", path + "/locales");
			copyAndLog("fonts", basePath + "fonts", path + "/fonts");
			copyAndLog("fonts_cjk", basePath + "fonts_cjk", path + "/fonts_cjk");
			{
				std::error_code copyEc;
				bool srcExists = std::filesystem::exists(basePath + "License.md");
				std::filesystem::copy(basePath + "License.md", path + "/License.md", std::filesystem::copy_options::overwrite_existing, copyEc);
				diagLog(diagFile, "[LocaleDiag] copy License.md: src_exists=%d -> %s", srcExists ? 1 : 0, copyEc ? copyEc.message().c_str() : "ok");
			}
			chdir(path.c_str());
			diagLog(diagFile, "[LocaleDiag] chdir'd to '%s'", path.c_str());
		}
		else if (!basePath.empty()) {
			// No writable HOME dir available — fall back to running
			// straight out of the (read-only) bundle directory so the app
			// can still find its resources, even though it won't be able
			// to persist settings/recordings/etc.
			chdir(basePath.c_str());
			diagLog(diagFile, "[LocaleDiag] no writable HOME; chdir'd to bundle basePath '%s' instead", basePath.c_str());
		}
		else {
			diagLog(diagFile, "[LocaleDiag] WARNING: basePath is empty and no fallback chdir happened at all.");
		}

		{
			bool localeTxtExists = std::filesystem::exists("locale.txt");
			diagLog(diagFile, "[LocaleDiag] locale.txt exists (post-chdir, pre-Load) = %d", localeTxtExists ? 1 : 0);
			if (localeTxtExists) {
				std::ifstream f("locale.txt");
				std::string content;
				std::getline(f, content);
				diagLog(diagFile, "[LocaleDiag] locale.txt content = '%s'", content.c_str());
			}
			bool localesDirExists = std::filesystem::exists("./locales");
			int localeFileCount = 0;
			if (localesDirExists) {
				std::error_code diagEc;
				for (auto& entry : std::filesystem::directory_iterator("./locales", diagEc)) {
					if (entry.path().extension() == ".lc") localeFileCount++;
				}
			}
			diagLog(diagFile, "[LocaleDiag] ./locales exists=%d, .lc file count=%d", localesDirExists ? 1 : 0, localeFileCount);
		}

		g_local.Load();
		diagLog(diagFile, "[LocaleDiag] after Load(): current locale = '%s'", g_local.GetCurrentLanguage().c_str());

		// Platform macro diagnostic — tells us which #ifdef branches
		// are actually active at compile time for this binary.
#if defined(__IOS__)
		diagLog(diagFile, "[LocaleDiag] platform = __IOS__ (defined ok)");
#elif defined(__ANDROID__)
		diagLog(diagFile, "[LocaleDiag] platform = __ANDROID__");
#elif defined(__APPLE__)
		diagLog(diagFile, "[LocaleDiag] platform = __APPLE__ (macOS, not iOS — __IOS__ missing!)");
#else
		diagLog(diagFile, "[LocaleDiag] platform = UNKNOWN (no IOS/ANDROID/APPLE macro defined!)");
#endif

		// UIWindow::open default — if this binary has open=false the
		// CopyrightWatermark will never render regardless of push_back.
		// We instantiate a throwaway UIWindow just to read its default.
		{
			struct ProbeWindow : public UIWindow {
				ProbeWindow() : UIWindow("__probe__") {}
				void RenderCore() override {}
			};
			ProbeWindow probe;
			diagLog(diagFile, "[LocaleDiag] UIWindow default open = %s",
				probe.open ? "true (correct)" : "false (BUG: CopyrightWatermark will never show!)");
		}

		// locale.txt controls whether LanguageChooser + CopyrightWatermark
		// are shown. If locale.txt exists, LanguageChooser is skipped but
		// CopyrightWatermark is STILL pushed (on Android/iOS). Log it.
		diagLog(diagFile, "[LocaleDiag] locale.txt exists (final check) = %d",
			std::filesystem::exists("locale.txt") ? 1 : 0);

		diagFile.close();
	}
	ThemeManager::Instance().LoadSettings();
#endif

	int imgFlags = IMG_INIT_PNG;
	if (IMG_Init(imgFlags) != imgFlags)
		PANIC("IMG_Init failed: %s\n", IMG_GetError());
	if (headless && argv_map["model"].empty()) {
		PANIC("No model path supplied.\n");
	}
	while (true) {
#ifdef __IOS__
		if (argv_map["model"].empty()) {
			// A Quick Action may have requested a specific model before
			// this process's C++ main() even started running (see
			// CasioEmuAppDelegate.mm's
			// application:didFinishLaunchingWithOptions:, which iOS calls
			// earlier, as part of the normal app-launch sequence). Prefer
			// that over showing the menu, exactly like a command-line model
			// argument would.
			argv_map["model"] = TakePendingShortcutModel();
		}
#endif
		if (argv_map["model"].empty()) {
			auto selection = sui_loop();
			argv_map["model"] = std::move(selection.model_path);
			startup_resources = std::move(selection.resources);
			if (argv_map["model"].empty()) {
				DiscordRPC::Shutdown();
				return -1;
			}
		}

	// After startupui has done its job:
	// startupui doesn't need that.
#if defined(__ANDROID__) || defined(__IOS__)
	SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
	SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
#endif

	bool no_dbg = !argv_map["no_dbg"].empty();
	low_perf_ext = !argv_map["low_perf_ext"].empty();
	Emulator emulator(argv_map, false, std::move(startup_resources));
	m_emu = &emulator;

	// static std::atomic<bool> running(true);
	
	DiscordRPC::UpdatePresence(emulator.ModelDefinition.model_name);

	bool guiCreated = false;

#if defined(__ANDROID__) || defined(__IOS__)
	TouchMouseTranslator touchTranslator(
		SDL_GetWindowID(emulator.window),

		[&](const SDL_Event& translatedEvent, TouchTarget target) {
			if (target == TouchTarget::ImGui) {
				ProcessImGuiEvent(translatedEvent);
				return;
			}

			emulator.UIEvent(translatedEvent);
		},

		[&](float x, float y) -> bool {
#ifdef SINGLE_WINDOW
			if (no_dbg) {
				return false;
			}
			return IsPointInImGuiWindow(x, y);
#else
			if (no_dbg || !guiCreated) {
				return false;
			}
			return IsPointInImGuiWindow(x, y);
#endif
		});
#endif
	auto frame_event = SDL_RegisterEvents(1);
	bool busy = false;
	bool running = true;
#if !defined(__ANDROID__) && !defined(__IOS__)
	// See the SDL_Delay branch below: SDL_RENDERER_PRESENTVSYNC is only
	// requested on the first tier of Emulator.cpp's renderer fallback
	// chain. If that attempt fails (GPU driver issue, virtualized/RDP
	// session, older integrated GPU) and a later tier without vsync gets
	// used instead, nothing blocks SDL_RenderPresent() and this loop would
	// otherwise spin at ~1000Hz (SDL_Delay(1)), pegging a CPU core. Check
	// once up front instead of assuming vsync always worked.
	SDL_RendererInfo rendererInfo{};
	bool hasRealVsync = (SDL_GetRendererInfo(emulator.renderer, &rendererInfo) == 0) &&
		(rendererInfo.flags & SDL_RENDERER_PRESENTVSYNC) != 0;
#endif
	std::thread t3([&]() {
		SDL_Event se{};
		se.type = frame_event;
		se.user.windowID = SDL_GetWindowID(emulator.window);
		while (running) {
			if (!busy)
				SDL_PushEvent(&se);
#if defined(__ANDROID__) || defined(__IOS__)
			// [Perf fix — 2026-09-03] tried relying solely on
			// SDL_RENDERER_PRESENTVSYNC (set in Emulator.cpp) to throttle via
			// SDL_RenderPresent() blocking until vblank, with only a 4ms
			// delay here as a floor. That assumption breaks under
			// LiveContainer: the app is embedded inside LiveContainer's own
			// process rather than owning its own display link, so vsync
			// blocking isn't guaranteed to reach this thread. The result was
			// this thread pushing frame-ready events at ~250Hz regardless of
			// what the screen could show, sustaining ~84% CPU until iOS
			// killed the process on the CPU watchdog (confirmed via
			// LiveContainer_cpu_resource_fatal crash report).
			// 16ms (~60fps) restores a real ceiling that holds no matter
			// whether vsync blocking reaches this thread or not, while still
			// being far above the old fixed 25fps (40ms) cap this replaced.
			SDL_Delay(16);
#else
			if (ThemeManager::Instance().Settings().lowPerformanceMode || low_perf_ext)
				SDL_Delay(24);
			else if (hasRealVsync)
				SDL_Delay(1);
			else
				SDL_Delay(16);
#endif
		}
	});
	// t3.detach(); removed to allow joining
#ifdef DBG
	if (!no_dbg) {
		test_gui(&guiCreated, emulator.window, emulator.renderer);
		background = IMG_Load("background.jpg");
		bg_txt = 0;
		if (background) {
			bg_txt = SDL_CreateTextureFromSurface(renderer, background);
			ThemeManager::Instance().ExtractAndApplyAutoTint(bg_txt, renderer);
		}
	}
#endif
#ifdef _WIN32
	EnableDarkTitleBar(GetSDLWindowHandle(emulator.window));
#endif
	SDL_ShowWindow(emulator.window);
	SDL_RaiseWindow(emulator.window);

#if defined(_WIN32) || defined(__ANDROID__)
	LoadPlugins();
#endif
	while (emulator.Running()) {
		SDL_Event event{};
		busy = false;
		DiscordRPC::Update();
		// [Perf fix — 2026-09-03 13:44 GMT+7] Was SDL_PollEvent() + continue — spins this thread at 100% of
		// a CPU core with no delay whenever there's nothing to do, since
		// PollEvent returns immediately either way. WaitEventTimeout
		// blocks (letting the OS actually idle the core) until either a
		// real input event or the t3 thread's injected frame_event shows
		// up, or the 8ms timeout elapses — same return semantics as
		// PollEvent (nonzero = got an event), just without the spin.
		// Matters most on older iPhones: less sustained heat means less
		// thermal throttling over a long session.
		if (!SDL_WaitEventTimeout(&event, 8))
			continue;
		busy = true;
#ifdef __IOS__
		{
			// A Home Screen shortcut was tapped while this, a *different*,
			// model is already running -- either a Quick Action
			// (TakePendingShortcutModel(), set by CasioEmuAppDelegate.mm,
			// possibly from a different thread) or, for backward
			// compatibility, a tap on a shortcut created by an older build
			// of this app (the casioemu:// URL scheme, delivered as this
			// specific SDL_DROPFILE event and resolved via
			// ResolveShortcutLaunchEvent()). Either way: stash the
			// requested model and shut down the current session the same
			// way a normal quit does; main()'s outer loop calls
			// TakePendingShortcutModel() right after this loop ends and, if
			// it returns something, loops back with the new model instead
			// of exiting. See Ext/ShortcutLaunch.h.
			std::string pendingModel = TakePendingShortcutModel();
			if (pendingModel.empty()) {
				auto resolved = ResolveShortcutLaunchEvent(event);
				if (!resolved.empty())
					pendingModel = resolved.string();
			}
			if (!pendingModel.empty()) {
				SetPendingShortcutModel(pendingModel);
				emulator.Shutdown();
			}
		}
#endif
		if (event.type == frame_event) {
			SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
			SDL_RenderClear(renderer);
			if (bg_txt) {
				int w, h;
				SDL_GetWindowSize(window, &w, &h);
				int bg_w, bg_h;
				SDL_QueryTexture(bg_txt, NULL, NULL, &bg_w, &bg_h);

				float window_aspect = (float)w / h;
				float bg_aspect = (float)bg_w / bg_h;

				SDL_Rect dst_rect;
				if (window_aspect > bg_aspect) {
					dst_rect.w = w;
					dst_rect.h = (int)(w / bg_aspect);
					dst_rect.x = 0;
					dst_rect.y = (h - dst_rect.h) / 2;
				}
				else {
					dst_rect.h = h;
					dst_rect.w = (int)(h * bg_aspect);
					dst_rect.x = (w - dst_rect.w) / 2;
					dst_rect.y = 0;
				}

				SDL_RenderCopy(renderer, bg_txt, NULL, &dst_rect);
			}
			SDL_SetRenderDrawColor(renderer, 0, 0, 0, 20);
			SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
			SDL_RenderFillRect(renderer, 0);
#ifdef SINGLE_WINDOW
			emulator.Frame();
			gui_loop();

#if defined(__ANDROID__) || defined(__IOS__)
			touchTranslator.RenderDebug(renderer);
#endif

			SDL_RenderPresent(emulator.renderer);
#else
			emulator.Frame();
			if (!no_dbg) {
				gui_loop();
			}
			SDL_RenderPresent(emulator.renderer);
#endif
			if (!no_dbg) {
				ThemeManager::Instance().ProcessFontRebuild();
				if (ThemeManager::Instance().IsBgReloadRequested()) {
					SDL_DestroyTexture(bg_txt);
					SDL_FreeSurface(background);
					background = IMG_Load("background.jpg");
					if (background) {
						bg_txt = SDL_CreateTextureFromSurface(renderer, background);
						ThemeManager::Instance().ExtractAndApplyAutoTint(bg_txt, renderer);
					}
					ThemeManager::Instance().ClearBgReloadRequest();
				}
			}
			while (SDL_PollEvent(&event)) {
				if (event.type != frame_event)
					goto hld;
			}
			continue;
		}

	hld:
		// Desktop screen mirror windows pump their own events (see ScreenOutput).
		int wid, hei;
		SDL_GetWindowSize(window, &wid, &hei);
		const Uint32 eventWindowId = GetEventWindowId(event);
		if (IsScreenMirrorWindowEvent(event)) {
			if (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) {
				event.key.windowID = SDL_GetWindowID(emulator.window);
				emulator.UIEvent(event);
			}
			continue;
		}
		switch (event.type) {
		case SDL_WINDOWEVENT:
			switch (event.window.event) {
			case SDL_WINDOWEVENT_CLOSE: {
				if (SDL_Window* closedWindow = SDL_GetWindowFromID(eventWindowId)) {
					if (SDL_GetWindowData(closedWindow, SCREEN_MIRROR_WINDOW_DATA_KEY)) {
						break;
					}
				}
				extern SDL_Window* window; // This is the debugger window
				if (event.window.windowID == SDL_GetWindowID(emulator.window)) {
					emulator.Shutdown();
					std::exit(0);
				} else if (window && event.window.windowID == SDL_GetWindowID(window)) {
					std::exit(0);
				}
				break;
			}
			case SDL_WINDOWEVENT_RESIZED:
				break;
			}
			break;
#if defined(__ANDROID__) || defined(__IOS__)
		case SDL_FINGERDOWN:
		case SDL_FINGERUP:
		case SDL_FINGERMOTION:
			touchTranslator.HandleEvent(event, wid, hei);
			break;
#else
		case SDL_MOUSEBUTTONDOWN:
		case SDL_MOUSEBUTTONUP:
		case SDL_MOUSEMOTION:
#endif
#ifdef __IOS__
		case SDL_DROPFILE:
			// Already fully handled above (before this switch), together
			// with Quick Action taps -- see the comment there.
			break;
#endif
		case SDL_KEYDOWN:
		case SDL_KEYUP:
		case SDL_TEXTINPUT:
		case SDL_MOUSEWHEEL:
#ifdef SINGLE_WINDOW
			ProcessImGuiEvent(event);
			if (ImGui::GetIO().WantCaptureMouse) {
				break;
			}
#else
			if (!no_dbg)
				if (guiCreated && eventWindowId != 0 && window && eventWindowId == SDL_GetWindowID(window)) {
					ProcessImGuiEvent(event);
					break;
				}
#endif
			[[fallthrough]];
		default:
			emulator.UIEvent(event);
			break;
		}
	}
	running = false;
	if (t3.joinable()) {
		t3.join();
	}
	if (bg_txt) {
		SDL_DestroyTexture(bg_txt);
	}
#ifdef __IOS__
	{
		std::string nextModel = TakePendingShortcutModel();
		if (!nextModel.empty()) {
			// A Home Screen shortcut asked for a different model while this
			// one was running (see the unified check near the top of the
			// loop above) -- loop back to the top of while(true) with the
			// new model already set, instead of falling through to
			// sui_loop() or exiting.
			argv_map["model"] = std::move(nextModel);
			continue;
		}
	}
#endif
	break;
	}

#ifdef ENABLE_SENTRY
	sentry_close();
#endif
  DiscordRPC::Shutdown();
	return 0;
}

#ifdef __IOS__
#include <chrono>
#include <thread>
#include <atomic>

static std::atomic<bool> is_in_background(false);
static std::thread* background_timer_thread = nullptr;
static std::atomic<bool> exit_timer_thread(false);

// ---- iOS File/Folder Dialog Callbacks ----
// These C functions are called by IOSNativeBridge.mm (Objective-C side)
// and bridge into the SystemDialogs C++ callback system used by the engine.
#include "Ext/SysDialog.h"
#include <vector>

extern "C" void onFileSelected(const char* path, const unsigned char* data, int dataLength) {
    if (SystemDialogs::fileOpenCallback) {
        // Write the received data to a temp file, then pass the path to the callback
        std::filesystem::path tempDir = std::filesystem::temp_directory_path() / "casioemu_ios_tmp";
        std::error_code ec;
        std::filesystem::create_directories(tempDir, ec);
        if (ec) return;
        std::filesystem::path fileName = std::filesystem::path(path).filename();
        std::filesystem::path tempPath = tempDir / fileName;
        {
            std::ofstream f(tempPath, std::ios::binary);
            if (f) f.write(reinterpret_cast<const char*>(data), dataLength);
        }
        auto cb = SystemDialogs::fileOpenCallback;
        SystemDialogs::fileOpenCallback = nullptr;
        cb(tempPath);
    }
}

extern "C" void onFileSaved(const char* path) {
    if (SystemDialogs::fileSaveCallback) {
        auto cb = SystemDialogs::fileSaveCallback;
        SystemDialogs::fileSaveCallback = nullptr;
        cb(std::filesystem::path(path));
    }
}

extern "C" void onFolderSelected(const char* path) {
    if (SystemDialogs::folderOpenCallback) {
        auto cb = SystemDialogs::folderOpenCallback;
        SystemDialogs::folderOpenCallback = nullptr;
        cb(std::filesystem::path(path));
    }
}

extern "C" void onFolderSaved(const char* path) {
    if (SystemDialogs::folderSaveCallback) {
        auto cb = SystemDialogs::folderSaveCallback;
        SystemDialogs::folderSaveCallback = nullptr;
        cb(std::filesystem::path(path));
    }
}

extern "C" void onImportFailed() {
    // Cancel: clear all pending callbacks gracefully
    SystemDialogs::fileOpenCallback = nullptr;
    SystemDialogs::folderOpenCallback = nullptr;
    SystemDialogs::fileSaveCallback = nullptr;
    SystemDialogs::folderSaveCallback = nullptr;
}

extern "C" void onExportFailed() {
    SystemDialogs::fileSaveCallback = nullptr;
    SystemDialogs::folderSaveCallback = nullptr;
}
// ---- End iOS Callbacks ----

extern "C" void onAppCreate() {
}

extern "C" void onAppResume() {
    is_in_background.store(false);
}

extern "C" void onAppPause() {
}

extern "C" void onAppBackground() {
    is_in_background.store(true);
    if (background_timer_thread) {
        exit_timer_thread.store(true);
        background_timer_thread->join();
        delete background_timer_thread;
        background_timer_thread = nullptr;
    }
    
    exit_timer_thread.store(false);
    background_timer_thread = new std::thread([]() {
        for (int i = 0; i < 300; ++i) { // 5 minutes
            if (exit_timer_thread.load()) return;
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!is_in_background.load()) return;
        }
        
        if (is_in_background.load() && !exit_timer_thread.load()) {
            exit(0);
        }
    });
}

extern "C" void onAppForeground() {
    is_in_background.store(false);
    if (background_timer_thread) {
        exit_timer_thread.store(true);
        background_timer_thread->join();
        delete background_timer_thread;
        background_timer_thread = nullptr;
    }
}

extern "C" void onAppTerminate() {
}
#endif
