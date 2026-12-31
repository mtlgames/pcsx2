// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+
//
// pcsx2-headless: Qt-free, windowless, scriptable PS2 QA runner for translate-retro-game.
// Supports native route playback (zero Lua overhead) and embedded Lua 5.4 scripting with
// EE/IOP memory, registers, JIT exec/read/write hooks, GS VRAM dump, fast PNG screenshots,
// path-based .p2s savestates, and isolated per-run 8 MB .ps2 memory cards.
// --play opens the same core in a window for a person: sound, normal speed, their pad and keys (human QA sessions).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#endif

#include <zlib.h>

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

#include "fmt/format.h"

#include "common/Assertions.h"
#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/MemorySettingsInterface.h"
#include "common/Path.h"
#include "common/ProgressCallback.h"
#include "common/StringUtil.h"
#include "common/WindowInfo.h"

#include "pcsx2/PrecompiledHeader.h"

#include "pcsx2/Achievements.h"
#include "pcsx2/CDVD/CDVD.h"
#include "pcsx2/DebugTools/Breakpoints.h"
#include "pcsx2/DebugTools/DebugInterface.h"
#include "pcsx2/GS.h"
#include "pcsx2/GS/GS.h"
#include "pcsx2/GS/Renderers/Common/GSDevice.h"
#include "pcsx2/Host.h"
#include "pcsx2/ImGui/FullscreenUI.h"
#include "pcsx2/ImGui/ImGuiFullscreen.h"
#include "pcsx2/ImGui/ImGuiManager.h"
#include "pcsx2/Input/InputManager.h"
#include "pcsx2/INISettingsInterface.h"
#include "pcsx2/IopMem.h"
#include "pcsx2/MTGS.h"
#include "pcsx2/Memory.h"
#include "pcsx2/R3000A.h"
#include "pcsx2/R5900.h"
#include "pcsx2/SIO/Memcard/MemoryCardFile.h"
#include "pcsx2/SIO/Pad/Pad.h"
#include "pcsx2/SIO/Pad/PadDualshock2.h"
#include "pcsx2/SIO/Sio.h"
#include "pcsx2/VMManager.h"

#include "svnrev.h"

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Fast single-call zlib-level-1 RGB PNG writer (no libpng row overhead)
// ---------------------------------------------------------------------------
static void WriteBE32(std::vector<u8>& dst, u32 v)
{
	dst.push_back(static_cast<u8>((v >> 24) & 0xFF));
	dst.push_back(static_cast<u8>((v >> 16) & 0xFF));
	dst.push_back(static_cast<u8>((v >> 8) & 0xFF));
	dst.push_back(static_cast<u8>(v & 0xFF));
}

static void WritePNGChunk(std::vector<u8>& dst, const char type[4], const u8* data, size_t len)
{
	WriteBE32(dst, static_cast<u32>(len));
	const size_t type_pos = dst.size();
	dst.insert(dst.end(), reinterpret_cast<const u8*>(type), reinterpret_cast<const u8*>(type) + 4);
	if (len > 0)
		dst.insert(dst.end(), data, data + len);
	uLong crc = crc32(0L, Z_NULL, 0);
	crc = crc32(crc, dst.data() + type_pos, static_cast<uInt>(4 + len));
	WriteBE32(dst, static_cast<u32>(crc));
}

static bool WriteRGBAPixelsToPNG(const std::string& path, u32 w, u32 h, const std::vector<u32>& pixels)
{
	if (w == 0 || h == 0 || pixels.size() < static_cast<size_t>(w) * h)
	{
		// Display off -> 1x1 black pixel so smoke check treats it as blank
		w = 1;
		h = 1;
	}

	const size_t stride = 1 + static_cast<size_t>(w) * 3;
	std::vector<u8> raw(stride * h, 0);
	if (!pixels.empty() && pixels.size() >= static_cast<size_t>(w) * h)
	{
		for (u32 y = 0; y < h; y++)
		{
			u8* row = raw.data() + y * stride;
			row[0] = 0; // filter None
			u8* dst = row + 1;
			const u32* src = pixels.data() + static_cast<size_t>(y) * w;
			for (u32 x = 0; x < w; x++)
			{
				const u32 p = src[x];
				dst[0] = static_cast<u8>(p & 0xFF);
				dst[1] = static_cast<u8>((p >> 8) & 0xFF);
				dst[2] = static_cast<u8>((p >> 16) & 0xFF);
				dst += 3;
			}
		}
	}

	uLongf zlen = compressBound(static_cast<uLong>(raw.size()));
	std::vector<u8> zbuf(zlen);
	if (compress2(zbuf.data(), &zlen, raw.data(), static_cast<uLong>(raw.size()), 1) != Z_OK)
		return false;
	zbuf.resize(zlen);

	std::vector<u8> png;
	png.reserve(64 + zbuf.size());
	static constexpr u8 SIG[8] = {137, 80, 78, 71, 13, 10, 26, 10};
	png.insert(png.end(), SIG, SIG + 8);

	std::vector<u8> ihdr;
	ihdr.reserve(13);
	WriteBE32(ihdr, w);
	WriteBE32(ihdr, h);
	ihdr.push_back(8); // bit depth
	ihdr.push_back(2); // RGB
	ihdr.push_back(0);
	ihdr.push_back(0);
	ihdr.push_back(0);
	WritePNGChunk(png, "IHDR", ihdr.data(), ihdr.size());
	WritePNGChunk(png, "IDAT", zbuf.data(), zbuf.size());
	WritePNGChunk(png, "IEND", nullptr, 0);

	std::ofstream f(fs::u8path(path), std::ios::binary | std::ios::trunc);
	if (!f)
		return false;
	f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
	return f.good();
}

// ---------------------------------------------------------------------------
// Global runner state
// ---------------------------------------------------------------------------
struct PadState
{
	u32 digital_mask = 0; // bit index = PadDualshock2::Inputs (0..15)
	float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
};

struct RouteStep
{
	u64 frames = 0;
	PadState pad;
};

struct Config
{
	std::string rom;
	std::string out_dir;
	std::string bios_path;
	std::string memcard_in;
	std::string lua_script;
	std::string route_file;
	std::string state_in;
	std::string state_out;
	std::string renderer = "sw";
	std::string mash_key = "cross";
	u64 frames = 0;
	u64 shot_every = 0;
	u64 state_every = 0;
	u64 mash_period = 0;
	u64 mash_hold = 6;
	int sw_threads = 2;
	int timeout_sec = 0;
	bool apply_aspect = true;
	bool fastboot = true;
	bool verbose = false;
	bool play = false;
	bool pause_unfocused = false;
	std::string ini_path;
	std::set<u64> shots;
};

static MemorySettingsInterface s_settings;
static Config s_cfg;
static std::vector<RouteStep> s_route;
static size_t s_route_idx = 0;
static u64 s_route_rem = 0;
static u64 s_frame = 0;
static s64 s_mash_at = -1000000;
static u64 s_mash_n = 0;
static PadState s_mash_pad;
static PadState s_current_pad;
static bool s_state_loaded = false;
static bool s_stopping = false;
static std::atomic<int> s_exit_code{0};
static std::atomic<bool> s_done{false};
static std::ofstream s_log_file;

// Lua state (owned exclusively by the CPU thread)
static lua_State* s_L = nullptr;
static std::vector<int> s_lua_frame_refs;

struct LuaExecHook
{
	BreakPointCpu cpu;
	u32 addr;
	int fn_ref;
};

struct LuaMemHook
{
	BreakPointCpu cpu;
	u32 lo;
	u32 hi;
	bool on_read;
	bool on_write;
	int fn_ref;
};

static std::vector<LuaExecHook> s_lua_exec_hooks;
static std::vector<LuaMemHook> s_lua_mem_hooks;

// ---------------------------------------------------------------------------
// Button parsing & pad application
// ---------------------------------------------------------------------------
static int LookupButton(std::string_view name)
{
	std::string s(name);
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (s == "up") return PadDualshock2::PAD_UP;
	if (s == "right") return PadDualshock2::PAD_RIGHT;
	if (s == "down") return PadDualshock2::PAD_DOWN;
	if (s == "left") return PadDualshock2::PAD_LEFT;
	if (s == "triangle") return PadDualshock2::PAD_TRIANGLE;
	if (s == "circle") return PadDualshock2::PAD_CIRCLE;
	if (s == "cross") return PadDualshock2::PAD_CROSS;
	if (s == "square") return PadDualshock2::PAD_SQUARE;
	if (s == "select") return PadDualshock2::PAD_SELECT;
	if (s == "start") return PadDualshock2::PAD_START;
	if (s == "l1") return PadDualshock2::PAD_L1;
	if (s == "l2") return PadDualshock2::PAD_L2;
	if (s == "r1") return PadDualshock2::PAD_R1;
	if (s == "r2") return PadDualshock2::PAD_R2;
	if (s == "l3") return PadDualshock2::PAD_L3;
	if (s == "r3") return PadDualshock2::PAD_R3;
	return -1;
}

static bool ParseButtonSpec(std::string_view spec, PadState& out, std::string& err)
{
	out = PadState{};
	if (spec.empty() || spec == "-")
		return true;
	size_t pos = 0;
	while (pos < spec.size())
	{
		size_t plus = spec.find('+', pos);
		std::string_view tok = (plus == std::string_view::npos) ? spec.substr(pos) : spec.substr(pos, plus - pos);
		pos = (plus == std::string_view::npos) ? spec.size() : plus + 1;
		if (tok.empty())
			continue;
		size_t eq = tok.find('=');
		if (eq != std::string_view::npos)
		{
			std::string k(tok.substr(0, eq));
			std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			float v = std::strtof(std::string(tok.substr(eq + 1)).c_str(), nullptr);
			v = std::clamp(v, -1.0f, 1.0f);
			if (k == "lx") out.lx = v;
			else if (k == "ly") out.ly = v;
			else if (k == "rx") out.rx = v;
			else if (k == "ry") out.ry = v;
			else { err = fmt::format("unknown analog axis '{}'", k); return false; }
			continue;
		}
		int b = LookupButton(tok);
		if (b < 0)
		{
			err = fmt::format("unknown PS2 button '{}'", tok);
			return false;
		}
		out.digital_mask |= (1u << b);
	}
	return true;
}

static void ApplyPadState(const PadState& ps)
{
	for (u32 b = 0; b <= PadDualshock2::PAD_R3; b++)
	{
		const float val = ((ps.digital_mask >> b) & 1u) ? 1.0f : 0.0f;
		Pad::SetControllerState(0, b, val);
	}
	Pad::SetControllerState(0, PadDualshock2::PAD_L_LEFT, ps.lx < 0.0f ? -ps.lx : 0.0f);
	Pad::SetControllerState(0, PadDualshock2::PAD_L_RIGHT, ps.lx > 0.0f ? ps.lx : 0.0f);
	Pad::SetControllerState(0, PadDualshock2::PAD_L_UP, ps.ly < 0.0f ? -ps.ly : 0.0f);
	Pad::SetControllerState(0, PadDualshock2::PAD_L_DOWN, ps.ly > 0.0f ? ps.ly : 0.0f);
	Pad::SetControllerState(0, PadDualshock2::PAD_R_LEFT, ps.rx < 0.0f ? -ps.rx : 0.0f);
	Pad::SetControllerState(0, PadDualshock2::PAD_R_RIGHT, ps.rx > 0.0f ? ps.rx : 0.0f);
	Pad::SetControllerState(0, PadDualshock2::PAD_R_UP, ps.ry < 0.0f ? -ps.ry : 0.0f);
	Pad::SetControllerState(0, PadDualshock2::PAD_R_DOWN, ps.ry > 0.0f ? ps.ry : 0.0f);
}

// The inverse of ParseButtonSpec: what a route line or set_input() needs to repeat this pad state exactly.
static std::string FormatPadState(const PadState& ps)
{
	static constexpr const char* NAMES[] = {"up", "right", "down", "left", "triangle", "circle", "cross", "square",
		"select", "start", "l1", "l2", "r1", "r2", "l3", "r3"};
	static_assert(std::size(NAMES) == PadDualshock2::PAD_R3 + 1);
	std::string out;
	for (u32 b = 0; b < std::size(NAMES); b++)
	{
		if ((ps.digital_mask >> b) & 1u)
			out += (out.empty() ? "" : "+") + std::string(NAMES[b]);
	}
	for (const auto& [name, v] : {std::pair{"lx", ps.lx}, {"ly", ps.ly}, {"rx", ps.rx}, {"ry", ps.ry}})
	{
		if (v != 0.0f)
			out += fmt::format("{}{}={:.2f}", out.empty() ? "" : "+", name, v);
	}
	return out.empty() ? "-" : out;
}

static bool TakeScreenshotPNG(const std::string& path, bool apply_aspect)
{
	u32 w = 0, h = 0;
	std::vector<u32> pixels;
	MTGS::SaveMemorySnapshot(0, 0, apply_aspect, true, &w, &h, &pixels);
	return WriteRGBAPixelsToPNG(path, w, h, pixels);
}

static bool SaveStateSync(const std::string& path, std::string* err_out = nullptr)
{
	std::string save_err;
	VMManager::SaveState(path.c_str(), false, false, [&save_err](const std::string& e) { save_err = e; });
	VMManager::WaitForSaveStateFlush();
	if (!save_err.empty())
	{
		if (err_out) *err_out = save_err;
		return false;
	}
	return true;
}

static bool LoadStateSync(const std::string& path, std::string* err_out = nullptr)
{
	Error err;
	if (!VMManager::LoadState(path.c_str(), &err))
	{
		if (err_out) *err_out = err.GetDescription();
		return false;
	}
	return true;
}

static void StopVMWithCode(int code)
{
	if (!s_stopping)
	{
		s_stopping = true;
		s_exit_code.store(code);
		VMManager::SetState(VMState::Stopping);
	}
}

// ---------------------------------------------------------------------------
// --play: a Win32 window, the player's own pad and keys, sound, normal speed (Lua drives the rest)
// ---------------------------------------------------------------------------
// Host input lands in s_host_pad and is applied to the emulated pad once per frame, rounded to what a route line can
// hold. The game therefore never sees input that a headless replay of the route can't repeat.
// shortcut: buttons are fully pressed or not pressed, add pressures to the route format if a game needs them.
static std::array<float, PadDualshock2::LENGTH> s_host_pad{};
static float s_stick_scale = 1.0f;
static float s_stick_deadzone = 0.0f;
static float s_button_deadzone = 0.0f;
static int s_invert_l = 0;
static int s_invert_r = 0;
static bool s_focus_paused = false;

static void OnHostPadInput(u32 pad_index, u32 bind_index, float value)
{
	if (pad_index == 0 && bind_index < s_host_pad.size())
		s_host_pad[bind_index] = value;
}

static PadState HostPadState()
{
	PadState ps;
	for (u32 b = 0; b <= PadDualshock2::PAD_R3; b++)
	{
		if (s_host_pad[b] > std::max(s_button_deadzone, 0.12f)) // XInput's trigger threshold: resting triggers drift
			ps.digital_mask |= (1u << b);
	}
	auto stick = [](u32 left, u32 right, u32 up, u32 down, int invert, float& out_x, float& out_y) {
		const float x = s_host_pad[right] - s_host_pad[left];
		const float y = s_host_pad[down] - s_host_pad[up];
		if (std::hypot(x, y) <= s_stick_deadzone)
			return;
		auto axis = [](float v, bool inv) {
			const long hundredths = std::lround(std::clamp(v * s_stick_scale, -1.0f, 1.0f) * 100.0f);
			return static_cast<float>(inv ? -hundredths : hundredths) / 100.0f;
		};
		out_x = axis(x, (invert & 1) != 0);
		out_y = axis(y, (invert & 2) != 0);
	};
	stick(PadDualshock2::PAD_L_LEFT, PadDualshock2::PAD_L_RIGHT, PadDualshock2::PAD_L_UP, PadDualshock2::PAD_L_DOWN,
		s_invert_l, ps.lx, ps.ly);
	stick(PadDualshock2::PAD_R_LEFT, PadDualshock2::PAD_R_RIGHT, PadDualshock2::PAD_R_UP, PadDualshock2::PAD_R_DOWN,
		s_invert_r, ps.rx, ps.ry);
	return ps;
}

// PCSX2's keyboard binding names (pcsx2-qt/QtKeyCodes.cpp) -> window keys. 0 when unknown.
static constexpr u32 KEY_NUMPAD_ENTER = 0x100 | 0x0D; // same virtual key as Return, told apart by its extended bit
static u32 LookupKey(std::string_view name)
{
#ifdef _WIN32
	static constexpr std::pair<const char*, u32> NAMES[] = {{"Escape", VK_ESCAPE}, {"Tab", VK_TAB},
		{"Backspace", VK_BACK}, {"Return", VK_RETURN}, {"Enter", KEY_NUMPAD_ENTER}, {"Insert", VK_INSERT},
		{"Delete", VK_DELETE}, {"Pause", VK_PAUSE}, {"Print", VK_SNAPSHOT}, {"Clear", VK_CLEAR}, {"Home", VK_HOME},
		{"End", VK_END}, {"Left", VK_LEFT}, {"Up", VK_UP}, {"Right", VK_RIGHT}, {"Down", VK_DOWN},
		{"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT}, {"Shift", VK_SHIFT}, {"Control", VK_CONTROL}, {"Alt", VK_MENU},
		{"Meta", VK_LWIN}, {"CapsLock", VK_CAPITAL}, {"NumLock", VK_NUMLOCK}, {"ScrollLock", VK_SCROLL},
		{"Menu", VK_APPS}, {"Space", VK_SPACE}, {"Semicolon", VK_OEM_1}, {"Colon", VK_OEM_1}, {"Equal", VK_OEM_PLUS},
		{"Plus", VK_OEM_PLUS}, {"Comma", VK_OEM_COMMA}, {"Minus", VK_OEM_MINUS}, {"Period", VK_OEM_PERIOD},
		{"Slash", VK_OEM_2}, {"QuoteLeft", VK_OEM_3}, {"BracketLeft", VK_OEM_4}, {"Backslash", VK_OEM_5},
		{"BracketRight", VK_OEM_6}, {"Apostrophe", VK_OEM_7}, {"NumpadPlus", VK_ADD}, {"NumpadMinus", VK_SUBTRACT},
		{"NumpadAsterisk", VK_MULTIPLY}, {"NumpadSlash", VK_DIVIDE}, {"NumpadPeriod", VK_DECIMAL},
		{"NumpadEnter", KEY_NUMPAD_ENTER}};
	for (const auto& [key, vk] : NAMES)
	{
		if (StringUtil::compareNoCase(name, key))
			return vk;
	}
	if (name.size() == 1 && std::isalnum(static_cast<unsigned char>(name[0])))
		return static_cast<u32>(std::toupper(static_cast<unsigned char>(name[0])));
	if (name.size() == 7 && StringUtil::StartsWithNoCase(name, "Numpad") && std::isdigit(static_cast<unsigned char>(name[6])))
		return VK_NUMPAD0 + (name[6] - '0');
	if (name.size() > 1 && (name[0] == 'F' || name[0] == 'f'))
	{
		const std::optional<u32> n = StringUtil::FromChars<u32>(name.substr(1));
		if (n.has_value() && *n >= 1 && *n <= 24)
			return VK_F1 + *n - 1;
	}
#endif
	return 0;
}

#ifdef _WIN32
static std::atomic<HWND> s_hwnd{nullptr};
static std::thread s_window_thread; // its own message loop: a paused or stalled VM never freezes the window
static std::mutex s_window_mutex;
static std::vector<std::pair<u32, bool>> s_key_events; // guarded by s_window_mutex
static std::set<u32> s_keys_seen; // CPU thread: pressed since Lua last asked, so a tap between frames counts
static std::set<u32> s_keys_down; // CPU thread
static std::atomic<bool> s_window_focused{false};
static std::atomic<bool> s_window_closed{false};
static std::atomic<u32> s_window_size{0}; // width << 16 | height, 0 when applied

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		case WM_KEYDOWN:
		case WM_KEYUP:
		case WM_SYSKEYDOWN:
		case WM_SYSKEYUP:
		{
			const bool down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
			const u32 key = (wParam == VK_RETURN && (lParam & (1 << 24))) ? KEY_NUMPAD_ENTER : static_cast<u32>(wParam);
			if (!down || !(lParam & (1 << 30))) // bit 30: auto-repeat
			{
				std::lock_guard lock(s_window_mutex);
				s_key_events.emplace_back(key, down);
			}
			if (wParam == VK_F4 && msg == WM_SYSKEYDOWN)
				break; // Alt+F4 closes the window
			return 0; // no menu activation on Alt or F10
		}
		case WM_SETFOCUS:
			s_window_focused = true;
			return 0;
		case WM_KILLFOCUS:
		{
			std::lock_guard lock(s_window_mutex);
			s_key_events.emplace_back(0, false); // the key-up goes to another window: release everything
			s_window_focused = false;
			return 0;
		}
		case WM_SIZE:
			if (wParam != SIZE_MINIMIZED)
				s_window_size = (static_cast<u32>(LOWORD(lParam)) << 16) | HIWORD(lParam);
			return 0;
		case WM_ERASEBKGND:
			return 1;
		case WM_CLOSE:
			s_window_closed = true; // the CPU thread stops the VM, then DestroyPlayWindow() runs
			return 0;
		case WM_APP:
			DestroyWindow(hwnd);
			return 0;
		case WM_DESTROY:
			PostQuitMessage(0);
			return 0;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static bool CreatePlayWindow()
{
	static std::atomic<bool> ready{false}; // static: the thread still touches it (notify) after wait() returns
	s_window_thread = std::thread([]() {
		SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		WNDCLASSEXW wc = {};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = WndProc;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		wc.lpszClassName = L"PCSX2QAPlay";
		RegisterClassExW(&wc);
		const UINT dpi = GetDpiForSystem();
		RECT rc = {0, 0, MulDiv(960, dpi, 96), MulDiv(720, dpi, 96)};
		AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
		const HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"PCSX2 QA", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
			CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
		s_hwnd = hwnd;
		if (hwnd)
			ShowWindow(hwnd, SW_SHOWNOACTIVATE); // whoever started the session decides when it takes the focus
		ready = true;
		ready.notify_one();
		MSG msg;
		while (hwnd && GetMessageW(&msg, nullptr, 0, 0) > 0)
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	});
	ready.wait(false);
	return s_hwnd.load() != nullptr;
}

static void DestroyPlayWindow()
{
	if (const HWND hwnd = s_hwnd.exchange(nullptr))
		PostMessageW(hwnd, WM_APP, 0, 0);
	if (s_window_thread.joinable())
		s_window_thread.join();
}

static void SetPlayTitle(const std::string& title)
{
	if (const HWND hwnd = s_hwnd.load())
		SetWindowTextW(hwnd, StringUtil::UTF8StringToWideString(title).c_str());
}

static void DrainWindowEvents()
{
	std::vector<std::pair<u32, bool>> events;
	{
		std::lock_guard lock(s_window_mutex);
		events.swap(s_key_events);
	}
	for (const auto& [key, down] : events)
	{
		if (key == 0)
		{
			s_keys_down.clear();
			InputManager::ClearBindStateFromSource(InputManager::MakeHostKeyboardKey(0));
			continue;
		}
		if (down)
		{
			s_keys_down.insert(key);
			s_keys_seen.insert(key);
		}
		else
		{
			s_keys_down.erase(key);
		}
		InputManager::InvokeEvents(InputManager::MakeHostKeyboardKey(key), down ? 1.0f : 0.0f);
	}
	if (const u32 size = s_window_size.exchange(0))
		MTGS::ResizeDisplayWindow(size >> 16, size & 0xFFFF, 1.0f);
	if (s_window_closed)
		StopVMWithCode(0);
}

static bool TakeKey(u32 key)
{
	return s_keys_seen.erase(key) > 0 || s_keys_down.count(key) > 0;
}

static bool PlayUnfocused() { return s_cfg.pause_unfocused && !s_window_focused; }

static std::optional<WindowInfo> PlayWindowInfo()
{
	const HWND hwnd = s_hwnd.load();
	if (!hwnd)
		return std::nullopt;
	RECT rc = {};
	GetClientRect(hwnd, &rc);
	WindowInfo wi;
	wi.type = WindowInfo::Type::Win32;
	wi.window_handle = hwnd;
	wi.surface_width = static_cast<u32>(std::max<LONG>(rc.right, 1));
	wi.surface_height = static_cast<u32>(std::max<LONG>(rc.bottom, 1));
	wi.surface_scale = 1.0f;
	return wi;
}
#else
static bool CreatePlayWindow() { return false; }
static void DestroyPlayWindow() {}
static void SetPlayTitle(const std::string&) {}
static void DrainWindowEvents() {}
static bool TakeKey(u32) { return false; }
static bool PlayUnfocused() { return false; }
static std::optional<WindowInfo> PlayWindowInfo() { return std::nullopt; }
#endif

// Start of a frame: the player's input for it.
static void PlayFrame()
{
	DrainWindowEvents();
	if (s_stopping)
		return;
	InputManager::PollSources();
	s_current_pad = HostPadState();
	if (PlayUnfocused() && VMManager::GetState() == VMState::Running)
	{
		s_focus_paused = true;
		VMManager::SetPaused(true);
	}
}

// Paused: by the player's TogglePause key, or because another window (the note prompt) has the focus.
static void PlayPaused()
{
	DrainWindowEvents();
	if (s_stopping)
		return;
	VMManager::IdlePollUpdate();
	if (s_focus_paused && !PlayUnfocused())
	{
		s_focus_paused = false;
		VMManager::SetPaused(false);
		return;
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// The player's PCSX2.ini: pad, sources, sound, and the hotkeys that don't change what a replay sees. Everything else
// stays at pcsx2-headless's settings, so a replay runs on the machine that was played.
static bool LoadPlaySettings()
{
	static constexpr const char* PAD = "Pad1";
	std::vector<std::pair<std::string, std::string>> hotkeys = {
		{"HoldTurbo", "Keyboard/Period"}, {"ToggleTurbo", "Keyboard/Tab"}, {"TogglePause", "Keyboard/Space"}};
	if (!s_cfg.ini_path.empty())
	{
		INISettingsInterface ini(s_cfg.ini_path);
		if (!ini.Load())
		{
			std::fprintf(stderr, "Can't read --ini %s\n", s_cfg.ini_path.c_str());
			return false;
		}
		for (const char* section : {PAD, "InputSources", "SPU2/Output"})
		{
			const auto items = ini.GetKeyValueList(section);
			if (!items.empty())
				s_settings.SetKeyValueList(section, items);
		}
		for (auto& [key, binding] : hotkeys)
			binding = ini.GetStringValue("Hotkeys", key.c_str(), binding.c_str());
	}
	s_settings.ClearSection("Hotkeys");
	for (const auto& [key, binding] : hotkeys)
	{
		if (!binding.empty())
			s_settings.SetStringValue("Hotkeys", key.c_str(), binding.c_str());
	}

	// No controller mapped: the first one plugged in works next to the keyboard, in the usual layout.
	const Pad::ControllerInfo* info = Pad::GetControllerInfo(Pad::ControllerType::DualShock2);
	bool controller = false;
	for (const InputBindingInfo& bi : info->bindings)
	{
		for (const std::string& b : s_settings.GetStringList(PAD, bi.name))
			controller |= !StringUtil::StartsWithNoCase(b, "Keyboard") && !StringUtil::StartsWithNoCase(b, "Pointer");
	}
	if (!controller)
	{
		static constexpr std::pair<const char*, const char*> SDL[] = {{"Up", "DPadUp"}, {"Right", "DPadRight"},
			{"Down", "DPadDown"}, {"Left", "DPadLeft"}, {"Triangle", "FaceNorth"}, {"Circle", "FaceEast"},
			{"Cross", "FaceSouth"}, {"Square", "FaceWest"}, {"Select", "Back"}, {"Start", "Start"},
			{"L1", "LeftShoulder"}, {"L2", "+LeftTrigger"}, {"R1", "RightShoulder"}, {"R2", "+RightTrigger"},
			{"L3", "LeftStick"}, {"R3", "RightStick"}, {"LUp", "-LeftY"}, {"LRight", "+LeftX"}, {"LDown", "+LeftY"},
			{"LLeft", "-LeftX"}, {"RUp", "-RightY"}, {"RRight", "+RightX"}, {"RDown", "+RightY"}, {"RLeft", "-RightX"}};
		for (const auto& [bind, name] : SDL)
			s_settings.AddToStringList(PAD, bind, fmt::format("SDL-0/{}", name).c_str());
	}

	// The emulated pad keeps the replay's settings; HostPadState() applies the player's.
	s_stick_scale = s_settings.GetFloatValue(PAD, "AxisScale", Pad::DEFAULT_STICK_SCALE) / Pad::DEFAULT_STICK_SCALE;
	s_stick_deadzone = s_settings.GetFloatValue(PAD, "Deadzone", Pad::DEFAULT_STICK_DEADZONE);
	s_button_deadzone = s_settings.GetFloatValue(PAD, "ButtonDeadzone", Pad::DEFAULT_BUTTON_DEADZONE);
	s_invert_l = s_settings.GetIntValue(PAD, "InvertL", 0);
	s_invert_r = s_settings.GetIntValue(PAD, "InvertR", 0);
	for (const char* key : {"AxisScale", "Deadzone", "ButtonDeadzone", "InvertL", "InvertR", "UseDiagonalScaleCorrection",
			 "PressureModifier"})
		s_settings.DeleteValue(PAD, key);
	return true;
}

// ---------------------------------------------------------------------------
// .cue -> .bin resolver (PCSX2 core expects .bin/.iso/.chd directly)
// ---------------------------------------------------------------------------
static std::string ResolveCueIfNeeded(const std::string& rom_path)
{
	if (!StringUtil::EndsWithNoCase(rom_path, ".cue"))
		return rom_path;
	std::ifstream f(fs::u8path(rom_path));
	if (!f)
		return rom_path;
	std::string line;
	while (std::getline(f, line))
	{
		std::string_view sv = StringUtil::StripWhitespace(line);
		if (sv.size() > 5 && StringUtil::StartsWithNoCase(sv, "FILE "))
		{
			std::string_view rest = StringUtil::StripWhitespace(sv.substr(5));
			std::string target;
			if (!rest.empty() && rest.front() == '"')
			{
				size_t endq = rest.find('"', 1);
				if (endq != std::string_view::npos)
					target = std::string(rest.substr(1, endq - 1));
			}
			else
			{
				size_t sp = rest.find(' ');
				target = std::string(sp == std::string_view::npos ? rest : rest.substr(0, sp));
			}
			if (!target.empty())
			{
				fs::path p = fs::u8path(target);
				if (p.is_relative())
					p = fs::u8path(rom_path).parent_path() / p;
				auto u8 = p.u8string();
				return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
			}
		}
	}
	return rom_path;
}

// ---------------------------------------------------------------------------
// Lua 5.4 bindings (`pcsx2.*`)
// ---------------------------------------------------------------------------
static int LookupEEReg(std::string_view name)
{
	static const char* const kNames[32] = {
		"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
		"t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
		"s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
		"t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"
	};
	std::string s(name);
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (s == "s8") return 30;
	for (int i = 0; i < 32; i++)
		if (s == kNames[i])
			return i;
	if (s.size() >= 2 && s[0] == 'r')
	{
		char* end = nullptr;
		long idx = std::strtol(s.c_str() + 1, &end, 10);
		if (end && *end == '\0' && idx >= 0 && idx < 32)
			return static_cast<int>(idx);
	}
	return -1;
}

static BreakPointCpu ParseCpuArg(lua_State* L, int idx)
{
	if (lua_isnoneornil(L, idx))
		return BREAKPOINT_EE;
	const char* s = luaL_checkstring(L, idx);
	if (StringUtil::Strcasecmp(s, "iop") == 0)
		return BREAKPOINT_IOP;
	return BREAKPOINT_EE;
}

static void HandleLuaError(lua_State* L)
{
	const char* msg = lua_tostring(L, -1);
	std::fprintf(stderr, "Lua error: %s\n", msg ? msg : "(unknown)");
	std::fflush(stderr);
	lua_pop(L, 1);
	StopVMWithCode(2);
}

static int l_on_frame(lua_State* L)
{
	luaL_checktype(L, 1, LUA_TFUNCTION);
	lua_pushvalue(L, 1);
	s_lua_frame_refs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
	return 0;
}

static int l_set_input(lua_State* L)
{
	PadState ps;
	if (lua_isstring(L, 1))
	{
		std::string err;
		if (!ParseButtonSpec(lua_tostring(L, 1), ps, err))
			return luaL_error(L, "%s", err.c_str());
	}
	else if (lua_istable(L, 1))
	{
		lua_pushnil(L);
		while (lua_next(L, 1) != 0)
		{
			if (lua_type(L, -2) == LUA_TSTRING)
			{
				const char* k = lua_tostring(L, -2);
				std::string kl(k);
				std::transform(kl.begin(), kl.end(), kl.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (kl == "lx") ps.lx = std::clamp(static_cast<float>(lua_tonumber(L, -1)), -1.0f, 1.0f);
				else if (kl == "ly") ps.ly = std::clamp(static_cast<float>(lua_tonumber(L, -1)), -1.0f, 1.0f);
				else if (kl == "rx") ps.rx = std::clamp(static_cast<float>(lua_tonumber(L, -1)), -1.0f, 1.0f);
				else if (kl == "ry") ps.ry = std::clamp(static_cast<float>(lua_tonumber(L, -1)), -1.0f, 1.0f);
				else if (lua_toboolean(L, -1))
				{
					int b = LookupButton(kl);
					if (b < 0)
						return luaL_error(L, "unknown PS2 button '%s'", k);
					ps.digital_mask |= (1u << b);
				}
			}
			lua_pop(L, 1);
		}
	}
	else if (!lua_isnoneornil(L, 1))
	{
		return luaL_argerror(L, 1, "expected table, string, or nil");
	}
	s_current_pad = ps;
	ApplyPadState(s_current_pad);
	return 0;
}

static int l_screenshot(lua_State* L)
{
	const char* path = luaL_checkstring(L, 1);
	bool aspect = lua_isnoneornil(L, 2) ? s_cfg.apply_aspect : (lua_toboolean(L, 2) != 0);
	lua_pushboolean(L, TakeScreenshotPNG(path, aspect) ? 1 : 0);
	return 1;
}

static int l_save_state(lua_State* L)
{
	const char* path = luaL_checkstring(L, 1);
	// PCSX2 refuses states for 5 s after a memory card write, as a state without its card can lose a save. A session
	// keeps the card with each state (copy_memcard), and people report what they see on the save screen.
	if (s_cfg.play)
		MemcardBusy::ClearBusy();
	if (lua_toboolean(L, 2)) // zip and write on a thread: the game doesn't stop for it (--play rewind states)
	{
		VMManager::SaveState(path, true, false, [p = std::string(path)](const std::string& e) {
			std::fprintf(stderr, "save_state %s: %s\n", p.c_str(), e.c_str());
		});
		return 0;
	}
	std::string err;
	if (!SaveStateSync(path, &err))
		return luaL_error(L, "save_state failed: %s", err.c_str());
	std::fflush(nullptr); // the memory card file, for whoever copies it with the state
	lua_pushboolean(L, 1);
	return 1;
}

static int l_load_state(lua_State* L)
{
	const char* path = luaL_checkstring(L, 1);
	std::string err;
	if (!LoadStateSync(path, &err))
		return luaL_error(L, "load_state failed: %s", err.c_str());
	lua_pushboolean(L, 1);
	return 1;
}

static int l_read8(lua_State* L)  { lua_pushinteger(L, r5900Debug.Read8(static_cast<u32>(luaL_checkinteger(L, 1)))); return 1; }
static int l_read16(lua_State* L) { lua_pushinteger(L, r5900Debug.Read16(static_cast<u32>(luaL_checkinteger(L, 1)))); return 1; }
static int l_read32(lua_State* L) { lua_pushinteger(L, r5900Debug.Read32(static_cast<u32>(luaL_checkinteger(L, 1)))); return 1; }
static int l_read64(lua_State* L) { lua_pushinteger(L, static_cast<lua_Integer>(r5900Debug.Read64(static_cast<u32>(luaL_checkinteger(L, 1))))); return 1; }

static int l_write8(lua_State* L)  { r5900Debug.Write8(static_cast<u32>(luaL_checkinteger(L, 1)), static_cast<u8>(luaL_checkinteger(L, 2))); return 0; }
static int l_write16(lua_State* L) { r5900Debug.Write16(static_cast<u32>(luaL_checkinteger(L, 1)), static_cast<u16>(luaL_checkinteger(L, 2))); return 0; }
static int l_write32(lua_State* L) { r5900Debug.Write32(static_cast<u32>(luaL_checkinteger(L, 1)), static_cast<u32>(luaL_checkinteger(L, 2))); return 0; }
static int l_write64(lua_State* L) { r5900Debug.Write64(static_cast<u32>(luaL_checkinteger(L, 1)), static_cast<u64>(luaL_checkinteger(L, 2))); return 0; }

static int l_read_bytes(lua_State* L)
{
	const u32 addr = static_cast<u32>(luaL_checkinteger(L, 1));
	const u32 len = static_cast<u32>(luaL_checkinteger(L, 2));
	std::vector<u8> buf(len);
	r5900Debug.ReadBytes(addr, buf.data(), len);
	lua_pushlstring(L, reinterpret_cast<const char*>(buf.data()), len);
	return 1;
}

static int l_write_bytes(lua_State* L)
{
	const u32 addr = static_cast<u32>(luaL_checkinteger(L, 1));
	size_t len = 0;
	const char* data = luaL_checklstring(L, 2, &len);
	r5900Debug.WriteBytes(addr, data, static_cast<u32>(len));
	return 0;
}

static int l_read_iop8(lua_State* L)  { lua_pushinteger(L, r3000Debug.Read8(static_cast<u32>(luaL_checkinteger(L, 1)))); return 1; }
static int l_read_iop16(lua_State* L) { lua_pushinteger(L, r3000Debug.Read16(static_cast<u32>(luaL_checkinteger(L, 1)))); return 1; }
static int l_read_iop32(lua_State* L) { lua_pushinteger(L, r3000Debug.Read32(static_cast<u32>(luaL_checkinteger(L, 1)))); return 1; }
static int l_write_iop8(lua_State* L)  { r3000Debug.Write8(static_cast<u32>(luaL_checkinteger(L, 1)), static_cast<u8>(luaL_checkinteger(L, 2))); return 0; }
static int l_write_iop16(lua_State* L) { r3000Debug.Write16(static_cast<u32>(luaL_checkinteger(L, 1)), static_cast<u16>(luaL_checkinteger(L, 2))); return 0; }
static int l_write_iop32(lua_State* L) { r3000Debug.Write32(static_cast<u32>(luaL_checkinteger(L, 1)), static_cast<u32>(luaL_checkinteger(L, 2))); return 0; }

static int l_dump_ram(lua_State* L)
{
	const char* path = luaL_checkstring(L, 1);
	if (!eeMem)
		return luaL_error(L, "EE RAM not initialized");
	std::ofstream f(fs::u8path(path), std::ios::binary | std::ios::trunc);
	if (!f)
		return luaL_error(L, "cannot open %s", path);
	f.write(reinterpret_cast<const char*>(eeMem->Main), Ps2MemSize::ExposedRam);
	lua_pushboolean(L, f.good() ? 1 : 0);
	return 1;
}

static int l_dump_iop_ram(lua_State* L)
{
	const char* path = luaL_checkstring(L, 1);
	if (!iopMem)
		return luaL_error(L, "IOP RAM not initialized");
	std::ofstream f(fs::u8path(path), std::ios::binary | std::ios::trunc);
	if (!f)
		return luaL_error(L, "cannot open %s", path);
	f.write(reinterpret_cast<const char*>(iopMem->Main), Ps2MemSize::ExposedIopRam);
	lua_pushboolean(L, f.good() ? 1 : 0);
	return 1;
}

static int l_dump_vram(lua_State* L)
{
	const char* path = luaL_checkstring(L, 1);
	std::vector<u8> vram;
	bool ok = false;
	MTGS::RunOnGSThread([&vram, &ok]() { ok = GSDumpLocalMemory(vram); });
	MTGS::WaitGS(false, false, false);
	if (!ok)
		return luaL_error(L, "GS VRAM dump failed");
	std::ofstream f(fs::u8path(path), std::ios::binary | std::ios::trunc);
	if (!f)
		return luaL_error(L, "cannot open %s", path);
	f.write(reinterpret_cast<const char*>(vram.data()), static_cast<std::streamsize>(vram.size()));
	lua_pushboolean(L, f.good() ? 1 : 0);
	return 1;
}

static int l_pc(lua_State* L)
{
	BreakPointCpu cpu = ParseCpuArg(L, 1);
	lua_pushinteger(L, cpu == BREAKPOINT_IOP ? r3000Debug.getPC() : r5900Debug.getPC());
	return 1;
}

static int l_get_reg(lua_State* L)
{
	const char* name = luaL_checkstring(L, 1);
	BreakPointCpu cpu = ParseCpuArg(L, 2);
	if (StringUtil::Strcasecmp(name, "pc") == 0)
	{
		lua_pushinteger(L, cpu == BREAKPOINT_IOP ? r3000Debug.getPC() : r5900Debug.getPC());
		return 1;
	}
	if (StringUtil::Strcasecmp(name, "lo") == 0)
	{
		lua_pushinteger(L, static_cast<lua_Integer>(cpu == BREAKPOINT_IOP ? r3000Debug.getLO()._u64[0] : r5900Debug.getLO()._u64[0]));
		return 1;
	}
	if (StringUtil::Strcasecmp(name, "hi") == 0)
	{
		lua_pushinteger(L, static_cast<lua_Integer>(cpu == BREAKPOINT_IOP ? r3000Debug.getHI()._u64[0] : r5900Debug.getHI()._u64[0]));
		return 1;
	}
	int reg = LookupEEReg(name);
	if (reg < 0)
		return luaL_error(L, "unknown MIPS register '%s'", name);
	if (cpu == BREAKPOINT_IOP)
		lua_pushinteger(L, r3000Debug.getRegister(IOPCAT_GPR, reg)._u32[0]);
	else
		lua_pushinteger(L, static_cast<lua_Integer>(r5900Debug.getRegister(EECAT_GPR, reg)._u64[0]));
	return 1;
}

static int l_set_reg(lua_State* L)
{
	const char* name = luaL_checkstring(L, 1);
	const u64 val = static_cast<u64>(luaL_checkinteger(L, 2));
	BreakPointCpu cpu = ParseCpuArg(L, 3);
	if (StringUtil::Strcasecmp(name, "pc") == 0)
	{
		if (cpu == BREAKPOINT_IOP) r3000Debug.setPc(static_cast<u32>(val));
		else r5900Debug.setPc(static_cast<u32>(val));
		return 0;
	}
	int reg = LookupEEReg(name);
	if (reg < 0)
		return luaL_error(L, "unknown MIPS register '%s'", name);
	u128 v{};
	v._u64[0] = val;
	if (cpu == BREAKPOINT_IOP)
		r3000Debug.setRegister(IOPCAT_GPR, reg, v);
	else
		r5900Debug.setRegister(EECAT_GPR, reg, v);
	return 0;
}

static int l_on_exec(lua_State* L)
{
	const u32 addr = static_cast<u32>(luaL_checkinteger(L, 1));
	luaL_checktype(L, 2, LUA_TFUNCTION);
	const BreakPointCpu cpu = ParseCpuArg(L, 3);
	const u32 std_addr = (cpu == BREAKPOINT_EE) ? standardizeBreakpointAddress(addr) : addr;
	lua_pushvalue(L, 2);
	int ref = luaL_ref(L, LUA_REGISTRYINDEX);
	s_lua_exec_hooks.push_back({cpu, std_addr, ref});
	CBreakPoints::AddBreakPoint(cpu, std_addr, false, true, false);
	return 0;
}

static int AddLuaMemHook(lua_State* L, bool on_read, bool on_write)
{
	const u32 lo = static_cast<u32>(luaL_checkinteger(L, 1));
	const u32 hi = static_cast<u32>(luaL_checkinteger(L, 2));
	luaL_checktype(L, 3, LUA_TFUNCTION);
	const BreakPointCpu cpu = ParseCpuArg(L, 4);
	if (hi < lo)
		return luaL_error(L, "mem hook range hi < lo");
	const u32 start = (cpu == BREAKPOINT_EE) ? standardizeBreakpointAddress(lo) : lo;
	const u32 end = (cpu == BREAKPOINT_EE) ? standardizeBreakpointAddress(hi) + 1 : hi + 1;
	lua_pushvalue(L, 3);
	int ref = luaL_ref(L, LUA_REGISTRYINDEX);
	s_lua_mem_hooks.push_back({cpu, start, end, on_read, on_write, ref});
	const MemCheckCondition cond = (on_read && on_write) ? MEMCHECK_READWRITE
		: (on_write ? MEMCHECK_WRITE : MEMCHECK_READ);
	CBreakPoints::AddMemCheck(cpu, start, end, cond, MEMCHECK_BREAK);
	return 0;
}

static int l_on_read(lua_State* L)  { return AddLuaMemHook(L, true, false); }
static int l_on_write(lua_State* L) { return AddLuaMemHook(L, false, true); }

static int l_clear_hooks(lua_State* L)
{
	for (auto& h : s_lua_exec_hooks) luaL_unref(L, LUA_REGISTRYINDEX, h.fn_ref);
	for (auto& h : s_lua_mem_hooks) luaL_unref(L, LUA_REGISTRYINDEX, h.fn_ref);
	s_lua_exec_hooks.clear();
	s_lua_mem_hooks.clear();
	CBreakPoints::ClearAllBreakPoints();
	CBreakPoints::ClearAllMemChecks();
	return 0;
}

static int l_quit(lua_State* L)
{
	const int code = static_cast<int>(luaL_optinteger(L, 1, 0));
	StopVMWithCode(code);
	return 0;
}

static int l_frame(lua_State* L)  { lua_pushinteger(L, static_cast<lua_Integer>(s_frame)); return 1; }
static int l_serial(lua_State* L) { std::string s = VMManager::GetDiscSerial(); lua_pushlstring(L, s.data(), s.size()); return 1; }
static int l_crc(lua_State* L)    { lua_pushinteger(L, VMManager::GetDiscCRC()); return 1; }

// The Slot 1 card as the game has written it so far. A state loaded with any other card gets the card pulled out and
// put back (a second without one); PCSX2 compares a checksum that it stores in the file only when it closes it.
static int l_copy_memcard(lua_State* L)
{
	const fs::path dst = fs::u8path(luaL_checkstring(L, 1));
	std::error_code ec;
	std::fflush(nullptr);
	fs::copy_file(fs::u8path(Path::Combine(s_cfg.out_dir, "memcard1.ps2")), dst, fs::copy_options::overwrite_existing, ec);
	const u64 checksum = FileMcd_GetCRC(0, 0);
	std::fstream f(dst, std::ios::binary | std::ios::in | std::ios::out);
	f.seekp(0x210); // FileMemoryCard::m_chkaddr
	f.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
	f.close();
	if (ec || !f)
		return luaL_error(L, "copy_memcard failed: %s", ec ? ec.message().c_str() : "write error");
	return 0;
}

static int l_input(lua_State* L)
{
	const std::string s = FormatPadState(s_current_pad);
	lua_pushlstring(L, s.data(), s.size());
	return 1;
}

static int l_key(lua_State* L)
{
	const char* name = luaL_checkstring(L, 1);
	const u32 key = LookupKey(name);
	if (!key)
		return luaL_error(L, "unknown key '%s' (PCSX2 names: PageDown, F9, Insert, A...)", name);
	lua_pushboolean(L, TakeKey(key));
	return 1;
}

static int l_set_title(lua_State* L)
{
	SetPlayTitle(luaL_checkstring(L, 1));
	return 0;
}

static bool InitLua(const std::string& script_path)
{
	s_L = luaL_newstate();
	if (!s_L)
		return false;
	luaL_openlibs(s_L);

	static const luaL_Reg kFuncs[] = {
		{"on_frame", l_on_frame},
		{"set_input", l_set_input},
		{"screenshot", l_screenshot},
		{"save_state", l_save_state},
		{"load_state", l_load_state},
		{"read8", l_read8},
		{"read16", l_read16},
		{"read32", l_read32},
		{"read64", l_read64},
		{"write8", l_write8},
		{"write16", l_write16},
		{"write32", l_write32},
		{"write64", l_write64},
		{"read_bytes", l_read_bytes},
		{"write_bytes", l_write_bytes},
		{"read_iop8", l_read_iop8},
		{"read_iop16", l_read_iop16},
		{"read_iop32", l_read_iop32},
		{"write_iop8", l_write_iop8},
		{"write_iop16", l_write_iop16},
		{"write_iop32", l_write_iop32},
		{"dump_ram", l_dump_ram},
		{"dump_iop_ram", l_dump_iop_ram},
		{"dump_vram", l_dump_vram},
		{"pc", l_pc},
		{"get_reg", l_get_reg},
		{"set_reg", l_set_reg},
		{"on_exec", l_on_exec},
		{"on_read", l_on_read},
		{"on_write", l_on_write},
		{"clear_hooks", l_clear_hooks},
		{"quit", l_quit},
		{"frame", l_frame},
		{"serial", l_serial},
		{"crc", l_crc},
		{"copy_memcard", l_copy_memcard},
		{"input", l_input},
		{"key", l_key},
		{"set_title", l_set_title},
		{nullptr, nullptr}
	};

	luaL_newlib(s_L, kFuncs);
	lua_setglobal(s_L, "pcsx2");

	CBreakPoints::SetExecHookCallback([](BreakPointCpu cpu, u32 addr) -> bool {
		if (!s_L || s_stopping)
			return true;
		const u32 std_addr = (cpu == BREAKPOINT_EE) ? standardizeBreakpointAddress(addr) : addr;
		bool handled = false;
		// Snapshot refs so a hook can safely add/clear hooks
		const size_t n = s_lua_exec_hooks.size();
		for (size_t i = 0; i < n && !s_stopping; i++)
		{
			if (s_lua_exec_hooks[i].cpu == cpu && s_lua_exec_hooks[i].addr == std_addr)
			{
				handled = true;
				lua_rawgeti(s_L, LUA_REGISTRYINDEX, s_lua_exec_hooks[i].fn_ref);
				lua_pushinteger(s_L, addr);
				if (lua_pcall(s_L, 1, 0, 0) != LUA_OK)
					HandleLuaError(s_L);
			}
		}
		return handled;
	});

	CBreakPoints::SetMemHookCallback([](BreakPointCpu cpu, u32 addr, u32 size, bool write, u32 pc) -> bool {
		if (!s_L || s_stopping)
			return true;
		const u32 std_addr = (cpu == BREAKPOINT_EE) ? standardizeBreakpointAddress(addr) : addr;
		bool handled = false;
		const size_t n = s_lua_mem_hooks.size();
		for (size_t i = 0; i < n && !s_stopping; i++)
		{
			const auto& h = s_lua_mem_hooks[i];
			if (h.cpu == cpu && ((write && h.on_write) || (!write && h.on_read)) &&
				std_addr < h.hi && h.lo < std_addr + size)
			{
				handled = true;
				lua_rawgeti(s_L, LUA_REGISTRYINDEX, h.fn_ref);
				lua_pushinteger(s_L, std_addr);
				lua_pushinteger(s_L, size);
				lua_pushinteger(s_L, pc);
				if (lua_pcall(s_L, 3, 0, 0) != LUA_OK)
					HandleLuaError(s_L);
			}
		}
		return handled;
	});

	if (luaL_dofile(s_L, script_path.c_str()) != LUA_OK)
	{
		HandleLuaError(s_L);
		return false;
	}
	return !s_stopping;
}

static void ShutdownLua()
{
	CBreakPoints::SetExecHookCallback(nullptr);
	CBreakPoints::SetMemHookCallback(nullptr);
	CBreakPoints::ClearAllBreakPoints();
	CBreakPoints::ClearAllMemChecks();
	s_lua_exec_hooks.clear();
	s_lua_mem_hooks.clear();
	s_lua_frame_refs.clear();
	if (s_L)
	{
		lua_close(s_L);
		s_L = nullptr;
	}
}

// ---------------------------------------------------------------------------
// Native route runner (runs on CPU thread in Host::PumpMessagesOnCPUThread)
// ---------------------------------------------------------------------------
static bool IsMashing(u64 n)
{
	if (static_cast<s64>(n) - s_mash_at >= static_cast<s64>(s_cfg.mash_period + (s_mash_n % 4)))
	{
		s_mash_at = static_cast<s64>(n);
		s_mash_n++;
	}
	return (static_cast<s64>(n) - s_mash_at) < static_cast<s64>(s_cfg.mash_hold);
}

static void OnFrameNative()
{
	if (s_stopping)
		return;

	if (!s_state_loaded && !s_cfg.state_in.empty())
	{
		s_state_loaded = true;
		std::string err;
		if (!LoadStateSync(s_cfg.state_in, &err))
		{
			std::fprintf(stderr, "Failed to load state '%s': %s\n", s_cfg.state_in.c_str(), err.c_str());
			StopVMWithCode(2);
			return;
		}
	}

	s_frame++;
	const u64 n = s_frame;

	// Advance route or mash
	if (s_route_idx < s_route.size())
	{
		ApplyPadState(s_route[s_route_idx].pad);
		if (s_route_rem > 0)
			s_route_rem--;
		if (s_route_rem == 0)
		{
			s_route_idx++;
			if (s_route_idx < s_route.size())
				s_route_rem = s_route[s_route_idx].frames;
		}
	}
	else if (s_cfg.mash_period > 0 && IsMashing(n))
	{
		ApplyPadState(s_mash_pad);
	}
	else
	{
		ApplyPadState(PadState{});
	}

	if ((s_cfg.shot_every > 0 && (n % s_cfg.shot_every) == 0) || s_cfg.shots.count(n) > 0)
	{
		const std::string p = Path::Combine(s_cfg.out_dir, fmt::format("f{:06}.png", n));
		TakeScreenshotPNG(p, s_cfg.apply_aspect);
	}

	if (s_cfg.state_every > 0 && (n % s_cfg.state_every) == 0)
	{
		const std::string p = Path::Combine(s_cfg.out_dir, fmt::format("s{:06}.p2s", n));
		SaveStateSync(p);
	}

	const bool route_done = (s_route_idx >= s_route.size());
	const bool end_reached = (s_cfg.frames > 0) ? (n >= s_cfg.frames) : route_done;
	if (end_reached)
	{
		TakeScreenshotPNG(Path::Combine(s_cfg.out_dir, "final.png"), s_cfg.apply_aspect);
		if (s_log_file.is_open())
		{
			s_log_file << "final frame " << n << "\n";
			s_log_file.flush();
		}
		if (!s_cfg.state_out.empty())
		{
			std::string err;
			if (!SaveStateSync(s_cfg.state_out, &err))
			{
				std::fprintf(stderr, "Failed to save state '%s': %s\n", s_cfg.state_out.c_str(), err.c_str());
				StopVMWithCode(2);
				return;
			}
		}
		StopVMWithCode(0);
	}
}

static void OnFrameLua()
{
	if (!s_L || s_stopping)
		return;
	if (s_cfg.play)
	{
		PlayFrame();
		if (s_stopping)
			return;
	}
	s_frame++;
	// Re-apply held pad state every frame
	ApplyPadState(s_current_pad);
	const size_t count = s_lua_frame_refs.size();
	for (size_t i = 0; i < count && !s_stopping; i++)
	{
		lua_rawgeti(s_L, LUA_REGISTRYINDEX, s_lua_frame_refs[i]);
		lua_pushinteger(s_L, static_cast<lua_Integer>(s_frame));
		if (lua_pcall(s_L, 1, 0, 0) != LUA_OK)
			HandleLuaError(s_L);
	}
}

// ---------------------------------------------------------------------------
// PCSX2 Host interface (surfaceless, Qt-free, audio-free)
// ---------------------------------------------------------------------------
void Host::CommitBaseSettingChanges() {}
void Host::LoadSettings(SettingsInterface& si, std::unique_lock<std::mutex>& lock) {}
void Host::CheckForSettingsChanges(const Pcsx2Config& old_config) {}
bool Host::RequestResetSettings(bool, bool, bool, bool, bool) { return false; }
void Host::SetDefaultUISettings(SettingsInterface&) {}
bool Host::LocaleCircleConfirm() { return true; }
std::unique_ptr<ProgressCallback> Host::CreateHostProgressCallback() { return ProgressCallback::CreateNullProgressCallback(); }
void Host::ReportInfoAsync(const std::string_view title, const std::string_view message)
{
	if (s_cfg.verbose)
		std::fprintf(stderr, "[INFO] %.*s: %.*s\n", static_cast<int>(title.size()), title.data(), static_cast<int>(message.size()), message.data());
}
void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
	std::fprintf(stderr, "[ERROR] %.*s: %.*s\n", static_cast<int>(title.size()), title.data(), static_cast<int>(message.size()), message.data());
}
void Host::OpenURL(const std::string_view) {}
bool Host::CopyTextToClipboard(const std::string_view) { return false; }
std::string Host::GetTextFromClipboard() { return {}; }
void Host::BeginTextInput() {}
void Host::EndTextInput() {}
std::optional<WindowInfo> Host::GetTopLevelWindowInfo()
{
	if (auto play = PlayWindowInfo())
		return play;
	WindowInfo wi;
	wi.type = WindowInfo::Type::Surfaceless;
	return wi;
}
void Host::OnInputDeviceConnected(const std::string_view, const std::string_view) {}
void Host::OnInputDeviceDisconnected(const InputBindingKey, const std::string_view) {}
void Host::SetMouseMode(bool, bool) {}
void Host::SetMouseLock(bool) {}
std::optional<WindowInfo> Host::AcquireRenderWindow(bool)
{
	if (auto play = PlayWindowInfo())
		return play;
	WindowInfo wi;
	wi.type = WindowInfo::Type::Surfaceless;
	return wi;
}
void Host::ReleaseRenderWindow() {}
void Host::BeginPresentFrame() {}
void Host::RequestResizeHostDisplay(s32, s32) {}
void Host::OnVMStarting() {}
void Host::OnVMStarted() {}
void Host::OnVMDestroyed() {}
void Host::OnVMPaused() {}
void Host::OnVMResumed() {}
void Host::OnGameChanged(const std::string&, const std::string&, const std::string&, const std::string&, u32, u32) {}
void Host::OnPerformanceMetricsUpdated() {}
void Host::OnSaveStateLoading(const std::string_view) {}
void Host::OnSaveStateLoaded(const std::string_view, bool) {}
void Host::OnSaveStateSaved(const std::string_view) {}
void Host::RunOnCPUThread(std::function<void()> function, bool) { if (function) function(); }
void Host::RefreshGameListAsync(bool) {}
void Host::CancelGameListRefresh() {}
void Host::OnGameListFavoriteChanged(const std::string&) {}
void Host::OnGameSettingsChanged(const std::string&) {}
bool Host::IsFullscreen() { return false; }
void Host::SetFullscreen(bool) {}
void Host::OnCaptureStarted(const std::string&) {}
void Host::OnCaptureStopped() {}
void Host::RequestExitApplication(bool) { StopVMWithCode(0); }
void Host::RequestExitBigPicture() {}
void Host::RequestVMShutdown(bool, bool, bool) { StopVMWithCode(0); }
void Host::OnAchievementsLoginSuccess(const char*, u32, u32, u32) {}
void Host::OnAchievementsLoginRequested(Achievements::LoginRequestReason) {}
void Host::OnAchievementsHardcoreModeChanged(bool) {}
void Host::OnAchievementsRefreshed() {}
bool Host::InBatchMode() { return true; }
bool Host::InNoGUIMode() { return true; }
bool Host::ShouldPreferHostFileSelector() { return false; }
void Host::OpenHostFileSelectorAsync(std::string_view, bool, FileSelectorCallback cb, FileSelectorFilters, std::string_view) { cb({}); }
int Host::LocaleSensitiveCompare(std::string_view lhs, std::string_view rhs)
{
	const int res = std::strncmp(lhs.data(), rhs.data(), std::min(lhs.size(), rhs.size()));
	if (res != 0) return res;
	return lhs.size() > rhs.size() ? 1 : (lhs.size() < rhs.size() ? -1 : 0);
}
void Host::PumpMessagesOnCPUThread()
{
	if (!s_cfg.lua_script.empty())
		OnFrameLua();
	else
		OnFrameNative();
}
s32 Host::Internal::GetTranslatedStringImpl(const std::string_view, const std::string_view msg, char* tbuf, size_t tbuf_space)
{
	if (msg.size() > tbuf_space)
		return -1;
	if (!msg.empty())
		std::memcpy(tbuf, msg.data(), msg.size());
	return static_cast<s32>(msg.size());
}
std::string Host::TranslatePluralToString(const char*, const char* msg, const char*, int count)
{
	std::string ret(msg ? msg : "");
	const std::string c = std::to_string(count);
	for (size_t pos = 0; (pos = ret.find("%n", pos)) != std::string::npos;)
	{
		ret.replace(pos, 2, c);
		pos += c.size();
	}
	return ret;
}
std::optional<u32> InputManager::ConvertHostKeyboardStringToCode(const std::string_view str)
{
	const u32 key = LookupKey(str);
	return key ? std::optional<u32>(key) : std::nullopt;
}
std::optional<std::string> InputManager::ConvertHostKeyboardCodeToString(u32) { return std::nullopt; }
const char* InputManager::ConvertHostKeyboardCodeToIcon(u32) { return nullptr; }

BEGIN_HOTKEY_LIST(g_host_hotkeys)
END_HOTKEY_LIST()

// ---------------------------------------------------------------------------
// CLI & Initialization
// ---------------------------------------------------------------------------
static void PrintHelp(const char* prog)
{
	std::fprintf(stderr,
		"pcsx2-headless (agent-qa) %s\n"
		"Usage:\n"
		"  %s ROM --out DIR --bios FILE [options]\n\n"
		"Options:\n"
		"  --out DIR          Output directory (shots, log.txt, isolated memcard1.ps2)\n"
		"  --bios FILE        Path to PS2 BIOS image (4 MB .bin)\n"
		"  --memcard FILE     Seed Slot 1 memory card from FILE (copied into --out)\n"
		"  --saves DIR        Alias: directory containing memcard1.ps2 (optional)\n"
		"  --lua SCRIPT       Run Lua 5.4 script (overrides native route driver)\n"
		"  --route FILE       Route file ('FRAMES BUTTONS' lines)\n"
		"  --frames N         Total frames to run\n"
		"  --shots a,b,c      Comma-separated frame numbers to screenshot\n"
		"  --shot-every N     Screenshot every N frames\n"
		"  --state-in FILE    Load .p2s savestate on frame 0\n"
		"  --state-out FILE   Save .p2s savestate at run end\n"
		"  --state-every N    Save DIR/sNNNNNN.p2s every N frames\n"
		"  --mash N           Press --mash-key every N frames after route ends\n"
		"  --mash-hold N      Frames to hold each mash press (default 6)\n"
		"  --mash-key KEY     Button to mash (default cross)\n"
		"  --renderer NAME    sw (default), dx11, dx12, vulkan\n"
		"  --sw-threads N     Software renderer extra threads (default 2)\n"
		"  --raw-aspect       Save uncorrected internal resolution pixels\n"
		"  --slowboot         Boot through BIOS logo instead of fastboot\n"
		"  --timeout SEC      Wall-clock timeout in seconds (exit 124)\n"
		"  --play             Play in a window: sound, normal speed, your pad and keys (needs --lua; Windows)\n"
		"  --ini FILE         --play: take pad bindings, sound and turbo/pause keys from this PCSX2.ini\n"
		"  --pause-unfocused  --play: pause while another window has the focus\n"
		"  --verbose          Print PCSX2 info logs to stderr\n"
		"  --help             Show this help\n",
		GIT_REV, prog);
}

static bool LoadRouteFile(const std::string& path)
{
	std::ifstream f(fs::u8path(path));
	if (!f)
	{
		std::fprintf(stderr, "Cannot open route file: %s\n", path.c_str());
		return false;
	}
	std::string line;
	int lineno = 0;
	while (std::getline(f, line))
	{
		lineno++;
		size_t hash = line.find('#');
		if (hash != std::string::npos)
			line.resize(hash);
		std::istringstream iss(line);
		u64 frames = 0;
		std::string spec;
		if (!(iss >> frames >> spec))
			continue;
		RouteStep step;
		step.frames = frames;
		std::string err;
		if (!ParseButtonSpec(spec, step.pad, err))
		{
			std::fprintf(stderr, "Route %s:%d: %s\n", path.c_str(), lineno, err.c_str());
			return false;
		}
		if (frames > 0)
			s_route.push_back(step);
	}
	if (!s_route.empty())
		s_route_rem = s_route[0].frames;
	return true;
}

static bool ParseArgs(int argc, char* argv[])
{
	for (int i = 1; i < argc; i++)
	{
		const std::string_view a(argv[i]);
		auto need = [&](const char* flag) -> const char* {
			if (i + 1 >= argc)
			{
				std::fprintf(stderr, "Missing argument for %s\n", flag);
				return nullptr;
			}
			return argv[++i];
		};

		if (a == "--help" || a == "-h" || a == "-help") { PrintHelp(argv[0]); std::exit(0); }
		else if (a == "--out") { if (auto v = need("--out")) s_cfg.out_dir = v; else return false; }
		else if (a == "--bios") { if (auto v = need("--bios")) s_cfg.bios_path = v; else return false; }
		else if (a == "--memcard") { if (auto v = need("--memcard")) s_cfg.memcard_in = v; else return false; }
		else if (a == "--saves") { if (auto v = need("--saves")) { (void)v; } else return false; }
		else if (a == "--lua") { if (auto v = need("--lua")) s_cfg.lua_script = v; else return false; }
		else if (a == "--route") { if (auto v = need("--route")) s_cfg.route_file = v; else return false; }
		else if (a == "--frames") { if (auto v = need("--frames")) s_cfg.frames = std::strtoull(v, nullptr, 10); else return false; }
		else if (a == "--shot-every") { if (auto v = need("--shot-every")) s_cfg.shot_every = std::strtoull(v, nullptr, 10); else return false; }
		else if (a == "--state-in") { if (auto v = need("--state-in")) s_cfg.state_in = v; else return false; }
		else if (a == "--state-out") { if (auto v = need("--state-out")) s_cfg.state_out = v; else return false; }
		else if (a == "--state-every") { if (auto v = need("--state-every")) s_cfg.state_every = std::strtoull(v, nullptr, 10); else return false; }
		else if (a == "--mash") { if (auto v = need("--mash")) s_cfg.mash_period = std::strtoull(v, nullptr, 10); else return false; }
		else if (a == "--mash-hold") { if (auto v = need("--mash-hold")) s_cfg.mash_hold = std::strtoull(v, nullptr, 10); else return false; }
		else if (a == "--mash-key") { if (auto v = need("--mash-key")) s_cfg.mash_key = v; else return false; }
		else if (a == "--renderer") { if (auto v = need("--renderer")) s_cfg.renderer = v; else return false; }
		else if (a == "--sw-threads") { if (auto v = need("--sw-threads")) s_cfg.sw_threads = std::atoi(v); else return false; }
		else if (a == "--timeout") { if (auto v = need("--timeout")) s_cfg.timeout_sec = std::atoi(v); else return false; }
		else if (a == "--shots")
		{
			const char* v = need("--shots");
			if (!v) return false;
			for (auto tok : StringUtil::SplitString(v, ','))
			{
				tok = StringUtil::StripWhitespace(tok);
				if (!tok.empty())
					s_cfg.shots.insert(std::strtoull(std::string(tok).c_str(), nullptr, 10));
			}
		}
		else if (a == "--raw-aspect") { s_cfg.apply_aspect = false; }
		else if (a == "--slowboot") { s_cfg.fastboot = false; }
		else if (a == "--verbose") { s_cfg.verbose = true; }
		else if (a == "--play") { s_cfg.play = true; }
		else if (a == "--pause-unfocused") { s_cfg.pause_unfocused = true; }
		else if (a == "--ini") { if (auto v = need("--ini")) s_cfg.ini_path = v; else return false; }
		else if (a == "--debugger" || a == "--interp") { /* accepted for emu.py parity */ }
		else if (!a.empty() && a[0] == '-')
		{
			std::fprintf(stderr, "Unknown flag: %.*s\n", static_cast<int>(a.size()), a.data());
			return false;
		}
		else if (s_cfg.rom.empty())
		{
			s_cfg.rom = std::string(a);
		}
		else
		{
			std::fprintf(stderr, "Unexpected positional arg: %.*s\n", static_cast<int>(a.size()), a.data());
			return false;
		}
	}

	if (s_cfg.rom.empty() || s_cfg.out_dir.empty() || s_cfg.bios_path.empty())
	{
		std::fprintf(stderr, "Required: ROM --out DIR --bios FILE (use --help)\n");
		return false;
	}
	if (s_cfg.lua_script.empty() && s_cfg.route_file.empty() && s_cfg.frames == 0)
	{
		std::fprintf(stderr, "Give --route, --frames, or --lua\n");
		return false;
	}
	if (s_cfg.play && s_cfg.lua_script.empty())
	{
		std::fprintf(stderr, "--play needs --lua\n");
		return false;
	}
	if (!s_cfg.route_file.empty() && !LoadRouteFile(s_cfg.route_file))
		return false;
	std::string err;
	if (!ParseButtonSpec(s_cfg.mash_key, s_mash_pad, err))
	{
		std::fprintf(stderr, "Invalid --mash-key: %s\n", err.c_str());
		return false;
	}
	return true;
}

static bool InitPCSX2Config()
{
	std::error_code ec;
	fs::create_directories(fs::u8path(s_cfg.out_dir), ec);
	const std::string data_dir = Path::Combine(s_cfg.out_dir, "_pcsx2data");
	fs::create_directories(fs::u8path(data_dir), ec);

	EmuFolders::SetAppRoot();
	// Try standard resources dir, or walk up to repo bin/resources for dev builds
	if (!EmuFolders::SetResourcesDirectory())
	{
		fs::path exe_dir = fs::u8path(EmuFolders::AppRoot);
		for (int up = 0; up < 4; up++)
		{
			fs::path cand = exe_dir / "resources";
			if (fs::exists(cand / "GameIndex.yaml"))
			{
				auto u8 = cand.u8string();
				EmuFolders::Resources = std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
				break;
			}
			cand = exe_dir / "bin" / "resources";
			if (fs::exists(cand / "GameIndex.yaml"))
			{
				auto u8 = cand.u8string();
				EmuFolders::Resources = std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
				break;
			}
			exe_dir = exe_dir.parent_path();
		}
	}
	if (EmuFolders::Resources.empty())
	{
		std::fprintf(stderr, "PCSX2 resources/ folder not found beside executable\n");
		return false;
	}

	EmuConfig.CustomDataPath = data_dir;
	if (!EmuFolders::SetDataDirectory(nullptr))
		return false;

	const char* hw_err = nullptr;
	if (!VMManager::PerformEarlyHardwareChecks(&hw_err))
	{
		std::fprintf(stderr, "Hardware check failed: %s\n", hw_err ? hw_err : "unknown");
		return false;
	}

	// Load ImGui font if present (ImGuiManager expects at least one font on GS open)
	const std::string roboto = EmuFolders::GetOverridableResourcePath("fonts" FS_OSPATH_SEPARATOR_STR "Roboto-Regular.ttf");
	auto roboto_data = FileSystem::MapBinaryFileForRead(roboto.c_str());
	if (!roboto_data.empty())
	{
		std::vector<ImGuiManager::FontInfo> fonts;
		ImGuiManager::FontInfo fi{};
		fi.data = roboto_data;
		fonts.push_back(fi);
		ImGuiManager::SetFonts(std::move(fonts));
	}

	Host::Internal::SetBaseSettingsLayer(&s_settings);
	VMManager::SetDefaultSettings(s_settings, true, true, true, true, true);

	// BIOS: point EmuFolders::Bios at the BIOS's directory and set filename
	fs::path bios_p = fs::absolute(fs::u8path(s_cfg.bios_path));
	if (!fs::exists(bios_p))
	{
		std::fprintf(stderr, "BIOS not found: %s\n", s_cfg.bios_path.c_str());
		return false;
	}
	auto bios_dir_u8 = bios_p.parent_path().u8string();
	auto bios_name_u8 = bios_p.filename().u8string();
	std::string bios_dir(reinterpret_cast<const char*>(bios_dir_u8.data()), bios_dir_u8.size());
	std::string bios_name(reinterpret_cast<const char*>(bios_name_u8.data()), bios_name_u8.size());
	s_settings.SetStringValue("Folders", "Bios", bios_dir.c_str());
	s_settings.SetStringValue("Filenames", "BIOS", bios_name.c_str());

	// Isolated per-run memory card in --out/memcard1.ps2
	s_settings.SetStringValue("Folders", "MemoryCards", s_cfg.out_dir.c_str());
	s_settings.SetBoolValue("MemoryCards", "Slot1_Enable", true);
	s_settings.SetStringValue("MemoryCards", "Slot1_Filename", "memcard1.ps2");
	s_settings.SetBoolValue("MemoryCards", "Slot2_Enable", false);
	s_settings.SetStringValue("MemoryCards", "Slot2_Filename", "");

	// Renderer & headless performance settings
	GSRendererType rtype = GSRendererType::SW;
	if (StringUtil::Strcasecmp(s_cfg.renderer.c_str(), "dx11") == 0) rtype = GSRendererType::DX11;
	else if (StringUtil::Strcasecmp(s_cfg.renderer.c_str(), "dx12") == 0) rtype = GSRendererType::DX12;
	else if (StringUtil::Strcasecmp(s_cfg.renderer.c_str(), "vulkan") == 0) rtype = GSRendererType::VK;
	else if (StringUtil::Strcasecmp(s_cfg.renderer.c_str(), "sw") != 0)
	{
		std::fprintf(stderr, "Unknown renderer '%s'\n", s_cfg.renderer.c_str());
		return false;
	}
	s_settings.SetIntValue("EmuCore/GS", "Renderer", static_cast<int>(rtype));
	s_settings.SetIntValue("EmuCore/GS", "extrathreads", std::max(0, s_cfg.sw_threads));
	s_settings.SetBoolValue("EmuCore/GS", "FrameLimitEnable", false);
	s_settings.SetBoolValue("EmuCore/GS", "VsyncEnable", false);
	s_settings.SetBoolValue("EmuCore/GS", "DisableShaderCache", true);
	s_settings.SetIntValue("EmuCore/GS", "OsdMessagesPos", 0);
	s_settings.SetIntValue("EmuCore/GS", "OsdPerformancePos", 0);
	s_settings.SetBoolValue("EmuCore/GS", "OsdShowFPS", false);
	s_settings.SetBoolValue("EmuCore/GS", "OsdShowResolution", false);
	s_settings.SetBoolValue("EmuCore/GS", "OsdShowGSStats", false);

	// No audio device, no timestretch, no host input sources, clean DualShock2 on port 1
	s_settings.SetStringValue("SPU2/Output", "Backend", "Null");
	s_settings.SetStringValue("SPU2/Output", "SyncMode", "Disabled");
	s_settings.SetBoolValue("SPU2/Output", "OutputMuted", true);
	s_settings.SetBoolValue("InputSources", "SDL", false);
	s_settings.SetBoolValue("InputSources", "XInput", false);
	s_settings.SetBoolValue("InputSources", "DInput", false);
	s_settings.SetStringValue("Pad1", "Type", "DualShock2");
	if (s_cfg.play)
	{
		s_settings.SetStringValue("SPU2/Output", "Backend", "Cubeb");
		s_settings.SetStringValue("SPU2/Output", "SyncMode", "TimeStretch");
		s_settings.SetBoolValue("SPU2/Output", "OutputMuted", false);
		s_settings.SetBoolValue("InputSources", "SDL", true);
		if (!LoadPlaySettings())
			return false;
		s_settings.SetStringValue("Pad1", "Type", "DualShock2");
		InputManager::SetPadInputCallback(OnHostPadInput);
	}
	else
	{
		Pad::ClearPortBindings(s_settings, 0);
		s_settings.ClearSection("Hotkeys");
	}

	// Quiet logging unless --verbose
	s_settings.SetBoolValue("Logging", "EnableSystemConsole", false);
	s_settings.SetBoolValue("Logging", "EnableFileLogging", false);

	VMManager::Internal::LoadStartupSettings();
	VMManager::Internal::UpdateEmuFolders();

	// Prepare isolated Slot 1 memory card
	const fs::path dst_mcd = fs::u8path(Path::Combine(s_cfg.out_dir, "memcard1.ps2"));
	if (!s_cfg.memcard_in.empty())
	{
		fs::copy_file(fs::u8path(s_cfg.memcard_in), dst_mcd, fs::copy_options::overwrite_existing, ec);
		if (ec)
		{
			std::fprintf(stderr, "Failed to copy memcard '%s': %s\n", s_cfg.memcard_in.c_str(), ec.message().c_str());
			return false;
		}
	}
	else if (!fs::exists(dst_mcd))
	{
		FileMcd_CreateNewCard("memcard1.ps2", MemoryCardType::File, MemoryCardFileType::PS2_8MB);
	}

	return true;
}

static constexpr int EXIT_ASSERT = 134; // 128 + SIGABRT

// A failed emulator check (pxAssertRel, pxFailRel) opens a message box by default, which stops an unattended run.
// Exits instead of going on: the usual cause is a game reading wild pointers, which then hangs until --timeout.
static void OnAssert(const char* msg)
{
	std::fprintf(stderr, "[ASSERT] frame %llu, EE pc %08x ra %08x: %s", static_cast<unsigned long long>(s_frame),
		cpuRegs.pc, cpuRegs.GPR.n.ra.UL[0], msg);
	std::fflush(stderr);
	std::_Exit(EXIT_ASSERT);
}

#ifdef _WIN32
#define main real_main
#endif

int main(int argc, char* argv[])
{
#ifdef _WIN32
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX); // no crash or disk error boxes
#endif
	g_pxAssertHandler = OnAssert;

	if (!ParseArgs(argc, argv))
		return 2;

	if (!s_cfg.verbose)
		Log::SetConsoleOutputLevel(LOGLEVEL_NONE);
	else
		Log::SetConsoleOutputLevel(LOGLEVEL_INFO);

	if (!InitPCSX2Config())
		return 2;

	if (s_cfg.lua_script.empty())
		s_log_file.open(fs::u8path(Path::Combine(s_cfg.out_dir, "log.txt")), std::ios::trunc);

	if (s_cfg.play && !CreatePlayWindow())
	{
		std::fprintf(stderr, "--play: can't open a window (Windows only)\n");
		DestroyPlayWindow();
		return 2;
	}

	// Optional wall-clock timeout watchdog
	std::thread watchdog;
	if (s_cfg.timeout_sec > 0)
	{
		watchdog = std::thread([]() {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(s_cfg.timeout_sec);
			while (!s_done.load())
			{
				if (std::chrono::steady_clock::now() >= deadline)
				{
					std::fprintf(stderr, "pcsx2-headless: timeout after %d s\n", s_cfg.timeout_sec);
					std::fflush(stderr);
					std::_Exit(124);
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			}
		});
	}

	VMBootParameters params;
	params.filename = ResolveCueIfNeeded(s_cfg.rom);
	params.fast_boot = s_cfg.fastboot;
	params.start_unlimited = !s_cfg.play;

	int rc = 1;
	if (VMManager::Internal::CPUThreadInitialize())
	{
		VMManager::ApplySettings();
		Error boot_err;
		if (VMManager::Initialize(params, &boot_err) == VMBootResult::StartupSuccess)
		{
			bool ok = true;
			if (!s_cfg.lua_script.empty())
				ok = InitLua(s_cfg.lua_script);

			if (ok && !s_stopping)
			{
				VMManager::SetState(VMState::Running);
				VMManager::SetLimiterMode(s_cfg.play ? LimiterModeType::Nominal : LimiterModeType::Unlimited);
				for (VMState st; (st = VMManager::GetState()) == VMState::Running || (s_cfg.play && st == VMState::Paused);)
				{
					if (st == VMState::Running)
						VMManager::Execute();
					else
						PlayPaused();
				}
			}

			ShutdownLua();
			VMManager::Shutdown(false);
			rc = s_exit_code.load();
		}
		else
		{
			std::fprintf(stderr, "Failed to boot '%s': %s\n", params.filename.c_str(), boot_err.GetDescription().c_str());
			rc = 2;
		}
		VMManager::Internal::CPUThreadShutdown();
	}
	DestroyPlayWindow();

	s_done.store(true);
	if (watchdog.joinable())
		watchdog.join();
	if (s_log_file.is_open())
		s_log_file.close();

	// Clean up private PCSX2 data dir (keep memcard1.ps2, shots, log.txt)
	std::error_code ec;
	fs::remove_all(fs::u8path(Path::Combine(s_cfg.out_dir, "_pcsx2data")), ec);
	return rc;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
{
	std::vector<std::string> u8_args;
	u8_args.reserve(static_cast<size_t>(argc));
	for (int i = 0; i < argc; i++)
		u8_args.push_back(StringUtil::WideStringToUTF8String(argv[i]));

	std::vector<char*> u8_ptrs;
	u8_ptrs.reserve(u8_args.size() + 1);
	for (int i = 0; i < argc; i++)
		u8_ptrs.push_back(u8_args[i].data());
	u8_ptrs.push_back(nullptr);

	return real_main(argc, u8_ptrs.data());
}
#endif
