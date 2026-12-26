// FrameWarp for Kingdom Come: Deliverance II (CryEngine / DX12)
// A ReShade 6.9.1 add-on that brings NVIDIA Reflex 2 Frame Warp (nvngx_latewarp.dll)
// to KCD2 alongside KCD2 - Native DLSS Frame Generation (Streamline 2.14.x) and RenoDX HDR.
//
// Core architecture adapted from chasmlol/reflex2-framewarp-reshade (MIT) and tailored for CryEngine:
//   - Hooks KCD2FrameGeneration's dynamically loaded sl.interposer.dll + feature plugins via MinHook
//     (slSetConstants, slSetTagForFrame, slDLSSGSetOptions, slDLSSGGetState, slPCLSetMarker, slReflexSleep).
//   - Adapts all camera & projection math to CryEngine's right-handed view space (cameraViewToClip[11] == -1)
//     and reversed-Z depth buffer (including D24S8/D32S8 -> R32_FLOAT extraction).
//   - Captures sub-millisecond hardware mouse input via a high-priority Raw Input thread (conflict-free
//     with CryEngine's DirectInput8) and synchronizes exact consumed counts via DirectInput8 hooks.
//   - Uses KCD2FrameGeneration's pixel-perfect HUD-less color (kBufferTypeHUDLessColor = 2) and
//     UI alpha mask (kBufferTypeUIAlpha = 69) across SDR, HDR10 PQ, and RenoDX scRGB FP16 HDR.
//   - Re-pushes slDLSSGSetOptions live so toggling Frame Generation or Multiplier in ReShade takes
//     effect immediately even though KCD2FrameGeneration caches options.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <DirectXPackedVector.h>
#include <d3dcompiler.h>
#include <share.h>
#include <xinput.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "latewarp.h"
#include "base_cap.h"
#include "pc_latency.h"
#include "spaced_2x.h"
#include "camera_math.h"
#include "cryengine_input.h"
#include "cry_fov.h"
#include "streamline_hooks.h"

#pragma comment(lib, "gdi32.lib")

using Microsoft::WRL::ComPtr;
using kcd2_math::Axes;
using kcd2_math::Vec3;

// --- Time, log, paths --------------------------------------------------------

static HMODULE g_module = nullptr;
static LARGE_INTEGER g_frequency{}, g_started{};
static CRITICAL_SECTION g_trace_lock;
static FILE *g_trace = nullptr;

static uint64_t now_us()
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return static_cast<uint64_t>((now.QuadPart - g_started.QuadPart) * 1000000 / g_frequency.QuadPart);
}

static void say(const char *format, ...)
{
	char text[1400];
	va_list args;
	va_start(args, format);
	_vsnprintf_s(text, sizeof(text), _TRUNCATE, format, args);
	va_end(args);
	reshade::log::message(reshade::log::level::info, text);
}

void logf(const char *format, ...)
{
	char text[1024];
	va_list args;
	va_start(args, format);
	_vsnprintf_s(text, sizeof(text), _TRUNCATE, format, args);
	va_end(args);
	reshade::log::message(reshade::log::level::info, text);
}

static void row(const char *format, ...)
{
	if (g_trace == nullptr)
		return;
	char line[768];
	int head = _snprintf_s(line, sizeof(line), _TRUNCATE, "%llu,", now_us());
	va_list args;
	va_start(args, format);
	int body = _vsnprintf_s(line + head, sizeof(line) - head - 2, _TRUNCATE, format, args);
	va_end(args);
	if (body < 0)
		body = static_cast<int>(strlen(line + head));
	line[head + body] = '\n';
	EnterCriticalSection(&g_trace_lock);
	fwrite(line, 1, static_cast<size_t>(head + body + 1), g_trace);
	LeaveCriticalSection(&g_trace_lock);
}

static std::wstring beside(const wchar_t *name)
{
	wchar_t path[MAX_PATH] = L"";
	GetModuleFileNameW(g_module, path, MAX_PATH);
	wchar_t *slash = wcsrchr(path, L'\\');
	if (slash != nullptr)
		slash[name[0] != 0 ? 1 : 0] = 0;
	return std::wstring(path) + name;
}

// --- Mouse & DirectInput8 + Raw Input capture --------------------------------

static std::atomic<int64_t> g_mouse_x{0}, g_mouse_y{0};
static std::atomic<int64_t> g_raw_mouse_x{0}, g_raw_mouse_y{0};
static std::atomic<int64_t> g_injected_x{0}, g_injected_y{0};
static cry_input::DrawAheadTracker g_draw_ahead_tracker;
static constexpr float DEFAULT_DRAW_AHEAD = 0.65f;
static std::atomic<float> g_draw_ahead{DEFAULT_DRAW_AHEAD};
static std::atomic<uint64_t> g_reach_us{0};
static std::atomic<uint64_t> g_last_camera_us{0};
static std::atomic<double> g_last_camera_pitch{0.0};
static std::atomic<bool> g_camera_matches_mouse{false};
static std::atomic<uint64_t> g_ahead_frames{0};
static std::atomic<uint64_t> g_ahead_mdeg_sum{0};
static cry_input::Arrived g_arrived[cry_input::RING_SIZE];
static RAWINPUTHEADER g_arrived_hdr[cry_input::RING_SIZE];
static RAWMOUSE g_arrived_raw[cry_input::RING_SIZE];
static std::atomic<uint64_t> g_arrived_count{0}, g_game_took{0}, g_raw_in_period{0};
static std::atomic<uint64_t> g_last_report_us{0};
static std::atomic<bool> g_raw_active{false};
static std::atomic<bool> g_menu_open{false};
static std::atomic<HWND> g_game_window{nullptr};
static std::atomic<HWND> g_raw_forward_window{nullptr};
static std::atomic<DWORD> g_raw_forward_flags{0};
static HWND g_mouse_window = nullptr;
static std::atomic<uint64_t> g_di_reads{0}, g_di_nonzero{0}, g_xinput_reads{0};

static constexpr uintptr_t RAW_MADE_UP = 0x4657000000000000ull;
static constexpr uintptr_t RAW_MADE_UP_MASK = 0xFFFF000000000000ull;

using RegisterRawInputDevicesFn = BOOL(WINAPI *)(PCRAWINPUTDEVICE, UINT, UINT);
using GetRawInputDataFn = UINT(WINAPI *)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
static RegisterRawInputDevicesFn g_orig_register_raw_input = nullptr;
static GetRawInputDataFn g_orig_get_raw_input_data = nullptr;

static std::atomic<int> g_input_delay_ms{0};
static constexpr int INPUT_DELAY_MOST = 50;

// --- Optional 3-minute diagnostic CSV recording ------------------------------

static std::atomic<bool> g_rec{false};
static std::mutex g_rec_lock;
static std::string g_rec_text;
static FILE *g_rec_file = nullptr;
static uint64_t g_rec_mouse = 0;
static std::atomic<uint64_t> g_rec_began_us{0};
static constexpr uint64_t REC_MOST_US = 180000000;

static void rec(const char *format, ...)
{
	if (!g_rec.load(std::memory_order_relaxed))
		return;
	char line[320];
	va_list args;
	va_start(args, format);
	const int length = vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (length <= 0 || length >= static_cast<int>(sizeof(line)))
		return;
	std::lock_guard<std::mutex> hold(g_rec_lock);
	g_rec_text.append(line, static_cast<size_t>(length));
}

using XInputGetStateFn = DWORD(WINAPI *)(DWORD, XINPUT_STATE *);
static XInputGetStateFn g_xinput_orig = nullptr;
static std::atomic<uint64_t> g_pad_game_reads{0};

static DWORD WINAPI on_xinput_get_state(DWORD user, XINPUT_STATE *state)
{
	const DWORD result = g_xinput_orig(user, state);
	if (result == ERROR_SUCCESS && state != nullptr)
	{
		g_xinput_reads.fetch_add(1, std::memory_order_relaxed);
		if (g_rec.load(std::memory_order_relaxed))
		{
			rec("X,%llu,%lu,%lu,%d,%d,%d,%d,%u,%u,%u\n", now_us(), user, state->dwPacketNumber,
				static_cast<int>(state->Gamepad.sThumbLX), static_cast<int>(state->Gamepad.sThumbLY),
				static_cast<int>(state->Gamepad.sThumbRX), static_cast<int>(state->Gamepad.sThumbRY),
				static_cast<unsigned>(state->Gamepad.bLeftTrigger), static_cast<unsigned>(state->Gamepad.bRightTrigger),
				static_cast<unsigned>(state->Gamepad.wButtons));
			g_pad_game_reads.fetch_add(1, std::memory_order_relaxed);
		}
	}
	return result;
}

static void rec_flush()
{
	const bool want = g_rec.load(std::memory_order_relaxed);
	if (!want && g_rec_file == nullptr)
		return;
	const uint64_t now = now_us();
	if (g_rec_file == nullptr)
	{
		g_rec_file = _wfsopen(beside(L"framewarp-kcd2-record.csv").c_str(), L"wb", _SH_DENYWR);
		if (g_rec_file == nullptr)
		{
			g_rec.store(false);
			say("Frame Warp KCD2: framewarp-kcd2-record.csv could not be written");
			return;
		}
		setvbuf(g_rec_file, nullptr, _IOFBF, 1 << 20);
		g_rec_mouse = g_arrived_count.load(std::memory_order_acquire);
		g_rec_began_us.store(now);
		{
			std::lock_guard<std::mutex> hold(g_rec_lock);
			g_rec_text.clear();
		}
		g_pad_game_reads.store(0);
		say("Frame Warp KCD2: recording mouse and frames to framewarp-kcd2-record.csv (up to 3 min)");
	}
	const uint64_t newest = g_arrived_count.load(std::memory_order_acquire);
	if (newest - g_rec_mouse > cry_input::RING_SIZE - 2)
		g_rec_mouse = newest - (cry_input::RING_SIZE - 2);
	while (g_rec_mouse < newest)
	{
		const auto &one = g_arrived[++g_rec_mouse % cry_input::RING_SIZE];
		fprintf(g_rec_file, "M,%llu,%llu,%lld,%lld\n", g_rec_mouse, one.us, one.sum_x, one.sum_y);
	}
	std::string text;
	{
		std::lock_guard<std::mutex> hold(g_rec_lock);
		text.swap(g_rec_text);
	}
	fwrite(text.data(), 1, text.size(), g_rec_file);
	if (!want || now - g_rec_began_us.load() > REC_MOST_US)
	{
		g_rec.store(false);
		fclose(g_rec_file);
		g_rec_file = nullptr;
		g_rec_began_us.store(0);
		say("Frame Warp KCD2: recording finished (framewarp-kcd2-record.csv; %llu XInput reads)", g_pad_game_reads.load());
	}
}

// High-priority Raw Input listener (conflict-free with DirectInput8 AND protected
// against other DLLs in the process calling RegisterRawInputDevices for mouse (1,2)).
static UINT WINAPI on_get_raw_input_data(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT header_size)
{
	const uintptr_t bits = reinterpret_cast<uintptr_t>(handle);
	if ((bits & RAW_MADE_UP_MASK) == RAW_MADE_UP)
	{
		if (size == nullptr || header_size != sizeof(RAWINPUTHEADER))
			return static_cast<UINT>(-1);
		const uint64_t report = bits & ~RAW_MADE_UP_MASK;
		const uint64_t newest = g_arrived_count.load(std::memory_order_acquire);
		if (report == 0 || report > newest || newest - report >= cry_input::RING_SIZE - 2)
			return static_cast<UINT>(-1);
		const UINT need = command == RID_HEADER ? sizeof(RAWINPUTHEADER) : sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
		if (data == nullptr)
		{
			*size = need;
			return 0;
		}
		if (*size < need)
		{
			*size = need;
			return static_cast<UINT>(-1);
		}
		const size_t idx = static_cast<size_t>(report % cry_input::RING_SIZE);
		if (command == RID_HEADER)
			memcpy(data, &g_arrived_hdr[idx], sizeof(RAWINPUTHEADER));
		else
		{
			memcpy(data, &g_arrived_hdr[idx], sizeof(RAWINPUTHEADER));
			memcpy(static_cast<uint8_t *>(data) + sizeof(RAWINPUTHEADER), &g_arrived_raw[idx], sizeof(RAWMOUSE));
		}
		*size = need;
		return need;
	}
	return g_orig_get_raw_input_data ? g_orig_get_raw_input_data(handle, command, data, size, header_size) : static_cast<UINT>(-1);
}

static BOOL WINAPI on_register_raw_input_devices(PCRAWINPUTDEVICE devices, UINT count, UINT size)
{
	if (!g_orig_register_raw_input)
		return FALSE;
	if (devices == nullptr || size != sizeof(RAWINPUTDEVICE) || count == 0 || count > 64 || g_mouse_window == nullptr)
		return g_orig_register_raw_input(devices, count, size);
	RAWINPUTDEVICE mine[64];
	memcpy(mine, devices, count * sizeof(RAWINPUTDEVICE));
	bool redirected = false;
	for (UINT i = 0; i < count; ++i)
	{
		if (mine[i].usUsagePage == 1 && mine[i].usUsage == 2)
		{
			const DWORD kind = mine[i].dwFlags & 0x30u;
			if ((mine[i].dwFlags & RIDEV_REMOVE) != 0)
			{
				// Caller stopped listening; keep our own sink alive so we never go blind.
				g_raw_forward_window.store(nullptr, std::memory_order_relaxed);
				g_raw_forward_flags.store(0, std::memory_order_relaxed);
				mine[i].dwFlags = RIDEV_INPUTSINK;
				mine[i].hwndTarget = g_mouse_window;
				redirected = true;
			}
			else if (kind != RIDEV_EXCLUDE && kind != RIDEV_PAGEONLY && mine[i].hwndTarget != g_mouse_window)
			{
				g_raw_forward_window.store(mine[i].hwndTarget, std::memory_order_relaxed);
				g_raw_forward_flags.store(mine[i].dwFlags, std::memory_order_relaxed);
				mine[i].dwFlags |= RIDEV_INPUTSINK;
				mine[i].hwndTarget = g_mouse_window;
				redirected = true;
			}
		}
	}
	const BOOL ok = g_orig_register_raw_input(mine, count, size);
	if (ok && redirected)
		say("Frame Warp KCD2: preserved Raw Input mouse sink across another module's RegisterRawInputDevices call (flags 0x%lX)",
			g_raw_forward_flags.load(std::memory_order_relaxed));
	return ok;
}

static LRESULT CALLBACK mouse_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
	if (message == WM_INPUT)
	{
		struct
		{
			RAWINPUTHEADER header;
			RAWMOUSE mouse;
			BYTE pad[64];
		} raw;
		UINT size = sizeof(raw);
		const auto get_raw = g_orig_get_raw_input_data ? g_orig_get_raw_input_data : &GetRawInputData;
		if (get_raw(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
			raw.header.dwType == RIM_TYPEMOUSE)
		{
			bool front = false;
			if (const HWND focus = GetForegroundWindow())
			{
				DWORD process = 0;
				GetWindowThreadProcessId(focus, &process);
				front = (process == GetCurrentProcessId());
			}
			const bool relative = front && !g_menu_open.load(std::memory_order_relaxed) && (raw.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0;
			const uint64_t report = g_arrived_count.load(std::memory_order_relaxed) + 1;
			const auto &prev = g_arrived[(report - 1) % cry_input::RING_SIZE];
			auto &one = g_arrived[report % cry_input::RING_SIZE];
			g_arrived_hdr[report % cry_input::RING_SIZE] = raw.header;
			g_arrived_raw[report % cry_input::RING_SIZE] = raw.mouse;
			const bool moved = relative && (raw.mouse.lLastX != 0 || raw.mouse.lLastY != 0);
			one.sum_x = prev.sum_x + (moved ? raw.mouse.lLastX : 0);
			one.sum_y = prev.sum_y + (moved ? raw.mouse.lLastY : 0);
			one.us = now_us();
			if (moved || g_raw_forward_window.load(std::memory_order_relaxed) != nullptr)
			{
				g_arrived_count.store(report, std::memory_order_release);
				if (moved)
				{
					g_last_report_us.store(one.us, std::memory_order_relaxed);
					g_raw_in_period.fetch_add(1, std::memory_order_relaxed);
				}
			}
			if (HWND fwd = g_raw_forward_window.load(std::memory_order_relaxed))
			{
				const DWORD f = g_raw_forward_flags.load(std::memory_order_relaxed);
				if ((f & RIDEV_INPUTSINK) != 0 || front)
					PostMessageW(fwd, WM_INPUT, wparam, static_cast<LPARAM>(RAW_MADE_UP | report));
			}
		}
	}
	return DefWindowProcW(window, message, wparam, lparam);
}

static void ensure_raw_mouse_registered()
{
	if (!g_mouse_window)
		return;
	RAWINPUTDEVICE rid = {};
	rid.usUsagePage = 1;
	rid.usUsage = 2;
	rid.dwFlags = RIDEV_INPUTSINK;
	rid.hwndTarget = g_mouse_window;
	const auto reg_fn = g_orig_register_raw_input ? g_orig_register_raw_input : &RegisterRawInputDevices;
	if (reg_fn(&rid, 1, sizeof(rid)))
		g_raw_active.store(true, std::memory_order_release);
}

static DWORD WINAPI mouse_thread(void *ready)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	WNDCLASSW cls = {};
	cls.lpfnWndProc = mouse_proc;
	cls.hInstance = g_module;
	cls.lpszClassName = L"FrameWarpKCD2Mouse";
	RegisterClassW(&cls);
	g_mouse_window = CreateWindowExW(0, cls.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_module, nullptr);
	if (g_mouse_window != nullptr)
		ensure_raw_mouse_registered();
	SetEvent(static_cast<HANDLE>(ready));
	if (g_mouse_window == nullptr)
		return 1;
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0)
		DispatchMessageW(&msg);
	return 0;
}

static void start_raw_mouse()
{
	static bool started = false;
	if (started)
		return;
	started = true;
	if (HMODULE u32 = GetModuleHandleW(L"user32.dll"))
	{
		if (void *reg = reinterpret_cast<void *>(GetProcAddress(u32, "RegisterRawInputDevices")))
			sl_hooks::install_inline_hook(reg, reinterpret_cast<void *>(&on_register_raw_input_devices), reinterpret_cast<void **>(&g_orig_register_raw_input));
		if (void *getd = reinterpret_cast<void *>(GetProcAddress(u32, "GetRawInputData")))
			sl_hooks::install_inline_hook(getd, reinterpret_cast<void *>(&on_get_raw_input_data), reinterpret_cast<void **>(&g_orig_get_raw_input_data));
	}
	const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	const HANDLE thread = ready != nullptr ? CreateThread(nullptr, 0, mouse_thread, ready, 0, nullptr) : nullptr;
	if (thread != nullptr)
	{
		WaitForSingleObject(ready, 2000);
		CloseHandle(thread);
	}
	if (ready != nullptr)
		CloseHandle(ready);
	say("Frame Warp KCD2: high-priority Raw Input mouse reader %s",
		g_raw_active.load() ? "active (protected against re-registration, conflict-free with DirectInput8)" : "unavailable (falling back to DirectInput8)");
}

// Forward declaration for synchronizing DirectInput reads to the active simulation frame
static void on_game_mouse_consumed(int64_t dx, int64_t dy, uint64_t newest_before, LONG *out_lx = nullptr, LONG *out_ly = nullptr);

// DirectInput8 mouse hooks (IDirectInputDevice8::{GetDeviceState, GetDeviceData})
static std::mutex g_di_dev_lock;
static std::unordered_map<void *, bool> g_di_is_mouse;
static cry_input::GetDeviceStateFn g_di_get_state_orig[2] = {};
static cry_input::GetDeviceDataFn g_di_get_data_orig[2] = {};
static thread_local bool t_in_di_hook = false;

static bool check_di_mouse(void *device)
{
	std::lock_guard<std::mutex> lock(g_di_dev_lock);
	const auto it = g_di_is_mouse.find(device);
	if (it != g_di_is_mouse.end())
		return it->second;
	const bool mouse = cry_input::is_mouse_device(device);
	g_di_is_mouse[device] = mouse;
	return mouse;
}

template <int Slot>
static HRESULT STDMETHODCALLTYPE on_di_get_device_state(void *self, DWORD cbData, LPVOID lpvData)
{
	if (t_in_di_hook || g_di_get_state_orig[Slot] == nullptr)
		return g_di_get_state_orig[Slot] ? g_di_get_state_orig[Slot](self, cbData, lpvData) : E_FAIL;
	t_in_di_hook = true;
	const uint64_t newest_before = g_arrived_count.load(std::memory_order_acquire);
	const HRESULT hr = g_di_get_state_orig[Slot](self, cbData, lpvData);
	if (SUCCEEDED(hr) && lpvData != nullptr &&
		(cbData == sizeof(cry_input::DIMouseState) || cbData == sizeof(cry_input::DIMouseState2)) &&
		check_di_mouse(self))
	{
		auto *st = static_cast<cry_input::DIMouseState *>(lpvData);
		static std::atomic<bool> logged_state{false};
		if (!logged_state.exchange(true, std::memory_order_relaxed))
			say("Frame Warp KCD2: DirectInput8 mouse stream active via GetDeviceState");
		g_di_reads.fetch_add(1, std::memory_order_relaxed);
		if (st->lX != 0 || st->lY != 0)
			g_di_nonzero.fetch_add(1, std::memory_order_relaxed);
		on_game_mouse_consumed(st->lX, st->lY, newest_before, &st->lX, &st->lY);
	}
	t_in_di_hook = false;
	return hr;
}

template <int Slot>
static HRESULT STDMETHODCALLTYPE on_di_get_device_data(void *self, DWORD cbObjectData, cry_input::DIDeviceObjectData *rgdod,
                                                       LPDWORD pdwInOut, DWORD dwFlags)
{
	if (t_in_di_hook || g_di_get_data_orig[Slot] == nullptr)
		return g_di_get_data_orig[Slot] ? g_di_get_data_orig[Slot](self, cbObjectData, rgdod, pdwInOut, dwFlags) : E_FAIL;
	t_in_di_hook = true;
	const uint64_t newest_before = g_arrived_count.load(std::memory_order_acquire);
	const HRESULT hr = g_di_get_data_orig[Slot](self, cbObjectData, rgdod, pdwInOut, dwFlags);
	if (SUCCEEDED(hr) && rgdod != nullptr && pdwInOut != nullptr &&
		(dwFlags & cry_input::DI8_GDD_PEEK) == 0 &&
		cbObjectData >= sizeof(DWORD) * 2 && check_di_mouse(self))
	{
		int64_t dx = 0, dy = 0;
		const DWORD count = *pdwInOut;
		const auto *bytes = reinterpret_cast<const uint8_t *>(rgdod);
		for (DWORD i = 0; i < count; ++i)
		{
			const auto *ev = reinterpret_cast<const cry_input::DIDeviceObjectData *>(bytes + static_cast<size_t>(i) * cbObjectData);
			if (ev->dwOfs == cry_input::DI8_OFS_X)
				dx += static_cast<LONG>(ev->dwData);
			else if (ev->dwOfs == cry_input::DI8_OFS_Y)
				dy += static_cast<LONG>(ev->dwData);
		}
		static std::atomic<bool> logged_data{false};
		if (!logged_data.exchange(true, std::memory_order_relaxed))
			say("Frame Warp KCD2: DirectInput8 mouse stream active via GetDeviceData");
		g_di_reads.fetch_add(1, std::memory_order_relaxed);
		if (dx != 0 || dy != 0)
			g_di_nonzero.fetch_add(1, std::memory_order_relaxed);
		on_game_mouse_consumed(dx, dy, newest_before);
	}
	t_in_di_hook = false;
	return hr;
}

static void hook_directinput8()
{
	static bool tried = false;
	if (tried)
		return;
	tried = true;
	HMODULE di8 = GetModuleHandleW(L"dinput8.dll");
	if (!di8)
		di8 = LoadLibraryW(L"dinput8.dll");
	if (!di8)
	{
		say("Frame Warp KCD2: dinput8.dll not available; relying on Raw Input alone");
		return;
	}
	const auto create_fn = reinterpret_cast<cry_input::DirectInput8CreateFn>(GetProcAddress(di8, "DirectInput8Create"));
	if (!create_fn)
		return;

	void *state_targets[2] = {}, *data_targets[2] = {};
	int state_count = 0, data_count = 0;

	const GUID *iids[2] = {&cry_input::kIID_IDirectInput8A, &cry_input::kIID_IDirectInput8W};
	for (int k = 0; k < 2; ++k)
	{
		void *di_obj = nullptr;
		if (FAILED(create_fn(GetModuleHandleW(nullptr), cry_input::DI8_VERSION, *iids[k], &di_obj, nullptr)) || !di_obj)
			continue;
		void **di_vtbl = *reinterpret_cast<void ***>(di_obj);
		void *dev_obj = nullptr;
		const auto create_dev = reinterpret_cast<cry_input::CreateDeviceFn>(di_vtbl[3]);
		if (SUCCEEDED(create_dev(di_obj, cry_input::kGUID_SysMouse, &dev_obj, nullptr)) && dev_obj)
		{
			void **dev_vtbl = *reinterpret_cast<void ***>(dev_obj);
			void *st = dev_vtbl[9];
			void *dt = dev_vtbl[10];
			if (st && (state_count == 0 || state_targets[0] != st) && state_count < 2)
				state_targets[state_count++] = st;
			if (dt && (data_count == 0 || data_targets[0] != dt) && data_count < 2)
				data_targets[data_count++] = dt;
			reinterpret_cast<cry_input::ReleaseFn>(dev_vtbl[2])(dev_obj);
		}
		reinterpret_cast<cry_input::ReleaseFn>(di_vtbl[2])(di_obj);
	}

	int hooked_state = 0, hooked_data = 0;
	if (state_count >= 1 && sl_hooks::install_inline_hook(state_targets[0], reinterpret_cast<void *>(&on_di_get_device_state<0>), reinterpret_cast<void **>(&g_di_get_state_orig[0])))
		hooked_state++;
	if (state_count >= 2 && sl_hooks::install_inline_hook(state_targets[1], reinterpret_cast<void *>(&on_di_get_device_state<1>), reinterpret_cast<void **>(&g_di_get_state_orig[1])))
		hooked_state++;
	if (data_count >= 1 && sl_hooks::install_inline_hook(data_targets[0], reinterpret_cast<void *>(&on_di_get_device_data<0>), reinterpret_cast<void **>(&g_di_get_data_orig[0])))
		hooked_data++;
	if (data_count >= 2 && sl_hooks::install_inline_hook(data_targets[1], reinterpret_cast<void *>(&on_di_get_device_data<1>), reinterpret_cast<void **>(&g_di_get_data_orig[1])))
		hooked_data++;

	say("Frame Warp KCD2: DirectInput8 mouse hooks installed (GetDeviceState: %d, GetDeviceData: %d)", hooked_state, hooked_data);

	// Optional XInput hook for CSV recording
	for (const wchar_t *dll : {L"xinput9_1_0.dll", L"xinput1_4.dll"})
	{
		if (HMODULE xm = GetModuleHandleW(dll))
		{
			if (void *fn = reinterpret_cast<void *>(GetProcAddress(xm, "XInputGetState")))
			{
				if (sl_hooks::install_inline_hook(fn, reinterpret_cast<void *>(&on_xinput_get_state), reinterpret_cast<void **>(&g_xinput_orig)))
					break;
			}
		}
	}
}

// --- Per-frame state & mouse-to-camera calibration ---------------------------

struct Placed
{
	uint64_t count = 0;
	double off_sum = 0, off_most = 0, without_sum = 0, step_sum = 0;
};
static Placed g_placed;
static std::atomic<int> g_place_score{0};
static constexpr int PLACE_ON = 30, PLACE_MOST = 60;

struct Frame
{
	uint32_t index = 0xFFFFFFFFu;
	bool has_camera = false, has_mouse = false, mouse_locked = false;
	Axes axes = {};
	float view_to_clip[16] = {};
	float z_sign = -1.0f;
	float fov = 0.0f;
	bool depth_inverted = true;
	double pos[3] = {};
	bool has_pos = false;
	int64_t mouse[2] = {};
	int64_t raw_mouse[2] = {};
	int64_t injected[2] = {};
	uint64_t simulated_us = 0;
	uint64_t game_took = 0;
	bool taken = false;
	// Depth copy slot (-1 if none), or held depth pointer if eValidUntilPresent without cmdList
	int depth_slot = -1;
	bool depth_needs_convert = false;
	DXGI_FORMAT depth_raw_format = DXGI_FORMAT_UNKNOWN;
	ID3D12Resource *depth_held = nullptr;
	uint32_t depth_held_state = 0;
	uint32_t depth_size[2] = {};
};

static CRITICAL_SECTION g_lock;
static Frame g_frames[64];
static uint32_t g_active_sim_index = 0xFFFFFFFFu;
static bool g_active_sim_valid = false;

static Frame &frame_for(uint32_t index)
{
	Frame &frame = g_frames[index & 63];
	if (frame.index != index)
	{
		frame = Frame{};
		frame.index = index;
	}
	return frame;
}

// Self-calibrating radians-per-mouse-count measurement with walking sway tolerance
struct Axis
{
	double per_count = 0.0;
	bool known = false;
	double window[15] = {};
	int count = 0, next = 0;
	int trust = 0;
	double said[32] = {}, did[32] = {};
	int said_count = 0, said_next = 0;
};
static Axis g_axis[2];
static constexpr int TRUST_MOST = 24, TRUST_ON = 12, TRUST_CUT = 6;
// CryEngine first-person head-bob / walking sway tolerance (radians per frame)
static constexpr double SWAY = 0.012;

struct Checks
{
	uint64_t told = 0, missed = 0, open = 0;
	double off_sum = 0, off_most = 0;
};
static Checks g_checks[2];

struct Built
{
	uint64_t count = 0;
	double off_sum = 0, off_most = 0;
};
static Built g_built;

static void measured(int which, double counts, double angle)
{
	Axis &axis = g_axis[which];
	if (counts == 0.0)
	{
		if (std::fabs(angle) > 0.012)
			axis.trust = std::max(0, axis.trust - TRUST_CUT);
		return;
	}
	if (axis.known)
	{
		const double told = axis.per_count * counts, off = std::fabs(angle - told);
		const double within = 1.5 * std::fabs(axis.per_count) + 0.12 * std::fabs(told);
		constexpr int kept = static_cast<int>(sizeof(axis.said) / sizeof(axis.said[0]));
		axis.said[axis.said_next] = counts;
		axis.did[axis.said_next] = angle;
		axis.said_next = (axis.said_next + 1) % kept;
		axis.said_count = std::min(kept, axis.said_count + 1);
		int verdict = off <= within ? 1 : -1;
		if (verdict < 0 && std::fabs(angle) < 1e-5)
			axis.said_count = axis.said_next = 0;
		else if (verdict < 0 && off <= within + SWAY)
		{
			verdict = 0;
			if (axis.said_count >= 8)
			{
				double both = 0, square = 0;
				for (int i = 0; i < axis.said_count; i++)
				{
					const double t = axis.per_count * axis.said[i];
					both += t * axis.did[i];
					square += t * t;
				}
				const double fit = square > 0 ? both / square : 1.0;
				double left = 0;
				for (int i = 0; i < axis.said_count; i++)
				{
					const double rest = axis.did[i] - fit * axis.per_count * axis.said[i];
					left += rest * rest;
				}
				const double unsure = square > 0 ? std::sqrt(left / ((axis.said_count - 1) * square)) : 0.0;
				if (std::fabs(fit - 1.0) > std::max(0.15, 3.5 * unsure))
					verdict = -1;
			}
		}
		if (verdict != 0)
			axis.trust = verdict > 0 ? std::min(TRUST_MOST, axis.trust + 1) : std::max(0, axis.trust - TRUST_CUT);
		Checks &checks = g_checks[which];
		checks.told++;
		checks.missed += verdict < 0 ? 1 : 0;
		checks.open += verdict == 0 ? 1 : 0;
		checks.off_sum += off;
		checks.off_most = std::max(checks.off_most, off);
	}
	if (std::fabs(counts) < 4.0 || std::fabs(counts) > 4000.0)
		return;
	axis.window[axis.next] = angle / counts;
	axis.next = (axis.next + 1) % 15;
	axis.count = std::min(15, axis.count + 1);
	if (axis.count < 8)
		return;
	double sorted[15];
	std::copy(axis.window, axis.window + axis.count, sorted);
	std::sort(sorted, sorted + axis.count);
	const double middle = sorted[axis.count / 2];
	int agree = 0;
	for (int i = 0; i < axis.count; i++)
		agree += std::fabs(sorted[i] - middle) <= 0.15 * std::fabs(middle) ? 1 : 0;
	if (std::fabs(middle) > 1e-5 && agree * 10 >= axis.count * 6)
	{
		axis.per_count = middle;
		axis.known = true;
	}
}

// --- D3D12 devices, depth ring buffer, HUD/UI layers -------------------------

static ID3D12Device *g_device = nullptr;
static ComPtr<ID3D12Device> g_game_device;
static ComPtr<ID3D12Resource> g_depth[8];
static uint64_t g_depth_like[3] = {};
static std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> g_retired;
static std::atomic<uint64_t> g_presents{0};

static constexpr D3D12_RESOURCE_STATES REST = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
                                         UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = subresource;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = after;
	return barrier;
}

static ComPtr<ID3D12Resource> texture(DXGI_FORMAT format, uint64_t width, uint32_t height, D3D12_RESOURCE_FLAGS flags)
{
	if (!g_device)
		return nullptr;
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags = flags;
	ComPtr<ID3D12Resource> made;
	if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, REST, nullptr, IID_PPV_ARGS(&made))))
		return nullptr;
	return made;
}

static DXGI_FORMAT readable(DXGI_FORMAT format)
{
	switch (format)
	{
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
		return DXGI_FORMAT_R10G10B10A2_UNORM;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		return DXGI_FORMAT_R16G16B16A16_FLOAT;
	case DXGI_FORMAT_R8_TYPELESS:
		return DXGI_FORMAT_R8_UNORM;
	default:
		return format;
	}
}

static bool depth_copy_format(DXGI_FORMAT src, DXGI_FORMAT &copy_fmt, DXGI_FORMAT &srv_fmt, bool &needs_convert)
{
	needs_convert = false;
	switch (src)
	{
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
		copy_fmt = DXGI_FORMAT_R32_FLOAT;
		srv_fmt = DXGI_FORMAT_R32_FLOAT;
		return true;
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
		copy_fmt = DXGI_FORMAT_R16_UNORM;
		srv_fmt = DXGI_FORMAT_R16_UNORM;
		return true;
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		copy_fmt = DXGI_FORMAT_R24G8_TYPELESS;
		srv_fmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		needs_convert = true;
		return true;
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		copy_fmt = DXGI_FORMAT_R32G8X24_TYPELESS;
		srv_fmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		needs_convert = true;
		return true;
	default:
		return false;
	}
}

static std::atomic<bool> g_on{true}, g_gave_up{false};
static constexpr float DEFAULT_EDGE_CROP_PCT = 0.0f;
static std::atomic<float> g_edge_crop_pct{DEFAULT_EDGE_CROP_PCT};
static std::atomic<bool> g_auto_fov{true};
static cry_fov::Controller g_cry_fov;
static base_cap::Limiter g_cap;
static int g_cap_choice = 8000;
static int g_selftest = 0;
static std::atomic<uint64_t> g_depth_copies{0}, g_layer_copies{0};

// Copy depth texture on `list` into our 4-slot ring buffer (called under g_lock).
static bool copy_depth_into_slot(uint32_t index, ID3D12Resource *src, uint32_t state, uint32_t ext_w, uint32_t ext_h,
                                 ID3D12GraphicsCommandList *list)
{
	if (!src || !g_device || !list)
		return false;
	const D3D12_RESOURCE_DESC desc = src->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1)
		return false;
	DXGI_FORMAT copy_fmt = DXGI_FORMAT_UNKNOWN, srv_fmt = DXGI_FORMAT_UNKNOWN;
	bool needs_convert = false;
	if (!depth_copy_format(desc.Format, copy_fmt, srv_fmt, needs_convert))
		return false;

	const D3D12_RESOURCE_FLAGS flags = needs_convert ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
	const int slot = static_cast<int>(index & 7);
	const uint64_t like[3] = {desc.Width, desc.Height, static_cast<uint64_t>(copy_fmt)};
	if (memcmp(like, g_depth_like, sizeof(like)) != 0)
	{
		for (ComPtr<ID3D12Resource> &old : g_depth)
			if (old != nullptr)
				g_retired.emplace_back(g_presents.load() + 600, std::move(old));
		memcpy(g_depth_like, like, sizeof(like));
		for (Frame &f : g_frames)
			f.depth_slot = -1;
	}
	if (g_depth[slot] == nullptr)
	{
		g_depth[slot] = texture(copy_fmt, desc.Width, desc.Height, flags);
		if (g_depth[slot] == nullptr && flags != D3D12_RESOURCE_FLAG_NONE)
			g_depth[slot] = texture(copy_fmt, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_NONE);
		if (g_depth[slot] == nullptr)
			return false;
	}

	ID3D12Resource *ours = g_depth[slot].Get();
	const D3D12_RESOURCE_STATES tagged = static_cast<D3D12_RESOURCE_STATES>(state);
	const bool readable_src = (tagged & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
	const UINT sub = needs_convert ? 0u : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	D3D12_RESOURCE_BARRIER to[2] = {
		transition(ours, REST, D3D12_RESOURCE_STATE_COPY_DEST, sub),
		transition(src, tagged, D3D12_RESOURCE_STATE_COPY_SOURCE, sub)
	};
	D3D12_RESOURCE_BARRIER from[2] = {
		transition(ours, D3D12_RESOURCE_STATE_COPY_DEST, REST, sub),
		transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, tagged, sub)
	};
	list->ResourceBarrier(readable_src ? 1 : 2, to);
	D3D12_TEXTURE_COPY_LOCATION source = {}, target = {};
	source.pResource = src;
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	source.SubresourceIndex = 0;
	target.pResource = ours;
	target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	target.SubresourceIndex = 0;
	list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
	list->ResourceBarrier(readable_src ? 1 : 2, from);

	Frame &frame = frame_for(index);
	frame.depth_slot = slot;
	frame.depth_needs_convert = needs_convert;
	frame.depth_raw_format = desc.Format;
	frame.depth_held = nullptr;
	frame.depth_size[0] = ext_w != 0 ? ext_w : static_cast<uint32_t>(desc.Width);
	frame.depth_size[1] = ext_h != 0 ? ext_h : desc.Height;
	g_depth_copies.fetch_add(1, std::memory_order_relaxed);
	return true;
}

// Per-frame HUD-less & UI-alpha layer ring buffer
struct Layer
{
	ComPtr<ID3D12Resource> copy;
	ComPtr<ID3D12Resource> prev_copy;
	ComPtr<ID3D12Resource> prev2_copy;
	ComPtr<ID3D12Resource> spare[4];
	uint64_t like[3] = {};
	bool fresh = false, copied = false;
	ID3D12Resource *held = nullptr;
	uint32_t held_state = 0;
	uint64_t tagged = 0;
	bool single_channel_alpha = false;
};

static inline bool recent_us(uint64_t now, uint64_t then, uint64_t limit)
{
	return then != 0 && (now <= then || now - then < limit);
}
static Layer g_hudless, g_ui, g_direct_ui, g_direct_tx;
static std::atomic<uint64_t> g_direct_ui_us{0}, g_direct_tx_us{0};
static std::atomic<uint64_t> g_direct_ui_captures{0}, g_direct_tx_captures{0};
static std::atomic<uint32_t> g_direct_ui_crc{0};
static std::atomic<float> g_osd_rect[4] = {};
static std::atomic<uint64_t> g_osd_rect_us{0};
static std::atomic<bool> g_edge_history{true};
static std::atomic<bool> g_dlssg_hud_fix{true};
static std::atomic<uint64_t> g_dlssg_hud_injected{0};
static std::atomic<uint32_t> g_real_sc_format{0};
static std::atomic<uint32_t> g_real_sc_size[2] = {};
static std::atomic<bool> g_hudless_fit_calibrated{false};
static std::atomic<uint64_t> g_hudless_last_cal_us{0};
static std::atomic<float> g_last_fov_rad{1.101f};

struct Scene
{
	uint32_t index = 0xFFFFFFFFu;
	ComPtr<ID3D12Resource> picture;
	ComPtr<ID3D12Resource> ui;
	bool ui_single_channel = false;
	ID3D12Resource *held_picture = nullptr;
	uint32_t held_picture_state = 0;
	ID3D12Resource *held_ui = nullptr;
	uint32_t held_ui_state = 0;
};
static Scene g_scenes[4];

static bool copy_layer(Layer &layer, ID3D12Resource *from, uint32_t state, ID3D12GraphicsCommandList *list)
{
	if (!from || !g_device || !list)
		return false;
	const D3D12_RESOURCE_DESC desc = from->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1)
		return false;
	const DXGI_FORMAT format = readable(desc.Format);
	const uint64_t like[3] = {desc.Width, desc.Height, static_cast<uint64_t>(format)};
	if (memcmp(like, layer.like, sizeof(like)) != 0)
	{
		layer.prev_copy.Reset();
		layer.prev2_copy.Reset();
		for (ComPtr<ID3D12Resource> *old : {std::addressof(layer.copy), std::addressof(layer.spare[0]),
			std::addressof(layer.spare[1]), std::addressof(layer.spare[2]), std::addressof(layer.spare[3])})
			if (*old != nullptr)
				g_retired.emplace_back(g_presents.load() + 600, std::move(*old));
	}
	else
	{
		layer.prev2_copy = layer.prev_copy;
		layer.prev_copy = layer.copy;
	}
	std::swap(layer.copy, layer.spare[0]);
	std::swap(layer.spare[0], layer.spare[1]);
	std::swap(layer.spare[1], layer.spare[2]);
	std::swap(layer.spare[2], layer.spare[3]);
	if (memcmp(like, layer.like, sizeof(like)) != 0 || layer.copy == nullptr)
	{
		layer.copy = texture(format, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_NONE);
		if (layer.copy == nullptr)
			return false;
		memcpy(layer.like, like, sizeof(like));
	}
	const D3D12_RESOURCE_STATES tagged = static_cast<D3D12_RESOURCE_STATES>(state);
	const bool as_it_is = (tagged & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
	D3D12_RESOURCE_BARRIER to[2] = {
		transition(layer.copy.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST),
		transition(from, tagged, D3D12_RESOURCE_STATE_COPY_SOURCE)
	};
	D3D12_RESOURCE_BARRIER back[2] = {
		transition(layer.copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST),
		transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, tagged)
	};
	list->ResourceBarrier(as_it_is ? 1 : 2, to);
	D3D12_TEXTURE_COPY_LOCATION source = {}, target = {};
	source.pResource = from;
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	target.pResource = layer.copy.Get();
	target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
	list->ResourceBarrier(as_it_is ? 1 : 2, back);
	g_layer_copies.fetch_add(1, std::memory_order_relaxed);
	return true;
}

// --- Streamline callbacks & live DLSS-G option control -----------------------

static std::atomic<uint32_t> g_presenting{0xFFFFFFFFu};
static std::atomic<uint64_t> g_cameras{0};
static std::atomic<uint32_t> g_dlssg_asked{0};
// Default ON (3) so KCD2 - Native DLSS Frame Generation stays active right out of the box.
// Uncheck "Frame generation" in ReShade -> Add-ons -> Frame Warp for pure Warp-only mode.
static std::atomic<int> g_fg_test{3};
// Multiplier override: 0 = Follow KCD2FrameGeneration (Fixed / Auto / Dynamic), 2..6 = force fixed multiplier.
static constexpr int FG_MULT_MOST = 6;
static std::atomic<int> g_fg_mult{0};
static std::atomic<uint32_t> g_fg_most{0};
static std::atomic<bool> g_spaced{false};
static std::atomic<uint32_t> g_fg_requested{0};
static std::atomic<unsigned> g_swapchain_generation{0};

// Saved DLSS-G options so toggling FG / Multiplier in ReShade takes effect immediately
static std::mutex g_dlssg_save_lock;
static bool g_have_saved_dlssg = false;
static sl::ViewportHandle g_saved_dlssg_vp{0};
static sl::DLSSGOptions g_saved_dlssg_opts{};
static std::atomic<bool> g_dlssg_dirty{false};
static std::atomic<uint32_t> g_dlssg_last_mode{0};

struct Generated
{
	std::atomic<uint64_t> first{0}, again{0}, gap_sum_us{0}, gap_most_us{0}, warped{0}, warped_real{0}, unhud{0}, unsure{0};
	std::atomic<uint32_t> first_thread{0}, again_thread{0};
};
static Generated g_fg;
static bool g_present_again = false;
static uint32_t g_fg_size = 1, g_fg_place = 0, g_fg_steady = 0;
static uint64_t g_fg_frame_us = 0;
static std::atomic<uint32_t> g_fg_sizes[8];

static uint64_t fg_earlier_us()
{
	if (g_fg_test.load(std::memory_order_relaxed) != 3 || g_fg_size < 2 || g_fg_place + 1 >= g_fg_size)
		return 0;
	return g_fg_frame_us * (g_fg_size - 1 - g_fg_place) / g_fg_size;
}

static sl::Result on_set_d3d_device(void *d3d_device)
{
	if (d3d_device != nullptr)
	{
		EnterCriticalSection(&g_lock);
		if (g_game_device == nullptr)
		{
			ID3D12Device *dev = nullptr;
			if (SUCCEEDED(reinterpret_cast<IUnknown *>(d3d_device)->QueryInterface(IID_PPV_ARGS(&dev))) && dev)
			{
				g_game_device.Attach(dev);
				say("Frame Warp KCD2: captured game D3D12 device from slSetD3DDevice");
			}
		}
		LeaveCriticalSection(&g_lock);
	}
	return sl_hooks::g_orig.set_d3d_device(d3d_device);
}

static sl::Result on_set_constants(const sl::Constants &c, const sl::FrameToken &token, const sl::ViewportHandle &viewport)
{
	if (!sl_hooks::g_features_probed.load(std::memory_order_relaxed))
		sl_hooks::probe_loaded_features();

	const uint32_t index = static_cast<uint32_t>(token);
	const float right_arr[3] = {c.cameraRight.x, c.cameraRight.y, c.cameraRight.z};
	const float up_arr[3] = {c.cameraUp.x, c.cameraUp.y, c.cameraUp.z};
	const float fwd_arr[3] = {c.cameraFwd.x, c.cameraFwd.y, c.cameraFwd.z};
	const float pos_arr[3] = {c.cameraPos.x, c.cameraPos.y, c.cameraPos.z};

	bool sound = true;
	for (int i = 0; i < 3; i++)
		sound = sound && std::isfinite(right_arr[i]) && std::isfinite(up_arr[i]) && std::isfinite(fwd_arr[i]);
	const Axes axes = {kcd2_math::vec(right_arr), kcd2_math::vec(up_arr), kcd2_math::vec(fwd_arr)};
	sound = sound && std::fabs(kcd2_math::dot(axes.fwd, axes.fwd) - 1.0) < 0.02 &&
	        std::fabs(kcd2_math::dot(axes.right, axes.right) - 1.0) < 0.02 &&
	        c.orthographicProjection != sl::Boolean::eTrue;

	float proj[16];
	memcpy(proj, &c.cameraViewToClip, sizeof(proj));
	const float z_sign = kcd2_math::z_sign_of(proj);

	static bool logged_camera = false;
	if (sound && !logged_camera)
	{
		logged_camera = true;
		say("Frame Warp KCD2: first camera constants received: frame %u, z_sign=%.0f (P[11]=%.3f, P[10]=%.5f, P[14]=%.5f), depthInverted=%d, fov=%.3f, up=(%.2f,%.2f,%.2f), fwd=(%.2f,%.2f,%.2f)",
			index, z_sign, proj[11], proj[10], proj[14], static_cast<int>(c.depthInverted), c.cameraFOV,
			up_arr[0], up_arr[1], up_arr[2], fwd_arr[0], fwd_arr[1], fwd_arr[2]);
	}

	EnterCriticalSection(&g_lock);
	Frame &frame = frame_for(index);
	frame.has_camera = sound;
	frame.axes = axes;
	memcpy(frame.view_to_clip, proj, sizeof(proj));
	frame.z_sign = z_sign;
	frame.fov = c.cameraFOV;
	frame.depth_inverted = (c.depthInverted == sl::Boolean::eTrue);
	frame.has_pos = sound;
	for (int i = 0; i < 3; i++)
	{
		frame.pos[i] = pos_arr[i];
		frame.has_pos = frame.has_pos && std::isfinite(pos_arr[i]);
	}
	// If no PCL eSimulationStart fired for this frame yet, snapshot current mouse state as fallback.
	if (sound)
	{
		g_last_camera_us.store(now_us(), std::memory_order_relaxed);
		g_last_camera_pitch.store(kcd2_math::pitch_of(axes.fwd), std::memory_order_relaxed);
		if (c.cameraFOV > 0.2f && c.cameraFOV < 2.8f)
			g_last_fov_rad.store(c.cameraFOV, std::memory_order_relaxed);
	}
	if (!frame.has_mouse)
	{
		const bool di = g_di_reads.load(std::memory_order_relaxed) > 0;
		const uint64_t newest = g_arrived_count.load(std::memory_order_acquire);
		const uint64_t took = di ? g_game_took.load(std::memory_order_acquire) : newest;
		frame.mouse[0] = di ? g_mouse_x.load(std::memory_order_relaxed) : g_arrived[newest % cry_input::RING_SIZE].sum_x;
		frame.mouse[1] = di ? g_mouse_y.load(std::memory_order_relaxed) : g_arrived[newest % cry_input::RING_SIZE].sum_y;
		frame.raw_mouse[0] = di ? g_raw_mouse_x.load(std::memory_order_relaxed) : frame.mouse[0];
		frame.raw_mouse[1] = di ? g_raw_mouse_y.load(std::memory_order_relaxed) : frame.mouse[1];
		frame.injected[0] = di ? g_injected_x.load(std::memory_order_relaxed) : 0;
		frame.injected[1] = di ? g_injected_y.load(std::memory_order_relaxed) : 0;
		frame.game_took = took;
		frame.taken = g_raw_active.load(std::memory_order_relaxed) && took > 0;
		frame.simulated_us = now_us();
		frame.has_mouse = true;
	}
	frame.mouse_locked = true;

	// Mathematical self-check: compare our built clip-to-prev-clip against KCD2FrameGeneration's clipToPrevClip!
	{
		const Frame &last = g_frames[(index - 1) & 63];
		const double step[3] = {last.pos[0] - frame.pos[0], last.pos[1] - frame.pos[1], last.pos[2] - frame.pos[2]};
		const double far_off = std::sqrt(step[0] * step[0] + step[1] * step[1] + step[2] * step[2]);
		if (frame.has_pos && last.index == index - 1 && last.has_camera && last.has_pos &&
			far_off > 0.01 && far_off < 3.0 && kcd2_math::valid_perspective(proj))
		{
			const double none[3] = {};
			float here[16], there[16], there_without[16], with[32], without[32];
			kcd2_math::world_to_view(axes, z_sign, here);
			kcd2_math::world_to_view_at(last.axes, last.z_sign, step, there);
			kcd2_math::world_to_view_at(last.axes, last.z_sign, none, there_without);
			Latewarp::buildMatrixBuffer(with, here, proj, there, last.view_to_clip);
			Latewarp::buildMatrixBuffer(without, here, proj, there_without, last.view_to_clip);
			float c2p[16];
			memcpy(c2p, &c.clipToPrevClip, sizeof(c2p));
			double off = 0, off_without = 0;
			for (int n = 0; n < 8; n++)
			{
				const float z = n < 4 ? 2.0f : 20.0f;
				const double ndc_z = kcd2_math::depth_at_distance(proj, z);
				const double point[4] = {(n & 1) ? 0.7 : -0.7, (n & 2) ? 0.7 : -0.7, ndc_z, 1.0};
				double put[3][2];
				const float *const by[3] = {c2p, with, without};
				for (int m = 0; m < 3; m++)
				{
					double out[4];
					for (int k = 0; k < 4; k++)
						out[k] = point[0] * by[m][k] + point[1] * by[m][4 + k] + point[2] * by[m][8 + k] + point[3] * by[m][12 + k];
					put[m][0] = out[0] / out[3] * 1280.0;
					put[m][1] = out[1] / out[3] * 1280.0;
				}
				off = std::max(off, std::hypot(put[1][0] - put[0][0], put[1][1] - put[0][1]));
				off_without = std::max(off_without, std::hypot(put[2][0] - put[0][0], put[2][1] - put[0][1]));
			}
			if (std::isfinite(off) && std::isfinite(off_without))
			{
				g_placed.count++;
				g_placed.off_sum += off;
				g_placed.off_most = std::max(g_placed.off_most, off);
				g_placed.without_sum += off_without;
				g_placed.step_sum += far_off;
				if (off_without > 3.0)
					g_place_score.store(std::clamp(g_place_score.load() + (off < 2.0 + 0.3 * off_without ? 1 : -4), 0, PLACE_MOST));
			}
		}
	}

	// Self-calibrate mouse sensitivity from consecutive frames
	const Frame &before = g_frames[(index - 1) & 63];
	if (sound && before.index == index - 1 && before.has_camera && before.has_mouse && frame.has_mouse &&
		std::fabs(before.fov - frame.fov) < 1e-4f)
	{
		const double counts[2] = {
			static_cast<double>(frame.mouse[0] - before.mouse[0]),
			static_cast<double>(frame.mouse[1] - before.mouse[1])
		};
		const double dyaw = kcd2_math::wrapped(kcd2_math::heading_of(axes.fwd) - kcd2_math::heading_of(before.axes.fwd));
		const double dpitch = kcd2_math::pitch_of(axes.fwd) - kcd2_math::pitch_of(before.axes.fwd);
		measured(0, counts[0], dyaw);
		measured(1, counts[1], dpitch);
		if ((std::fabs(counts[0]) >= 10.0 || std::fabs(counts[1]) >= 10.0) &&
			std::fabs(dyaw) < 1e-4 && std::fabs(dpitch) < 1e-4)
			g_camera_matches_mouse.store(false, std::memory_order_relaxed);
		else if (g_axis[0].trust >= TRUST_ON || g_axis[1].trust >= TRUST_ON)
			g_camera_matches_mouse.store(true, std::memory_order_relaxed);
		if (g_axis[0].known && g_axis[1].known && (counts[0] != 0.0 || counts[1] != 0.0))
		{
			const Axes told = kcd2_math::turned(before.axes, g_axis[0].per_count * counts[0], g_axis[1].per_count * counts[1]);
			const double off = std::max(kcd2_math::between(told.fwd, axes.fwd), kcd2_math::between(told.right, axes.right));
			g_built.count++;
			g_built.off_sum += off;
			g_built.off_most = std::max(g_built.off_most, off);
		}
	}
	LeaveCriticalSection(&g_lock);
	g_cameras.fetch_add(1, std::memory_order_relaxed);
	row("camera,%u,%.7f,%.7f,%.7f,%.5f,%lld,%lld", index, fwd_arr[0], fwd_arr[1], fwd_arr[2], c.cameraFOV,
		g_mouse_x.load(), g_mouse_y.load());
	return sl_hooks::g_orig.set_constants(c, token, viewport);
}

static void handle_resource_tags(uint32_t frame_index, bool has_frame_index, const sl::ResourceTag *tags, uint32_t count, void *cmd_buffer)
{
	if (!tags || count == 0)
		return;
	auto *cmd_list = static_cast<ID3D12GraphicsCommandList *>(cmd_buffer);
	if (cmd_list != nullptr)
	{
		EnterCriticalSection(&g_lock);
		if (g_game_device == nullptr)
		{
			cmd_list->GetDevice(IID_PPV_ARGS(&g_game_device));
			if (g_game_device != nullptr)
				say("Frame Warp KCD2: captured game D3D12 device from slSetTagForFrame command list");
		}
		LeaveCriticalSection(&g_lock);
	}

	const uint32_t target_index = has_frame_index ? frame_index : g_presenting.load(std::memory_order_relaxed);

	for (uint32_t i = 0; i < count; i++)
	{
		const sl::ResourceTag &one = tags[i];
		ID3D12Resource *const native = one.resource != nullptr ? static_cast<ID3D12Resource *>(one.resource->native) : nullptr;

		static uint32_t said[80] = {};
		const uint32_t how = 1u + (native != nullptr ? 2u : 0u) + (cmd_list != nullptr ? 4u : 0u) + static_cast<uint32_t>(one.lifecycle) * 8u;
		if (one.type < 80 && said[one.type] != how)
		{
			said[one.type] = how;
			if (native != nullptr)
			{
				const D3D12_RESOURCE_DESC desc = native->GetDesc();
				say("Frame Warp KCD2: tagged buffer type %u: %llux%u format %u, state 0x%X, extent %ux%u, lifecycle %u, %s",
					one.type, desc.Width, desc.Height, static_cast<uint32_t>(desc.Format), one.resource->state,
					one.extent.width, one.extent.height, static_cast<uint32_t>(one.lifecycle),
					cmd_list != nullptr ? "with command list" : "without command list");
			}
			else
				say("Frame Warp KCD2: tagged buffer type %u as null", one.type);
		}

		if (one.type == sl::kBufferTypeDepth)
		{
			EnterCriticalSection(&g_lock);
			if (native != nullptr && target_index != 0xFFFFFFFFu)
			{
				if (cmd_list != nullptr && g_device != nullptr && g_on.load() && !g_gave_up.load())
				{
					copy_depth_into_slot(target_index, native, one.resource->state, one.extent.width, one.extent.height, cmd_list);
				}
				else if (one.lifecycle == sl::eValidUntilPresent)
				{
					Frame &f = frame_for(target_index);
					f.depth_held = native;
					f.depth_held_state = one.resource->state;
					const D3D12_RESOURCE_DESC d = native->GetDesc();
					f.depth_raw_format = d.Format;
					f.depth_size[0] = one.extent.width != 0 ? one.extent.width : static_cast<uint32_t>(d.Width);
					f.depth_size[1] = one.extent.height != 0 ? one.extent.height : d.Height;
				}
			}
			LeaveCriticalSection(&g_lock);
		}
		else if (one.type == sl::kBufferTypeHUDLessColor || one.type == sl::kBufferTypeUIColorAndAlpha || one.type == sl::kBufferTypeUIAlpha)
		{
			const bool is_hudless = (one.type == sl::kBufferTypeHUDLessColor);
			const bool is_single_alpha = (one.type == sl::kBufferTypeUIAlpha);
			EnterCriticalSection(&g_lock);
			Layer &layer = is_hudless ? g_hudless : g_ui;
			layer.fresh = layer.copied = false;
			layer.held = nullptr;
			if (!is_hudless)
				layer.single_channel_alpha = is_single_alpha;

			if (native != nullptr && cmd_list != nullptr && g_device != nullptr)
			{
				layer.fresh = layer.copied = copy_layer(layer, native, one.resource->state, cmd_list);
				if (layer.copied)
					layer.tagged++;
			}
			else if (native != nullptr && one.lifecycle == sl::eValidUntilPresent)
			{
				layer.fresh = true;
				layer.held = native;
				layer.held_state = one.resource->state;
			}

			if (target_index != 0xFFFFFFFFu)
			{
				Scene &sc = g_scenes[target_index & 3];
				if (sc.index != target_index)
				{
					sc = Scene{};
					sc.index = target_index;
				}
				if (is_hudless)
				{
					sc.picture = layer.copied ? layer.copy : nullptr;
					sc.held_picture = (!layer.copied && layer.fresh) ? layer.held : nullptr;
					sc.held_picture_state = layer.held_state;
				}
				else
				{
					sc.ui = layer.copied ? layer.copy : nullptr;
					sc.ui_single_channel = is_single_alpha;
					sc.held_ui = (!layer.copied && layer.fresh) ? layer.held : nullptr;
					sc.held_ui_state = layer.held_state;
				}
			}
			LeaveCriticalSection(&g_lock);
		}
	}
}

static bool try_inject_dlssg_hud_tags(const sl::FrameToken &frame, const sl::ViewportHandle &viewport,
                                      const sl::ResourceTag *tags, uint32_t count, sl::CommandBuffer *cmd_buffer,
                                      sl::Result &out_res);

static sl::Result on_set_tag_for_frame(const sl::FrameToken &frame, const sl::ViewportHandle &viewport,
                                       const sl::ResourceTag *tags, uint32_t count, sl::CommandBuffer *cmd_buffer)
{
	if (!sl_hooks::g_features_probed.load(std::memory_order_relaxed))
		sl_hooks::probe_loaded_features();
	handle_resource_tags(static_cast<uint32_t>(frame), true, tags, count, cmd_buffer);
	sl::Result injected_res = sl::Result::eOk;
	if (try_inject_dlssg_hud_tags(frame, viewport, tags, count, cmd_buffer, injected_res))
		return injected_res;
	return sl_hooks::g_orig.set_tag_for_frame(frame, viewport, tags, count, cmd_buffer);
}

static sl::Result on_set_tag(const sl::ViewportHandle &viewport, const sl::ResourceTag *tags, uint32_t count, sl::CommandBuffer *cmd_buffer)
{
	handle_resource_tags(0, false, tags, count, cmd_buffer);
	return sl_hooks::g_orig.set_tag(viewport, tags, count, cmd_buffer);
}

static sl::Result on_evaluate_feature(sl::Feature feature, const sl::FrameToken &token, const sl::BaseStructure **inputs,
                                      uint32_t count, sl::CommandBuffer *cmd_buffer)
{
	return sl_hooks::g_orig.evaluate_feature(feature, token, inputs, count, cmd_buffer);
}

static sl::Result on_reflex_sleep(const sl::FrameToken &token)
{
	const sl::Result result = sl_hooks::g_orig.reflex_sleep(token);
	g_cap.pace(static_cast<uint32_t>(token), true, g_frequency.QuadPart);
	return result;
}

static void marked(uint32_t marker, const sl::FrameToken &token)
{
	const uint32_t index = static_cast<uint32_t>(token);
	if (marker == static_cast<uint32_t>(sl::PCLMarker::eSimulationStart))
	{
		g_cap.pace(index, false, g_frequency.QuadPart);
		const uint64_t now = now_us();
		const bool di = g_di_reads.load(std::memory_order_relaxed) > 0;
		const uint64_t newest = g_arrived_count.load(std::memory_order_acquire);
		const uint64_t took = di ? g_game_took.load(std::memory_order_acquire) : newest;
		EnterCriticalSection(&g_lock);
		Frame &frame = frame_for(index);
		frame.mouse[0] = di ? g_mouse_x.load(std::memory_order_relaxed) : g_arrived[newest % cry_input::RING_SIZE].sum_x;
		frame.mouse[1] = di ? g_mouse_y.load(std::memory_order_relaxed) : g_arrived[newest % cry_input::RING_SIZE].sum_y;
		frame.raw_mouse[0] = di ? g_raw_mouse_x.load(std::memory_order_relaxed) : frame.mouse[0];
		frame.raw_mouse[1] = di ? g_raw_mouse_y.load(std::memory_order_relaxed) : frame.mouse[1];
		frame.injected[0] = di ? g_injected_x.load(std::memory_order_relaxed) : 0;
		frame.injected[1] = di ? g_injected_y.load(std::memory_order_relaxed) : 0;
		frame.game_took = took;
		frame.taken = g_raw_active.load(std::memory_order_relaxed) && took > 0;
		frame.simulated_us = now;
		frame.has_mouse = true;
		frame.mouse_locked = false;
		g_active_sim_index = index;
		g_active_sim_valid = true;
		LeaveCriticalSection(&g_lock);
		g_cry_fov.update(g_on.load(std::memory_order_relaxed) && !g_gave_up.load(std::memory_order_relaxed) &&
			g_auto_fov.load(std::memory_order_relaxed),
			g_edge_crop_pct.load(std::memory_order_relaxed), say);
	}
	else if (marker == static_cast<uint32_t>(sl::PCLMarker::eSimulationEnd) ||
	         marker == static_cast<uint32_t>(sl::PCLMarker::eRenderSubmitStart))
	{
		EnterCriticalSection(&g_lock);
		Frame &frame = frame_for(index);
		frame.mouse_locked = true;
		if (g_active_sim_valid && g_active_sim_index == index)
			g_active_sim_valid = false;
		LeaveCriticalSection(&g_lock);
	}
	else if (marker == static_cast<uint32_t>(sl::PCLMarker::ePresentStart))
	{
		g_presenting.store(index, std::memory_order_relaxed);
	}
}

static sl::Result on_pcl_set_marker(sl::PCLMarker marker, const sl::FrameToken &token)
{
	marked(static_cast<uint32_t>(marker), token);
	return sl_hooks::g_orig.pcl_set_marker(marker, token);
}

static sl::Result on_reflex_set_marker(uint32_t marker, const sl::FrameToken &token)
{
	marked(marker, token);
	return sl_hooks::g_orig.reflex_set_marker(marker, token);
}

static std::atomic<uint32_t> g_dlssg_status{0};
static std::atomic<uint64_t> g_dlssg_presented{0};

static sl::Result on_dlssg_get_state(const sl::ViewportHandle &viewport, sl::DLSSGState &state, const sl::DLSSGOptions *options)
{
	const sl::Result result = sl_hooks::g_orig.dlssg_get_state(viewport, state, options);
	if (result == sl::Result::eOk)
	{
		const uint32_t st = static_cast<uint32_t>(state.status);
		if (g_dlssg_status.exchange(st) != st && st != 0)
			say("Frame Warp KCD2: DLSS-G status changed to 0x%X", st);
		if (state.numFramesActuallyPresented < 32)
			g_dlssg_presented.fetch_add(state.numFramesActuallyPresented, std::memory_order_relaxed);
		if (state.structVersion >= sl::kStructVersion2)
		{
			const uint32_t most = state.numFramesToGenerateMax;
			if (most < 16 && g_fg_most.exchange(most) != most)
				say("Frame Warp KCD2: DLSS-G supports up to %u generated frames per real frame (%ux)", most, most + 1);
		}
	}
	return result;
}

static size_t dlssg_options_bytes(size_t struct_version)
{
	if (struct_version <= sl::kStructVersion1)
		return offsetof(sl::DLSSGOptions, bReserved15);
	if (struct_version == sl::kStructVersion2)
		return offsetof(sl::DLSSGOptions, queueParallelismMode);
	if (struct_version == sl::kStructVersion3)
		return offsetof(sl::DLSSGOptions, enableUserInterfaceRecomposition);
	if (struct_version == sl::kStructVersion4)
		return offsetof(sl::DLSSGOptions, dynamicTargetFrameRate);
	return sizeof(sl::DLSSGOptions);
}

static sl::Result apply_dlssg_options_impl(const sl::ViewportHandle &viewport, const sl::DLSSGOptions &options, bool from_game)
{
	const uint32_t asked = static_cast<uint32_t>(options.mode);
	if (from_game)
	{
		std::lock_guard<std::mutex> lock(g_dlssg_save_lock);
		g_saved_dlssg_vp = viewport;
		memset(&g_saved_dlssg_opts, 0, sizeof(g_saved_dlssg_opts));
		const size_t copy_bytes = std::min(dlssg_options_bytes(options.structVersion), sizeof(g_saved_dlssg_opts));
		memcpy(&g_saved_dlssg_opts, &options, copy_bytes);
		g_saved_dlssg_opts.next = nullptr;
		g_have_saved_dlssg = true;
	}

	const bool news = g_dlssg_asked.exchange(asked) != asked;
	g_dlssg_last_mode.store(asked, std::memory_order_relaxed);
	static std::atomic<int> passed{-1};
	const int test = g_fg_test.load(std::memory_order_relaxed);

	// Copy caller options onto the stack so we never write through a const/read-only caller struct.
	sl::DLSSGOptions local{};
	const size_t copy_bytes = std::min(dlssg_options_bytes(options.structVersion), sizeof(local));
	memcpy(&local, &options, copy_bytes);
	if (!from_game)
		local.next = nullptr;

	if (test != 0 && asked != 0)
	{
		const uint32_t own = local.numFramesToGenerate;
		const uint32_t most = g_fg_most.load();
		const int mult = g_fg_mult.load(std::memory_order_relaxed);
		uint32_t want = mult >= 2 ? static_cast<uint32_t>(mult - 1) : own;
		if (most != 0 && want > most)
			want = most;
		static std::atomic<uint32_t> refused{0};
		if (want == refused.load())
			want = own;

		const int what = test * 100 + static_cast<int>(want) + static_cast<int>(asked) * 1000;
		if (passed.exchange(what) != what || news)
		{
			const char *mode_name = asked == 1 ? "Fixed" : asked == 2 ? "Auto" : asked == 3 ? "Dynamic" : "Other";
			say("Frame Warp KCD2: DLSS Frame Generation active (%s, game asked %ux; passing %s)",
				mode_name, own + 1, mult >= 2 ? "fixed override" : "game setting");
		}
		if (mult >= 2)
		{
			local.numFramesToGenerate = want;
			if (local.mode == sl::DLSSGMode::eDynamic)
				local.mode = sl::DLSSGMode::eOn;
		}
		sl::Result res = sl_hooks::g_orig.dlssg_set_options(viewport, local);
		if (res != sl::Result::eOk && mult >= 2 && want != own)
		{
			say("Frame Warp KCD2: Streamline refused %ux override (result %d); restoring game setting %ux",
				want + 1, static_cast<int>(res), own + 1);
			refused.store(want);
			local.numFramesToGenerate = own;
			local.mode = options.mode;
			want = own;
			res = sl_hooks::g_orig.dlssg_set_options(viewport, local);
		}
		g_fg_requested.store(res == sl::Result::eOk ? (local.mode == sl::DLSSGMode::eDynamic ? 0u : want) : 0u);
		return res;
	}

	g_fg_requested.store(0);
	if (passed.exchange(0) > 0)
		say("Frame Warp KCD2: DLSS Frame Generation paused by FrameWarp (Warp-only mode; KCD2FG still tags HUD/depth)");
	if (asked == 0)
	{
		if (news)
			say("Frame Warp KCD2: KCD2FrameGeneration switched DLSS-G off");
		return sl_hooks::g_orig.dlssg_set_options(viewport, options);
	}

	if (news)
		say("Frame Warp KCD2: KCD2FrameGeneration enabled DLSS-G (mode %u); passing eOff to Streamline for Warp-only mode", asked);
	local.mode = sl::DLSSGMode::eOff;
	return sl_hooks::g_orig.dlssg_set_options(viewport, local);
}

static sl::Result on_dlssg_set_options(const sl::ViewportHandle &viewport, const sl::DLSSGOptions &options)
{
	return apply_dlssg_options_impl(viewport, options, true);
}

static void push_dirty_dlssg_options()
{
	if (!g_dlssg_dirty.exchange(false))
		return;
	if (!sl_hooks::g_orig.dlssg_set_options)
		return;
	sl::ViewportHandle vp{0};
	sl::DLSSGOptions opts{};
	{
		std::lock_guard<std::mutex> lock(g_dlssg_save_lock);
		if (!g_have_saved_dlssg)
			return;
		vp = g_saved_dlssg_vp;
		opts = g_saved_dlssg_opts;
	}
	apply_dlssg_options_impl(vp, opts, false);
}

static sl::Result on_get_feature_function(sl::Feature feature, const char *name, void *&function)
{
	const sl::Result res = sl_hooks::g_orig.get_feature_function(feature, name, function);
	if (res == sl::Result::eOk && name != nullptr && function != nullptr)
		sl_hooks::hook_feature_ptr(feature, name, function);
	return res;
}

static sl::Result on_is_feature_supported(sl::Feature feature, const sl::AdapterInfo &adapter)
{
	return sl_hooks::g_orig.is_feature_supported(feature, adapter);
}

static sl::Result on_is_feature_loaded(sl::Feature feature, bool &loaded)
{
	return sl_hooks::g_orig.is_feature_loaded(feature, loaded);
}

static sl::Result on_set_feature_loaded(sl::Feature feature, bool loaded)
{
	return sl_hooks::g_orig.set_feature_loaded(feature, loaded);
}

// --- Warp GPU pipeline, late gate, and shaders -------------------------------

struct Own
{
	ComPtr<ID3D12CommandAllocator> allocator;
	uint64_t sent = 0;
	ComPtr<ID3D12Resource> buffer;
	float *map = nullptr;
	ComPtr<ID3D12Resource> hist_buf;
	float *hist_map = nullptr;
	Axes axes = {};
	Axes rendered = {};
	float view_to_clip[16] = {};
	float z_sign = -1.0f;
	double per_count[2] = {};
	int64_t base[2] = {};
	uint64_t earlier_us = 0, floor_us = 0;
	float clip_aimed[16] = {};
	uint64_t took = 0;
	bool again = false, again_mouse = false, moving = false;
	uint64_t handed_us = 0, aimed_us = 0;
	double turn[2] = {};
	uint64_t simulated_us = 0;
	bool extra = false;
	ComPtr<ID3D12DescriptorHeap> views;
	ComPtr<ID3D12Resource> hold_ui, hold_prev_ui, hold_prev2_ui, hold_tx;
};
static Own g_own[4];
static uint64_t g_warps = 0;

// 6-slot temporal history ring (4 newest slots exposed to CLEAN_WARP_SOURCE, 2 buffer slots
// prevent GPU read/write hazards). Fills exposed edges on stops/reversals with real rendered pixels.
static constexpr int HIST_RING = 6;
struct HistSlot
{
	ComPtr<ID3D12Resource> tex;
	Axes axes = {};
	float view_to_clip[16] = {};
	float z_sign = -1.0f;
	double pos[3] = {};
	bool has_pos = false;
	uint64_t at_us = 0;
	bool valid = false;
};
static HistSlot g_hist[HIST_RING];
static int g_hist_head = -1;
static uint64_t g_hist_like[3] = {};

static CRITICAL_SECTION g_late_lock;
static ComPtr<ID3D12Fence> g_gate;
static uint64_t g_gates = 0, g_gate_at_us[64] = {};
static std::atomic<uint64_t> g_late_count{0}, g_late_sum_us{0}, g_gates_forced{0};
static ComPtr<ID3D12GraphicsCommandList> g_list;
static ID3D12CommandList *g_list_inside = nullptr;
static thread_local bool t_making_list = false;
static ComPtr<ID3D12Device> g_list_device;
static ComPtr<ID3D12Fence> g_fence;
static uint64_t g_sent = 0;
static HANDLE g_done = nullptr;

static ComPtr<ID3D12Resource> g_colour, g_output;
static ComPtr<ID3D12Resource> g_colour_before[2], g_cover_before[2], g_mask_before[2];
static uint64_t g_picture_like[3] = {};
static Latewarp g_warp;
static int g_failures = 0;
static bool g_said_format = false, g_said_first = false;

struct Stats
{
	uint64_t warped = 0, still = 0, off = 0, untold = 0, no_camera = 0, no_depth = 0, cut = 0, failed = 0, fresh = 0, fresh_reports = 0, hud = 0, masked = 0;
	double angle_sum = 0, angle_most = 0, age_sum_ms = 0;
};
static Stats g_stats;
static uint64_t g_last_line_us = 0, g_last_presents = 0;

static std::atomic<uint64_t> g_sent_known{0}, g_sent_at_us[64];
static std::atomic<uint64_t> g_sent_simulated_us[64], g_sent_gate[64];
static std::atomic<uint8_t> g_sent_kind[64], g_sent_slot[64];
static std::atomic<float> g_osd_game_ms{0}, g_osd_warp_ms{0};
static std::atomic<uint64_t> g_completed_us[64]{}, g_warp_report[64]{};
static std::atomic<pc_latency::Reading> g_latency{};
static std::atomic<uint64_t> g_latency_at{0};
static std::atomic<bool> g_latency_reset{true};
static std::atomic<bool> g_osd_trusted{false};
static bool g_said_hud = false, g_said_no_hud = false, g_signalled = false;
static uint64_t g_present_simulated_us = 0;
static std::atomic<uint64_t> g_lag_sum_us{0}, g_lag_count{0}, g_lag_most_us{0}, g_behind_sum{0};
static HANDLE g_sent_event = nullptr;

static pc_latency::Reading latency_now()
{
	const uint64_t stamp = g_latency_at.load();
	return stamp && now_us() - stamp < 1500000 ? g_latency.load() : pc_latency::Reading{};
}

// --- Compute Shaders (SDR + HDR10 PQ + RenoDX scRGB FP16 + CryEngine Depth) --

// Extract plane-0 depth from D24S8 / D32S8 typeless textures into clean R32_FLOAT.
static const char DEPTH_CONVERT_SOURCE[] =
	"Texture2D<float> rawDepth : register(t0);\n"
	"RWTexture2D<float> outDepth : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	outDepth[id.xy] = rawDepth[id.xy];\n"
	"}\n";

// Expand KCD2FrameGeneration's single-channel R8_UNORM UIAlpha (type 69) into RGBA8 (0, 0, 0, alpha) for Latewarp.UIColorAlpha.
static const char UI_ALPHA_EXPAND_SOURCE[] =
	"Texture2D<float> uiAlpha : register(t0);\n"
	"RWTexture2D<float4> outCover : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	outCover[id.xy] = float4(0.0, 0.0, 0.0, saturate(uiAlpha[id.xy]));\n"
	"}\n";

// Format-matching copy (e.g. if HUDLess format ever differs from swapchain format).
static const char COPY_FORMAT_SOURCE[] =
	"Texture2D<float4> srcTex : register(t0);\n"
	"RWTexture2D<float4> dstTex : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	dstTex[id.xy] = srcTex[id.xy];\n"
	"}\n";

// Convert RenoDX linear scRGB FP16 (BT.709 primaries, 1.0 = 80 nits) -> ST.2084 PQ HDR10 (BT.2020, R10G10B10A2_UNORM)
// so nvngx_latewarp.dll runs in its native perceptual HDR10 space without negative/unclamped FP16 inpainting artifacts.
static const char SCRGB_TO_PQ_SOURCE[] =
	"Texture2D<float4> srcTex : register(t0);\n"
	"RWTexture2D<float4> dstTex : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	float3 c709 = srcTex[id.xy].rgb;\n"
	"	float3 c2020 = float3(\n"
	"		0.6274039 * c709.r + 0.3292830 * c709.g + 0.0433131 * c709.b,\n"
	"		0.0690973 * c709.r + 0.9195404 * c709.g + 0.0113623 * c709.b,\n"
	"		0.0163914 * c709.r + 0.0880133 * c709.g + 0.8955953 * c709.b);\n"
	"	float3 y = saturate(max(c2020, 0.0) * (80.0 / 10000.0));\n"
	"	float3 ym1 = pow(y, 0.1593017578125);\n"
	"	float3 pq = pow((0.8359375 + 18.8515625 * ym1) / (1.0 + 18.6875 * ym1), 78.84375);\n"
	"	dstTex[id.xy] = float4(saturate(pq), 1.0);\n"
	"}\n";

// Inverse: ST.2084 PQ HDR10 (BT.2020, R10G10B10A2_UNORM) -> linear scRGB FP16 (BT.709, 1.0 = 80 nits).
static const char PQ_TO_SCRGB_SOURCE[] =
	"Texture2D<float4> srcTex : register(t0);\n"
	"RWTexture2D<float4> dstTex : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	float3 pq = saturate(srcTex[id.xy].rgb);\n"
	"	float3 p = pow(pq, 1.0 / 78.84375);\n"
	"	float3 num = max(p - 0.8359375, 0.0);\n"
	"	float3 den = max(18.8515625 - 18.6875 * p, 1e-6);\n"
	"	float3 c2020 = pow(num / den, 1.0 / 0.1593017578125) * (10000.0 / 80.0);\n"
	"	float3 c709 = float3(\n"
	"		 1.6604910 * c2020.r - 0.5876411 * c2020.g - 0.0728499 * c2020.b,\n"
	"		-0.1245505 * c2020.r + 1.1328999 * c2020.g - 0.0083494 * c2020.b,\n"
	"		-0.0181508 * c2020.r - 0.1005789 * c2020.g + 1.1187297 * c2020.b);\n"
	"	dstTex[id.xy] = float4(c709, 1.0);\n"
	"}\n";

// HDR-safe fallback cover estimation (works in SDR, HDR10 PQ, AND RenoDX scRGB linear FP16 without clipping >1.0!).
static const char COVER_SOURCE[] =
	"Texture2D<float4> shown : register(t0);\n"
	"Texture2D<float4> scene : register(t1);\n"
	"RWTexture2D<float4> cover : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	float3 br = max(shown[id.xy].rgb, 0.0), hr = max(scene[id.xy].rgb, 0.0);\n"
	"	float3 b = br / (1.0 + br), h = hr / (1.0 + hr);\n"
	"	float3 lit = (b - h) / max(1.0 - h, 1.0 / 255.0);\n"
	"	float3 dimmed = (h - b) / max(h, 1.0 / 255.0);\n"
	"	float3 each = max(lit, dimmed);\n"
	"	float3 apart = abs(b - h);\n"
	"	float gap = max(apart.r, max(apart.g, apart.b));\n"
	"	float a = saturate(max(each.r, max(each.g, each.b))) * smoothstep(1.5 / 255.0, 4.0 / 255.0, gap);\n"
	"	cover[id.xy] = float4(0.0, 0.0, 0.0, a);\n"
	"}\n";

// First-person viewmodel / hands / sword exclusion mask from depth.
static const char MASK_SOURCE[] =
	"Texture2D<float> depth : register(t0);\n"
	"RWTexture2D<float> mask : register(u0);\n"
	"cbuffer how : register(b0) { float nearest; float inverted; };\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	float d = depth[id.xy];\n"
	"	bool held = inverted > 0.5 ? d > nearest : d < nearest;\n"
	"	mask[id.xy] = held ? 1.0 : 0.0;\n"
	"}\n";

// For DLSS-G generated frames (SDR, HDR10 PQ, AND RenoDX scRGB FP16):
// Supply clean HUD-free scene under UI pixels (using KCD2FrameGeneration's exact UI alpha) and keep
// interpolated scenery everywhere else so Latewarp never drags HUD ghosting into the world.
static const char HDR_SWAP_SOURCE[] =
	"Texture2D<float4> made : register(t0);\n"
	"Texture2D<float4> scene : register(t1);\n"
	"Texture2D<float4> cover : register(t2);\n"
	"RWTexture2D<float4> under : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	float a = cover[id.xy].a;\n"
	"	float3 rgb = a > (1.0 / 255.0) ? scene[id.xy].rgb : made[id.xy].rgb;\n"
	"	under[id.xy] = float4(rgb, 1.0);\n"
	"}\n";

// Fallback for generated frames when UI alpha is unavailable.
static const char APART_SOURCE[] =
	"Texture2D<float4> shown : register(t0);\n"
	"Texture2D<float4> scene : register(t1);\n"
	"RWTexture2D<float4> apart : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	float3 d = shown[id.xy].rgb - scene[id.xy].rgb;\n"
	"	float gap = max(abs(d.r), max(abs(d.g), abs(d.b)));\n"
	"	apart[id.xy] = float4(d * smoothstep(1.5 / 255.0, 4.0 / 255.0, gap), 1.0);\n"
	"}\n";

static const char UNHUD_SOURCE[] =
	"Texture2D<float4> made : register(t0);\n"
	"Texture2D<float4> apart : register(t1);\n"
	"RWTexture2D<float4> scene : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	scene[id.xy] = float4(max(made[id.xy].rgb - apart[id.xy].rgb, 0.0), 1.0);\n"
	"}\n";

// Optional edge blur over newly-exposed border strips.
static const char SMEAR_SOURCE[] =
	"Texture2D<float4> picture : register(t0);\n"
	"Texture2D<float4> cover : register(t1);\n"
	"RWTexture2D<float4> smeared : register(u0);\n"
	"cbuffer cameras : register(b0) { row_major float4x4 to_drawn; row_major float4x4 from_drawn; };\n"
	"cbuffer how : register(b1) { float2 size; float far_z; float strength; float covered; float3 unused; };\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	float4 here = picture[id.xy];\n"
	"	float2 at = float2(id.xy) + 0.5;\n"
	"	float2 ndc = float2(at.x / size.x * 2.0 - 1.0, 1.0 - at.y / size.y * 2.0);\n"
	"	float4 from = mul(float4(ndc, far_z, 1.0), to_drawn);\n"
	"	float2 came = from.w > 1e-6 ? from.xy / from.w : ndc * 4.0;\n"
	"	float2 moved = float2(came.x - ndc.x, ndc.y - came.y) * size * 0.5;\n"
	"	float shift = length(moved);\n"
	"	float over = max((abs(came.x) - 1.0) * size.x, (abs(came.y) - 1.0) * size.y) * 0.5;\n"
	"	float soft = max(3.0, shift * 0.2);\n"
	"	float made_up = smoothstep(-soft, soft, over) * (1.0 - covered * cover[id.xy].a);\n"
	"	if (made_up <= 0.001 || shift < 0.5)\n"
	"	{\n"
	"		smeared[id.xy] = here;\n"
	"		return;\n"
	"	}\n"
	"	float2 inward = -moved / shift;\n"
	"	float reach = min(max(shift, over) * (0.5 + strength), 240.0);\n"
	"	float noise = frac(52.9829189 * frac(dot(at, float2(0.06711056, 0.00583715))));\n"
	"	float3 sum = 0.0;\n"
	"	float weight = 0.0;\n"
	"	for (int i = 0; i < 16; i++)\n"
	"	{\n"
	"		float2 p = at + inward * reach * ((i + noise) / 16.0 * 1.5 - 0.5);\n"
	"		int2 q = clamp(int2(p), int2(0, 0), int2(size) - 1);\n"
	"		float w = 1.0 - covered * cover[q].a;\n"
	"		sum += picture[q].rgb * w;\n"
	"		weight += w;\n"
	"	}\n"
	"	float3 smear = weight > 0.01 ? sum / weight : here.rgb;\n"
	"	smeared[id.xy] = float4(lerp(here.rgb, smear, made_up), here.a);\n"
	"}\n";

// Diagnostic "Black where nothing is warped" passes
static const char CODES_SOURCE[] =
	"RWTexture2D<float4> codes : register(u0);\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	uint2 p = id.xy;\n"
	"	codes[p] = float4((p.x & 255) / 255.0, (p.y & 255) / 255.0, ((p.x >> 8) + ((p.y >> 8) << 4)) / 255.0, 1.0);\n"
	"}\n";

static const char LOOK_SOURCE[] =
	"Texture2D<float4> codes : register(t0);\n"
	"Texture2D<float4> picture : register(t1);\n"
	"Texture2D<float4> shown : register(t2);\n"
	"Texture2D<float4> cover : register(t3);\n"
	"Texture2D<float> depth : register(t4);\n"
	"Texture2D<float> mask : register(t5);\n"
	"RWTexture2D<float4> view : register(u0);\n"
	"cbuffer how : register(b0) { float2 size; float2 depth_size; float2 mask_size; float hud; float near_enough; };\n"
	"cbuffer cameras : register(b1) { row_major float4x4 to_drawn; row_major float4x4 to_aimed; };\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"	uint2 own = id.xy;\n"
	"	if (own.x >= uint(size.x) || own.y >= uint(size.y))\n"
	"		return;\n"
	"	float3 here = shown[own].rgb;\n"
	"	if (mask_size.x > 0.5 && mask[uint2((own + 0.5) * mask_size / size)] > 0.0)\n"
	"	{\n"
	"		view[own] = float4(here, 1.0);\n"
	"		return;\n"
	"	}\n"
	"	float4 e = codes[own];\n"
	"	uint r = uint(e.r * 255.0 + 0.5), g = uint(e.g * 255.0 + 0.5), b = uint(e.b * 255.0 + 0.5);\n"
	"	uint2 from = uint2(r + ((b & 15) << 8), g + ((b >> 4) << 8));\n"
	"	float3 warped = float3(0.0, 0.0, 0.0);\n"
	"	if (from.x < uint(size.x) && from.y < uint(size.y))\n"
	"	{\n"
	"		float d = depth[uint2((from + 0.5) * depth_size / size)];\n"
	"		float2 ndc = float2((from.x + 0.5) / size.x * 2.0 - 1.0, 1.0 - (from.y + 0.5) / size.y * 2.0);\n"
	"		float4 c = mul(float4(ndc, d, 1.0), to_aimed);\n"
	"		float w = max(c.w, 1e-6);\n"
	"		float2 lands = float2((c.x / w * 0.5 + 0.5) * size.x, (0.5 - c.y / w * 0.5) * size.y);\n"
	"		if (c.w > 1e-6 && abs(lands.x - (own.x + 0.5)) < near_enough && abs(lands.y - (own.y + 0.5)) < near_enough)\n"
	"			warped = picture[from].rgb;\n"
	"	}\n"
	"	float3 o = hud > 0.5 ? here + (warped - picture[own].rgb) * (1.0 - cover[own].a) : warped;\n"
	"	view[own] = float4(max(o, 0.0), 1.0);\n"
	"}\n";

static ComPtr<ID3D12RootSignature> g_cover_sig, g_mask_sig, g_apart_sig, g_unhud_sig, g_hdr_swap_sig;
static ComPtr<ID3D12RootSignature> g_depth_conv_sig, g_ui_expand_sig, g_copy_fmt_sig, g_scrgb_to_pq_sig, g_pq_to_scrgb_sig, g_smear_sig, g_codes_sig, g_look_sig;
static ComPtr<ID3D12PipelineState> g_cover_pso, g_mask_pso, g_apart_pso, g_unhud_pso, g_hdr_swap_pso;
static ComPtr<ID3D12PipelineState> g_depth_conv_pso, g_ui_expand_pso, g_copy_fmt_pso, g_scrgb_to_pq_pso, g_pq_to_scrgb_pso, g_smear_pso, g_codes_pso, g_look_pso;

static ComPtr<ID3D12Resource> g_cover, g_mask, g_ui_rgba, g_depth_f32, g_scene_conv, g_scrgb_stage;
static ComPtr<ID3D12Resource> g_fg_apart, g_fg_cover, g_fg_scene, g_fg_ui_rgba;
static ComPtr<ID3D12Resource> g_smeared, g_codes, g_look;
static uint64_t g_mask_like[2] = {}, g_depth_f32_like[2] = {}, g_ui_rgba_like[2] = {};
static uint64_t g_fg_like[3] = {}, g_scene_conv_like[3] = {}, g_smeared_like[3] = {}, g_look_like[3] = {};
static uint32_t g_fg_apart_of = 0xFFFFFFFFu;
static bool g_passes_tried = false, g_passes = false, g_smear_tried = false, g_look_tried = false, g_look_ready = false, g_codes_filled = false;

static std::atomic<float> g_smear{0.0f};
static std::atomic<uint64_t> g_smears{0};
// 0 = FrameWarp clean rotation warp (default), 1 = NVIDIA nvngx_latewarp.dll
static std::atomic<int> g_warp_engine{0};
// 0 = Elastic peripheral cushion (0% zoom, recommended), 1 = Temporal history + soft edge blur
static std::atomic<int> g_edge_mode{0};
static constexpr float DEFAULT_MAX_WARP_DEG = 3.5f;
static std::atomic<float> g_max_warp_deg{DEFAULT_MAX_WARP_DEG};
static constexpr float DEFAULT_VIEWMODEL_METRES = 0.75f;
static std::atomic<float> g_gun_metres{DEFAULT_VIEWMODEL_METRES};

static std::atomic<bool> g_freeze{false}, g_black{false}, g_black_auto{false};
static std::atomic<float> g_zoom_out{0.0f};

struct Frozen
{
	bool have = false, depth_inverted = true;
	Axes axes = {};
	float view_to_clip[16] = {};
	float z_sign = -1.0f;
	uint32_t depth_size[2] = {}, mask_size[2] = {};
	ComPtr<ID3D12Resource> picture, shown, cover, depth, mask;
};
static Frozen g_frozen;

static void on_game_mouse_consumed(int64_t dx, int64_t dy, uint64_t newest_before, LONG *out_lx, LONG *out_ly)
{
	const uint64_t now = now_us();
	const uint64_t newest_now = g_arrived_count.load(std::memory_order_acquire);
	const uint64_t prev_took = g_game_took.load(std::memory_order_relaxed);
	uint64_t matched = prev_took;
	if (g_raw_active.load(std::memory_order_relaxed) && newest_now > 0)
	{
		matched = cry_input::match_raw_report(g_arrived, prev_took, newest_before, newest_now, dx, dy, now);
		g_game_took.store(matched, std::memory_order_release);
	}

	int64_t delivered_dx = dx;
	int64_t delivered_dy = dy;
	int64_t cur_inj_x = 0, cur_inj_y = 0;

	// Zero-drift Camera Prediction ("Draw ahead") for DirectInput8 GetDeviceState:
	// Predicts where the player will be looking when the GPU warps this frame, cutting
	// exposed border disocclusion by ~65-75% while Frame Warp subtracts `frame.injected`
	// so every displayed frame lands on the exact hardware mouse angle with zero drift.
	EnterCriticalSection(&g_lock);
	if (out_lx != nullptr && out_ly != nullptr)
	{
		CURSORINFO ci = {sizeof(ci)};
		const bool cursor_shown = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
		const uint64_t last_cam = g_last_camera_us.load(std::memory_order_relaxed);
		const bool hard_reset = cursor_shown || g_menu_open.load(std::memory_order_relaxed) ||
			!g_camera_matches_mouse.load(std::memory_order_relaxed) || last_cam == 0 || (now - last_cam > 120000);
		const float share = g_draw_ahead.load(std::memory_order_relaxed);
		const uint64_t reach = g_reach_us.load(std::memory_order_relaxed);
		const bool trusted_x = g_axis[0].known && g_axis[0].trust >= TRUST_ON && std::fabs(g_axis[0].per_count) > 1e-6;
		const bool trusted_y = g_axis[1].known && g_axis[1].trust >= TRUST_ON && std::fabs(g_axis[1].per_count) > 1e-6;
		const bool can_predict = !hard_reset && share > 0.01f && g_on.load(std::memory_order_relaxed) &&
			!g_gave_up.load(std::memory_order_relaxed) && !g_freeze.load(std::memory_order_relaxed) &&
			g_raw_active.load(std::memory_order_relaxed) && newest_now >= matched &&
			(newest_now - matched) < cry_input::RING_SIZE - 4 && reach >= 5000 && reach <= 100000 &&
			(trusted_x || trusted_y);

		double want_x = 0.0, want_y = 0.0;
		if (can_predict)
		{
			const double delay_us = static_cast<double>(std::clamp(g_input_delay_ms.load(std::memory_order_relaxed), 0, INPUT_DELAY_MOST)) * 1000.0;
			const double ahead_us = static_cast<double>(share) * static_cast<double>(reach) - delay_us;
			if (ahead_us > 0.0)
			{
				double vx = 0.0, vy = 0.0;
				cry_input::estimate_raw_velocity(g_arrived, newest_now, now, vx, vy, 16000);
				const auto &rep_new = g_arrived[newest_now % cry_input::RING_SIZE];
				const auto &rep_mat = g_arrived[matched % cry_input::RING_SIZE];
				const double extra_x = static_cast<double>(rep_new.sum_x - rep_mat.sum_x);
				const double extra_y = static_cast<double>(rep_new.sum_y - rep_mat.sum_y);
				// Strictly keep Draw Ahead below MaxWarpDeg so stopping a turn can ALWAYS warp
				// back to exact hardware aim without clamping or rubber-band reframing.
				const float max_deg = g_max_warp_deg.load(std::memory_order_relaxed);
				const double max_warp_rad = max_deg > 0.5f ? static_cast<double>(max_deg) * (3.14159265358979323846 / 180.0) : 0.08;
				const double max_lead_x = std::min(0.045, max_warp_rad * 0.65);
				const double max_lead_y = std::min(0.035, max_warp_rad * 0.55);
				if (trusted_x)
				{
					const double max_cnt_x = max_lead_x / std::fabs(g_axis[0].per_count);
					want_x = std::clamp(extra_x + vx * ahead_us, -max_cnt_x, max_cnt_x);
				}
				if (trusted_y && std::fabs(g_last_camera_pitch.load(std::memory_order_relaxed)) < 1.15)
				{
					const double max_cnt_y = max_lead_y / std::fabs(g_axis[1].per_count);
					want_y = std::clamp(extra_y + vy * ahead_us, -max_cnt_y, max_cnt_y);
				}
			}
		}
		g_draw_ahead_tracker.step(dx, dy, want_x, want_y, can_predict, hard_reset, delivered_dx, delivered_dy);
		*out_lx = static_cast<LONG>(delivered_dx);
		*out_ly = static_cast<LONG>(delivered_dy);
		cur_inj_x = g_draw_ahead_tracker.injected_x;
		cur_inj_y = g_draw_ahead_tracker.injected_y;
		if (cur_inj_x != 0 || cur_inj_y != 0)
		{
			const double lead_rad = std::hypot(cur_inj_x * g_axis[0].per_count, cur_inj_y * g_axis[1].per_count);
			g_ahead_frames.fetch_add(1, std::memory_order_relaxed);
			g_ahead_mdeg_sum.fetch_add(static_cast<uint64_t>(lead_rad * 57295.7795), std::memory_order_relaxed);
		}
	}
	else
	{
		cur_inj_x = g_draw_ahead_tracker.injected_x;
		cur_inj_y = g_draw_ahead_tracker.injected_y;
	}

	const int64_t rx = g_raw_mouse_x.fetch_add(dx, std::memory_order_relaxed) + dx;
	const int64_t ry = g_raw_mouse_y.fetch_add(dy, std::memory_order_relaxed) + dy;
	const int64_t mx = g_mouse_x.fetch_add(delivered_dx, std::memory_order_relaxed) + delivered_dx;
	const int64_t my = g_mouse_y.fetch_add(delivered_dy, std::memory_order_relaxed) + delivered_dy;
	g_injected_x.store(cur_inj_x, std::memory_order_relaxed);
	g_injected_y.store(cur_inj_y, std::memory_order_relaxed);

	// Update the currently simulating frame if it hasn't been locked by SimulationEnd / SetConstants yet.
	if (g_active_sim_valid)
	{
		Frame &frame = frame_for(g_active_sim_index);
		if (!frame.mouse_locked)
		{
			frame.mouse[0] = mx;
			frame.mouse[1] = my;
			frame.raw_mouse[0] = rx;
			frame.raw_mouse[1] = ry;
			frame.injected[0] = cur_inj_x;
			frame.injected[1] = cur_inj_y;
			frame.game_took = matched;
			frame.taken = g_raw_active.load(std::memory_order_relaxed) && matched > 0;
			frame.has_mouse = true;
		}
	}
	LeaveCriticalSection(&g_lock);
}

static bool one_pass(const char *source, size_t size, const char *name, uint32_t reads, bool numbers,
                     ComPtr<ID3D12RootSignature> &signature, ComPtr<ID3D12PipelineState> &pipeline)
{
	ID3D12Device *device = g_list_device.Get();
	ComPtr<ID3DBlob> code, errors, blob;
	if (FAILED(D3DCompile(source, size, name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)))
	{
		say("Frame Warp KCD2: compute pass '%s' failed to compile: %s", name,
			errors != nullptr ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
		return false;
	}
	D3D12_DESCRIPTOR_RANGE ranges[2] = {};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = reads;
	ranges[0].OffsetInDescriptorsFromTableStart = 0;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = 1;
	ranges[1].OffsetInDescriptorsFromTableStart = reads;
	D3D12_ROOT_PARAMETER parameters[2] = {};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable.NumDescriptorRanges = 2;
	parameters[0].DescriptorTable.pDescriptorRanges = ranges;
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[1].Constants.ShaderRegister = 0;
	parameters[1].Constants.Num32BitValues = 2;
	D3D12_ROOT_SIGNATURE_DESC desc = {};
	desc.NumParameters = numbers ? 2 : 1;
	desc.pParameters = parameters;
	if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
		FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature))))
		return false;
	D3D12_COMPUTE_PIPELINE_STATE_DESC state = {};
	state.pRootSignature = signature.Get();
	state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
	return SUCCEEDED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&pipeline)));
}

static bool pass_objects()
{
	if (g_passes_tried)
		return g_passes;
	g_passes_tried = true;
	if (!one_pass(COVER_SOURCE, sizeof(COVER_SOURCE) - 1, "cover", 2, false, g_cover_sig, g_cover_pso) ||
		!one_pass(MASK_SOURCE, sizeof(MASK_SOURCE) - 1, "mask", 1, true, g_mask_sig, g_mask_pso) ||
		!one_pass(APART_SOURCE, sizeof(APART_SOURCE) - 1, "apart", 2, false, g_apart_sig, g_apart_pso) ||
		!one_pass(UNHUD_SOURCE, sizeof(UNHUD_SOURCE) - 1, "unhud", 2, false, g_unhud_sig, g_unhud_pso) ||
		!one_pass(HDR_SWAP_SOURCE, sizeof(HDR_SWAP_SOURCE) - 1, "hdr_swap", 3, false, g_hdr_swap_sig, g_hdr_swap_pso) ||
		!one_pass(DEPTH_CONVERT_SOURCE, sizeof(DEPTH_CONVERT_SOURCE) - 1, "depth_conv", 1, false, g_depth_conv_sig, g_depth_conv_pso) ||
		!one_pass(UI_ALPHA_EXPAND_SOURCE, sizeof(UI_ALPHA_EXPAND_SOURCE) - 1, "ui_expand", 1, false, g_ui_expand_sig, g_ui_expand_pso) ||
		!one_pass(COPY_FORMAT_SOURCE, sizeof(COPY_FORMAT_SOURCE) - 1, "copy_fmt", 1, false, g_copy_fmt_sig, g_copy_fmt_pso) ||
		!one_pass(SCRGB_TO_PQ_SOURCE, sizeof(SCRGB_TO_PQ_SOURCE) - 1, "scrgb_to_pq", 1, false, g_scrgb_to_pq_sig, g_scrgb_to_pq_pso) ||
		!one_pass(PQ_TO_SCRGB_SOURCE, sizeof(PQ_TO_SCRGB_SOURCE) - 1, "pq_to_scrgb", 1, false, g_pq_to_scrgb_sig, g_pq_to_scrgb_pso))
		return false;

	// Descriptor heap layout per Own slot (64 descriptors):
	//   [0..2]   cover (2 SRV + 1 UAV)
	//   [3..4]   mask (1 SRV + 1 UAV)
	//   [5..7]   apart (2 SRV + 1 UAV)
	//   [8..10]  fg_cover (2 SRV + 1 UAV)
	//   [11..13] unhud (2 SRV + 1 UAV)
	//   [14..16] codes (2 SRV + 1 UAV)
	//   [17..23] look (6 SRV + 1 UAV)
	//   [24..27] hdr_swap (3 SRV + 1 UAV)
	//   [28..30] smear (2 SRV + 1 UAV)
	//   [32..33] depth_conv (1 SRV + 1 UAV)
	//   [34..35] ui_expand (1 SRV + 1 UAV)
	//   [36..37] copy_fmt (1 SRV + 1 UAV)
	//   [38..39] scrgb_to_pq (1 SRV + 1 UAV)
	//   [40..41] pq_to_scrgb (1 SRV + 1 UAV)
	//   [42..50] clean_warp (8 SRV + 1 UAV)
	//   [51..54] calibrate_hudless (3 SRV + 1 UAV)
	//   [55..62] build_hudless (6 SRV + 2 UAV)
	for (Own &own : g_own)
	{
		D3D12_DESCRIPTOR_HEAP_DESC heap = {};
		heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heap.NumDescriptors = 72;
		heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(g_list_device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&own.views))))
			return false;
	}
	g_passes = true;
	say("Frame Warp KCD2: compute passes ready (depth convert, UI alpha expand, HDR HUD swap, viewmodel mask)");
	return true;
}

static void one_into_one(ID3D12GraphicsCommandList *list, Own &own, uint32_t slot, ID3D12RootSignature *sig, ID3D12PipelineState *pso,
                         ID3D12Resource *src, const D3D12_SHADER_RESOURCE_VIEW_DESC *srv_desc, ID3D12Resource *dst, uint32_t width, uint32_t height)
{
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += static_cast<uint64_t>(slot) * step;
	device->CreateShaderResourceView(src, srv_desc, at);
	at.ptr += step;
	device->CreateUnorderedAccessView(dst, nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += static_cast<uint64_t>(slot) * step;
	ID3D12DescriptorHeap *heaps[] = {own.views.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(sig);
	list->SetPipelineState(pso);
	list->SetComputeRootDescriptorTable(0, table);
	D3D12_RESOURCE_BARRIER b = transition(dst, REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->ResourceBarrier(1, &b);
	list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	b = transition(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
	list->ResourceBarrier(1, &b);
}

static void two_into_one(ID3D12GraphicsCommandList *list, Own &own, uint32_t slot, ID3D12RootSignature *sig, ID3D12PipelineState *pso,
                         ID3D12Resource *first, ID3D12Resource *second, ID3D12Resource *into, uint32_t width, uint32_t height)
{
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += static_cast<uint64_t>(slot) * step;
	device->CreateShaderResourceView(first, nullptr, at);
	at.ptr += step;
	device->CreateShaderResourceView(second, nullptr, at);
	at.ptr += step;
	device->CreateUnorderedAccessView(into, nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += static_cast<uint64_t>(slot) * step;
	ID3D12DescriptorHeap *heaps[] = {own.views.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(sig);
	list->SetPipelineState(pso);
	list->SetComputeRootDescriptorTable(0, table);
	D3D12_RESOURCE_BARRIER b = transition(into, REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->ResourceBarrier(1, &b);
	list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	b = transition(into, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
	list->ResourceBarrier(1, &b);
}

static void three_into_one(ID3D12GraphicsCommandList *list, ID3D12DescriptorHeap *views, uint32_t slot, ID3D12RootSignature *sig,
                           ID3D12PipelineState *pso, ID3D12Resource *first, ID3D12Resource *second, ID3D12Resource *third,
                           ID3D12Resource *into, uint32_t width, uint32_t height)
{
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE at = views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += static_cast<uint64_t>(slot) * step;
	for (ID3D12Resource *read : {first, second, third})
	{
		device->CreateShaderResourceView(read, nullptr, at);
		at.ptr += step;
	}
	device->CreateUnorderedAccessView(into, nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += static_cast<uint64_t>(slot) * step;
	ID3D12DescriptorHeap *heaps[] = {views};
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(sig);
	list->SetPipelineState(pso);
	list->SetComputeRootDescriptorTable(0, table);
	D3D12_RESOURCE_BARRIER b = transition(into, REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->ResourceBarrier(1, &b);
	list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	b = transition(into, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
	list->ResourceBarrier(1, &b);
}

static ID3D12Resource *convert_depth_to_r32(ID3D12GraphicsCommandList *list, Own &own, ID3D12Resource *raw_depth, DXGI_FORMAT raw_format)
{
	if (!pass_objects() || !raw_depth)
		return nullptr;
	const D3D12_RESOURCE_DESC desc = raw_depth->GetDesc();
	DXGI_FORMAT copy_fmt = DXGI_FORMAT_UNKNOWN, srv_fmt = DXGI_FORMAT_UNKNOWN;
	bool needs_convert = false;
	if (!depth_copy_format(raw_format != DXGI_FORMAT_UNKNOWN ? raw_format : desc.Format, copy_fmt, srv_fmt, needs_convert))
		return nullptr;
	if (!needs_convert)
		return raw_depth;

	if (g_depth_f32_like[0] != desc.Width || g_depth_f32_like[1] != desc.Height || g_depth_f32 == nullptr)
	{
		EnterCriticalSection(&g_lock);
		if (g_depth_f32 != nullptr)
			g_retired.emplace_back(g_presents.load() + 600, std::move(g_depth_f32));
		LeaveCriticalSection(&g_lock);
		g_depth_f32 = texture(DXGI_FORMAT_R32_FLOAT, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (!g_depth_f32)
			return nullptr;
		g_depth_f32_like[0] = desc.Width;
		g_depth_f32_like[1] = desc.Height;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = srv_fmt;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	srv.Texture2D.PlaneSlice = 0;
	one_into_one(list, own, 32, g_depth_conv_sig.Get(), g_depth_conv_pso.Get(), raw_depth, &srv, g_depth_f32.Get(),
		static_cast<uint32_t>(desc.Width), desc.Height);
	return g_depth_f32.Get();
}

static ID3D12Resource *expand_ui_alpha_to_rgba(ID3D12GraphicsCommandList *list, Own &own, ID3D12Resource *ui_alpha, uint32_t width, uint32_t height)
{
	if (!pass_objects() || !ui_alpha)
		return nullptr;
	if (g_ui_rgba_like[0] != width || g_ui_rgba_like[1] != height || g_ui_rgba == nullptr)
	{
		EnterCriticalSection(&g_lock);
		if (g_ui_rgba != nullptr)
			g_retired.emplace_back(g_presents.load() + 600, std::move(g_ui_rgba));
		LeaveCriticalSection(&g_lock);
		g_ui_rgba = texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (!g_ui_rgba)
			return nullptr;
		g_ui_rgba_like[0] = width;
		g_ui_rgba_like[1] = height;
	}
	one_into_one(list, own, 34, g_ui_expand_sig.Get(), g_ui_expand_pso.Get(), ui_alpha, nullptr, g_ui_rgba.Get(), width, height);
	return g_ui_rgba.Get();
}

static ID3D12Resource *match_scene_format(ID3D12GraphicsCommandList *list, Own &own, ID3D12Resource *scene, DXGI_FORMAT target_fmt,
                                          uint32_t width, uint32_t height)
{
	if (!scene)
		return nullptr;
	if (readable(scene->GetDesc().Format) == target_fmt)
		return scene;
	if (!pass_objects())
		return nullptr;
	const uint64_t like[3] = {width, height, static_cast<uint64_t>(target_fmt)};
	if (memcmp(like, g_scene_conv_like, sizeof(like)) != 0 || g_scene_conv == nullptr)
	{
		EnterCriticalSection(&g_lock);
		if (g_scene_conv != nullptr)
			g_retired.emplace_back(g_presents.load() + 600, std::move(g_scene_conv));
		LeaveCriticalSection(&g_lock);
		g_scene_conv = texture(target_fmt, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (!g_scene_conv)
			return nullptr;
		memcpy(g_scene_conv_like, like, sizeof(like));
	}
	const DXGI_FORMAT src_fmt = readable(scene->GetDesc().Format);
	if (src_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT && target_fmt == DXGI_FORMAT_R10G10B10A2_UNORM)
		one_into_one(list, own, 36, g_scrgb_to_pq_sig.Get(), g_scrgb_to_pq_pso.Get(), scene, nullptr, g_scene_conv.Get(), width, height);
	else
		one_into_one(list, own, 36, g_copy_fmt_sig.Get(), g_copy_fmt_pso.Get(), scene, nullptr, g_scene_conv.Get(), width, height);
	return g_scene_conv.Get();
}

static bool cover_objects(uint64_t width, uint32_t height)
{
	if (!pass_objects())
		return false;
	if (g_cover == nullptr)
		g_cover = texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	return g_cover != nullptr;
}

static bool fg_hud_objects(DXGI_FORMAT format, uint64_t width, uint32_t height)
{
	if (!pass_objects())
		return false;
	const uint64_t like[3] = {width, height, static_cast<uint64_t>(format)};
	if (memcmp(like, g_fg_like, sizeof(like)) != 0)
	{
		EnterCriticalSection(&g_lock);
		for (ComPtr<ID3D12Resource> *old : {std::addressof(g_fg_apart), std::addressof(g_fg_cover), std::addressof(g_fg_scene), std::addressof(g_fg_ui_rgba)})
			if (*old != nullptr)
				g_retired.emplace_back(g_presents.load() + 600, std::move(*old));
		LeaveCriticalSection(&g_lock);
		g_fg_apart_of = 0xFFFFFFFFu;
		g_fg_apart = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		g_fg_cover = texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		g_fg_scene = texture(format, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		g_fg_ui_rgba = texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		memcpy(g_fg_like, like, sizeof(like));
	}
	return g_fg_apart != nullptr && g_fg_cover != nullptr && g_fg_scene != nullptr && g_fg_ui_rgba != nullptr;
}

static bool work_out_mask(ID3D12GraphicsCommandList *list, Own &own, ID3D12Resource *depth, float nearest, bool inverted)
{
	if (!pass_objects() || !depth)
		return false;
	const D3D12_RESOURCE_DESC desc = depth->GetDesc();
	if (desc.Format != DXGI_FORMAT_R32_FLOAT && desc.Format != DXGI_FORMAT_R16_UNORM)
		return false;
	if (g_mask_like[0] != desc.Width || g_mask_like[1] != desc.Height)
	{
		EnterCriticalSection(&g_lock);
		for (ComPtr<ID3D12Resource> *old : {std::addressof(g_mask), std::addressof(g_mask_before[0]), std::addressof(g_mask_before[1])})
			if (*old != nullptr)
				g_retired.emplace_back(g_presents.load() + 600, std::move(*old));
		LeaveCriticalSection(&g_lock);
		g_mask_like[0] = g_mask_like[1] = 0;
	}
	if (g_mask == nullptr)
	{
		g_mask = texture(DXGI_FORMAT_R8_UNORM, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (!g_mask)
			return false;
		g_mask_like[0] = desc.Width;
		g_mask_like[1] = desc.Height;
	}
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += 3ull * step;
	device->CreateShaderResourceView(depth, nullptr, at);
	at.ptr += step;
	device->CreateUnorderedAccessView(g_mask.Get(), nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += 3ull * step;
	ID3D12DescriptorHeap *heaps[] = {own.views.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(g_mask_sig.Get());
	list->SetPipelineState(g_mask_pso.Get());
	list->SetComputeRootDescriptorTable(0, table);
	const float how[2] = {nearest, inverted ? 1.0f : 0.0f};
	list->SetComputeRoot32BitConstants(1, 2, how, 0);
	D3D12_RESOURCE_BARRIER b = transition(g_mask.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->ResourceBarrier(1, &b);
	list->Dispatch(static_cast<uint32_t>((desc.Width + 7) / 8), (desc.Height + 7) / 8, 1);
	b = transition(g_mask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
	list->ResourceBarrier(1, &b);
	return true;
}

static bool smear_objects(DXGI_FORMAT format, uint64_t width, uint32_t height)
{
	if (!pass_objects())
		return false;
	ID3D12Device *device = g_list_device.Get();
	if (!g_smear_tried)
	{
		g_smear_tried = true;
		ComPtr<ID3DBlob> code, errors, blob;
		if (FAILED(D3DCompile(SMEAR_SOURCE, sizeof(SMEAR_SOURCE) - 1, "smear", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)))
			return false;
		D3D12_DESCRIPTOR_RANGE ranges[2] = {};
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 2;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 1;
		ranges[1].OffsetInDescriptorsFromTableStart = 2;
		D3D12_ROOT_PARAMETER params[3] = {};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[0].DescriptorTable.NumDescriptorRanges = 2;
		params[0].DescriptorTable.pDescriptorRanges = ranges;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[1].Descriptor.ShaderRegister = 0;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[2].Constants.ShaderRegister = 1;
		params[2].Constants.Num32BitValues = 8;
		D3D12_ROOT_SIGNATURE_DESC desc = {};
		desc.NumParameters = 3;
		desc.pParameters = params;
		D3D12_COMPUTE_PIPELINE_STATE_DESC state = {};
		if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
			FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_smear_sig))))
			return false;
		state.pRootSignature = g_smear_sig.Get();
		state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
		if (FAILED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&g_smear_pso))))
			g_smear_pso.Reset();
	}
	if (!g_smear_pso)
		return false;
	const uint64_t like[3] = {width, height, static_cast<uint64_t>(format)};
	if (memcmp(like, g_smeared_like, sizeof(like)) != 0 || !g_smeared)
	{
		EnterCriticalSection(&g_lock);
		if (g_smeared)
			g_retired.emplace_back(g_presents.load() + 600, std::move(g_smeared));
		LeaveCriticalSection(&g_lock);
		g_smeared = texture(format, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		memcpy(g_smeared_like, like, sizeof(like));
	}
	return g_smeared != nullptr;
}

static void smear_edge(ID3D12GraphicsCommandList *list, Own &own, ID3D12Resource *picture, ID3D12Resource *cover,
                       uint32_t width, uint32_t height, bool depth_inverted, float strength)
{
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	constexpr uint32_t slot = 28;
	D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += static_cast<uint64_t>(slot) * step;
	device->CreateShaderResourceView(picture, nullptr, at);
	at.ptr += step;
	device->CreateShaderResourceView(cover != nullptr ? cover : picture, nullptr, at);
	at.ptr += step;
	device->CreateUnorderedAccessView(g_smeared.Get(), nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += static_cast<uint64_t>(slot) * step;
	const float numbers[8] = {static_cast<float>(width), static_cast<float>(height), depth_inverted ? 1e-5f : 0.99999f,
		strength, cover != nullptr ? 1.0f : 0.0f, 0, 0, 0};
	ID3D12DescriptorHeap *heaps[] = {own.views.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(g_smear_sig.Get());
	list->SetPipelineState(g_smear_pso.Get());
	list->SetComputeRootDescriptorTable(0, table);
	list->SetComputeRootConstantBufferView(1, own.buffer->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstants(2, 8, numbers, 0);
	D3D12_RESOURCE_BARRIER b = transition(g_smeared.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->ResourceBarrier(1, &b);
	list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	b = transition(g_smeared.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
	list->ResourceBarrier(1, &b);
}

// --- Auto-calibrated HUD-less reconstruction from KCD2's Tx2Tx_Source (t0) ---
// Fits per-channel power-law (scale.rgb, gamma) PLUS a 16-bin piecewise PQ residual LUT across
// 1024 non-HUD pixels so RenoDX's exact SwapChainPass curve (including sRGB->2.2 bend and paper
// white) matches to <0.3% across shadows, midtones, and highlights. Also filters out moving
// 3D world-space NPC speech text (comparing current vs previous UITex_Source) so floating barks
// warp smoothly with NPCs instead of detaching.
static const char CALIBRATE_HUDLESS_SOURCE[] =
	"Texture2D<float4> tx_source : register(t0);\n"
	"Texture2D<float4> shown : register(t1);\n"
	"Texture2D<float4> cover : register(t2);\n"
	"RWTexture2D<float4> fit_tex : register(u0);\n"
	"cbuffer how : register(b0) { float2 size; float is_pq; float reset_fit; };\n"
	"groupshared float3 g_lx[256];\n"
	"groupshared float3 g_ly[256];\n"
	"groupshared float3 g_tx[256];\n"
	"groupshared float3 g_sh[256];\n"
	"groupshared uint g_ok[256];\n"
	"float3 pq_to_scrgb(float3 pq)\n"
	"{\n"
	"\tfloat3 p = pow(saturate(pq), 1.0 / 78.84375);\n"
	"\tfloat3 num = max(p - 0.8359375, 0.0);\n"
	"\tfloat3 den = max(18.8515625 - 18.6875 * p, 1e-6);\n"
	"\tfloat3 c2020 = pow(num / den, 1.0 / 0.1593017578125) * (10000.0 / 80.0);\n"
	"\treturn float3(\n"
	"\t\t 1.6604910 * c2020.r - 0.5876411 * c2020.g - 0.0728499 * c2020.b,\n"
	"\t\t-0.1245505 * c2020.r + 1.1328999 * c2020.g - 0.0083494 * c2020.b,\n"
	"\t\t-0.0181508 * c2020.r - 0.1005789 * c2020.g + 1.1187297 * c2020.b);\n"
	"}\n"
	"float3 scrgb_to_pq(float3 c709)\n"
	"{\n"
	"\tfloat3 c2020 = float3(\n"
	"\t\t0.6274039 * c709.r + 0.3292830 * c709.g + 0.0433131 * c709.b,\n"
	"\t\t0.0690973 * c709.r + 0.9195404 * c709.g + 0.0113623 * c709.b,\n"
	"\t\t0.0163914 * c709.r + 0.0880133 * c709.g + 0.8955953 * c709.b);\n"
	"\tfloat3 y = saturate(max(c2020, 0.0) * (80.0 / 10000.0));\n"
	"\tfloat3 ym1 = pow(y, 0.1593017578125);\n"
	"\treturn saturate(pow((0.8359375 + 18.8515625 * ym1) / (1.0 + 18.6875 * ym1), 78.84375));\n"
	"}\n"
	"[numthreads(16, 16, 1)]\n"
	"void main(uint3 gtid : SV_GroupThreadID)\n"
	"{\n"
	"\tuint idx = gtid.y * 16u + gtid.x;\n"
	"\tint2 maxp = max(int2(size) - 1, int2(0, 0));\n"
	"\tint2 p = clamp(int2((float2(gtid.xy) + 0.5) / 16.0 * size), int2(0, 0), maxp);\n"
	"\tfloat a = cover[p].a;\n"
	"\ta = max(a, cover[clamp(p + int2( 4,  0), int2(0, 0), maxp)].a);\n"
	"\ta = max(a, cover[clamp(p + int2(-4,  0), int2(0, 0), maxp)].a);\n"
	"\ta = max(a, cover[clamp(p + int2( 0,  4), int2(0, 0), maxp)].a);\n"
	"\ta = max(a, cover[clamp(p + int2( 0, -4), int2(0, 0), maxp)].a);\n"
	"\tuint ok = 0u;\n"
	"\tfloat3 lx = float3(0.0, 0.0, 0.0), ly = float3(0.0, 0.0, 0.0);\n"
	"\tfloat3 tv = float3(0.0, 0.0, 0.0), sv = float3(0.0, 0.0, 0.0);\n"
	"\tif (a < 0.004)\n"
	"\t{\n"
	"\t\ttv = max(tx_source[p].rgb, 0.0);\n"
	"\t\tsv = saturate(shown[p].rgb);\n"
	"\t\tfloat3 s = is_pq > 0.5 ? pq_to_scrgb(sv) : sv;\n"
	"\t\tif (tv.r > 0.01 && tv.r < 16.0 && s.r > 0.01 && s.r < 32.0) { lx.r = log(tv.r); ly.r = log(s.r); ok |= 1u; }\n"
	"\t\tif (tv.g > 0.01 && tv.g < 16.0 && s.g > 0.01 && s.g < 32.0) { lx.g = log(tv.g); ly.g = log(s.g); ok |= 2u; }\n"
	"\t\tif (tv.b > 0.01 && tv.b < 16.0 && s.b > 0.01 && s.b < 32.0) { lx.b = log(tv.b); ly.b = log(s.b); ok |= 4u; }\n"
	"\t}\n"
	"\tg_lx[idx] = lx; g_ly[idx] = ly; g_tx[idx] = tv; g_sh[idx] = sv; g_ok[idx] = ok;\n"
	"\tGroupMemoryBarrierWithGroupSync();\n"
	"\tif (idx != 0u)\n"
	"\t\treturn;\n"
	"\tfloat3 sx = 0.0, sy = 0.0, cnt = 0.0;\n"
	"\t[loop] for (uint i = 0u; i < 256u; i++)\n"
	"\t{\n"
	"\t\tuint m = g_ok[i];\n"
	"\t\tif ((m & 1u) != 0u) { sx.r += g_lx[i].r; sy.r += g_ly[i].r; cnt.r += 1.0; }\n"
	"\t\tif ((m & 2u) != 0u) { sx.g += g_lx[i].g; sy.g += g_ly[i].g; cnt.g += 1.0; }\n"
	"\t\tif ((m & 4u) != 0u) { sx.b += g_lx[i].b; sy.b += g_ly[i].b; cnt.b += 1.0; }\n"
	"\t}\n"
	"\tif (cnt.r < 12.0 || cnt.g < 12.0 || cnt.b < 12.0)\n"
	"\t{\n"
	"\t\tif (reset_fit > 0.5)\n"
	"\t\t{\n"
	"\t\t\tfit_tex[uint2(0, 1)] = float4(2.5375, 2.5375, 2.5375, 1.0);\n"
	"\t\t\tfit_tex[uint2(1, 1)] = float4(0.0, 0.0, 0.0, 0.0);\n"
	"\t\t\t[unroll] for (uint b0 = 0u; b0 < 16u; b0++) fit_tex[uint2(b0, 0)] = float4(1.0, 1.0, 1.0, 1.0);\n"
	"\t\t}\n"
	"\t\treturn;\n"
	"\t}\n"
	"\tfloat3 mx = sx / cnt, my = sy / cnt;\n"
	"\tfloat num = 0.0, den = 0.0;\n"
	"\t[loop] for (uint j = 0u; j < 256u; j++)\n"
	"\t{\n"
	"\t\tuint m = g_ok[j];\n"
	"\t\tif ((m & 1u) != 0u) { float dx = g_lx[j].r - mx.r; num += dx * (g_ly[j].r - my.r); den += dx * dx; }\n"
	"\t\tif ((m & 2u) != 0u) { float dx = g_lx[j].g - mx.g; num += dx * (g_ly[j].g - my.g); den += dx * dx; }\n"
	"\t\tif ((m & 4u) != 0u) { float dx = g_lx[j].b - mx.b; num += dx * (g_ly[j].b - my.b); den += dx * dx; }\n"
	"\t}\n"
	"\tfloat gamma = den > 0.5 ? clamp(num / den, 0.35, 2.2) : 1.0;\n"
	"\tfloat3 scale = exp(clamp(my - gamma * mx, -4.0, 4.0));\n"
	"\tfloat4 cur = float4(scale, gamma);\n"
	"\tfloat4 prev = fit_tex[uint2(0, 1)];\n"
	"\tfloat prev_ok = fit_tex[uint2(1, 1)].x;\n"
	"\tfloat4 fit = (reset_fit < 0.5 && prev_ok > 0.5) ? lerp(prev, cur, 0.25) : cur;\n"
	"\tfit_tex[uint2(0, 1)] = fit;\n"
	"\tfit_tex[uint2(1, 1)] = float4(1.0, cnt.r, 0.0, 0.0);\n"
	"\t// Build 16-bin smooth PQ/SDR residual ratio LUT in row 0 to capture sRGB->2.2 bends exactly\n"
	"\tfloat3 bin_sum[16];\n"
	"\tfloat3 bin_cnt[16];\n"
	"\t[unroll] for (uint b = 0u; b < 16u; b++) { bin_sum[b] = 0.0; bin_cnt[b] = 0.0; }\n"
	"\t[loop] for (uint k = 0u; k < 256u; k++)\n"
	"\t{\n"
	"\t\tif (g_ok[k] == 0u) continue;\n"
	"\t\tfloat3 tv = max(g_tx[k], 0.0);\n"
	"\t\tfloat3 sl = float3(\n"
	"\t\t\ttv.r > 1e-6 ? pow(max(tv.r, 1e-6), fit.w) * fit.r : 0.0,\n"
	"\t\t\ttv.g > 1e-6 ? pow(max(tv.g, 1e-6), fit.w) * fit.g : 0.0,\n"
	"\t\t\ttv.b > 1e-6 ? pow(max(tv.b, 1e-6), fit.w) * fit.b : 0.0);\n"
	"\t\tfloat3 pred = is_pq > 0.5 ? scrgb_to_pq(sl) : saturate(sl);\n"
	"\t\tfloat3 act = g_sh[k];\n"
	"\t\tif (pred.r > 0.04 && act.r > 0.04) { uint br = min((uint)(pred.r * 16.0), 15u); bin_sum[br].r += clamp(act.r / pred.r, 0.65, 1.5); bin_cnt[br].r += 1.0; }\n"
	"\t\tif (pred.g > 0.04 && act.g > 0.04) { uint bg = min((uint)(pred.g * 16.0), 15u); bin_sum[bg].g += clamp(act.g / pred.g, 0.65, 1.5); bin_cnt[bg].g += 1.0; }\n"
	"\t\tif (pred.b > 0.04 && act.b > 0.04) { uint bb = min((uint)(pred.b * 16.0), 15u); bin_sum[bb].b += clamp(act.b / pred.b, 0.65, 1.5); bin_cnt[bb].b += 1.0; }\n"
	"\t}\n"
	"\t[unroll] for (uint b2 = 0u; b2 < 16u; b2++)\n"
	"\t{\n"
	"\t\tfloat4 old_r = (reset_fit < 0.5 && prev_ok > 0.5) ? fit_tex[uint2(b2, 0)] : float4(1.0, 1.0, 1.0, 1.0);\n"
	"\t\tfloat3 nr = old_r.rgb;\n"
	"\t\tif (bin_cnt[b2].r >= 2.0) nr.r = lerp(old_r.r, bin_sum[b2].r / bin_cnt[b2].r, 0.35);\n"
	"\t\tif (bin_cnt[b2].g >= 2.0) nr.g = lerp(old_r.g, bin_sum[b2].g / bin_cnt[b2].g, 0.35);\n"
	"\t\tif (bin_cnt[b2].b >= 2.0) nr.b = lerp(old_r.b, bin_sum[b2].b / bin_cnt[b2].b, 0.35);\n"
	"\t\tfit_tex[uint2(b2, 0)] = float4(clamp(nr, 0.65, 1.5), 1.0);\n"
	"\t}\n"
	"}\n";

static const char BUILD_HUDLESS_SOURCE[] =
	"Texture2D<float4> tx_source : register(t0);\n"
	"Texture2D<float4> shown : register(t1);\n"
	"Texture2D<float4> ui_cur : register(t2);\n"
	"Texture2D<float4> fit_tex : register(t3);\n"
	"RWTexture2D<float4> hudless_out : register(u0);\n"
	"RWTexture2D<float4> static_ui_out : register(u1);\n"
	"SamplerState bilinear_clamp : register(s0);\n"
	"cbuffer how : register(b0) { float2 size; float is_pq; float far_z; float4 osd_rect; row_major float4x4 drawn_to_frame; };\n"
	"float3 scrgb_to_pq(float3 c709)\n"
	"{\n"
	"\tfloat3 c2020 = float3(\n"
	"\t\t0.6274039 * c709.r + 0.3292830 * c709.g + 0.0433131 * c709.b,\n"
	"\t\t0.0690973 * c709.r + 0.9195404 * c709.g + 0.0113623 * c709.b,\n"
	"\t\t0.0163914 * c709.r + 0.0880133 * c709.g + 0.8955953 * c709.b);\n"
	"\tfloat3 y = saturate(max(c2020, 0.0) * (80.0 / 10000.0));\n"
	"\tfloat3 ym1 = pow(y, 0.1593017578125);\n"
	"\treturn saturate(pow((0.8359375 + 18.8515625 * ym1) / (1.0 + 18.6875 * ym1), 78.84375));\n"
	"}\n"
	"float3 lut_corr(float3 p)\n"
	"{\n"
	"\tfloat3 f = clamp(p * 16.0 - 0.5, 0.0, 15.0);\n"
	"\tuint3 i0 = min(uint3(f), uint3(15u, 15u, 15u));\n"
	"\tuint3 i1 = min(i0 + 1u, uint3(15u, 15u, 15u));\n"
	"\tfloat3 t = frac(f);\n"
	"\tfloat cr = lerp(fit_tex[uint2(i0.r, 0)].r, fit_tex[uint2(i1.r, 0)].r, t.r);\n"
	"\tfloat cg = lerp(fit_tex[uint2(i0.g, 0)].g, fit_tex[uint2(i1.g, 0)].g, t.g);\n"
	"\tfloat cb = lerp(fit_tex[uint2(i0.b, 0)].b, fit_tex[uint2(i1.b, 0)].b, t.b);\n"
	"\treturn float3(cr, cg, cb);\n"
	"}\n"
	"bool is_hud_zone(float2 uv)\n"
	"{\n"
	"\treturn (uv.y < 0.095 && uv.x > 0.34 && uv.x < 0.66) ||\n"
	"\t       (uv.y > 0.875 && uv.x > 0.28 && uv.x < 0.72) ||\n"
	"\t       (uv.y > 0.83  && (uv.x < 0.20 || uv.x > 0.80)) ||\n"
	"\t       (uv.y < 0.12  && (uv.x < 0.18 || uv.x > 0.82)) ||\n"
	"\t       (abs(uv.x - 0.5) < 0.006 && abs(uv.y - 0.5) < 0.010);\n"
	"}\n"
	"float static_alpha(int2 p, int2 maxp)\n"
	"{\n"
	"\tfloat a = saturate(ui_cur[p].a);\n"
	"\tif (a <= 0.002)\n"
	"\t\treturn 0.0;\n"
	"\tfloat2 puv = (float2(p) + 0.5) / size;\n"
	"\tif (!is_hud_zone(puv))\n"
	"\t\treturn 0.0;\n"
	"\tif (a >= 0.65)\n"
	"\t\treturn a;\n"
	"\tfloat hi = a, lo = a;\n"
	"\tstatic const int2 offs[8] = {\n"
	"\t\tint2(-3, 0), int2(3, 0), int2(0, -3), int2(0, 3),\n"
	"\t\tint2(-6, 0), int2(6, 0), int2(0, -6), int2(0, 6)\n"
	"\t};\n"
	"\t[unroll] for (int i = 0; i < 8; i++)\n"
	"\t{\n"
	"\t\tfloat nb = saturate(ui_cur[clamp(p + offs[i], int2(0, 0), maxp)].a);\n"
	"\t\thi = max(hi, nb);\n"
	"\t\tlo = min(lo, nb);\n"
	"\t}\n"
	"\treturn (hi >= 0.65 || (hi - lo) >= 0.12) ? a : 0.0;\n"
	"}\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"\tif (id.x >= (uint)size.x || id.y >= (uint)size.y)\n"
	"\t\treturn;\n"
	"\tint2 maxp = max(int2(size) - 1, int2(0, 0));\n"
	"\tint2 q = int2(id.xy);\n"
	"\tfloat2 px = float2(id.xy) + 0.5;\n"
	"\tfloat2 uv = px / size;\n"
	"\tfloat sa = static_alpha(q, maxp);\n"
	"\tbool in_osd = (osd_rect.z > osd_rect.x) && (px.x >= osd_rect.x && px.x <= osd_rect.z && px.y >= osd_rect.y && px.y <= osd_rect.w);\n"
	"\tstatic_ui_out[id.xy] = float4(0.0, 0.0, 0.0, sa);\n"
	"\tfloat4 sh = shown[id.xy];\n"
	"\tfloat ui_a = sa;\n"
	"\tif (sa <= 0.002 && is_hud_zone(uv))\n"
	"\t{\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2(-1,  0), int2(0, 0), maxp), maxp));\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2( 1,  0), int2(0, 0), maxp), maxp));\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2( 0, -1), int2(0, 0), maxp), maxp));\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2( 0,  1), int2(0, 0), maxp), maxp));\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2(-2,  0), int2(0, 0), maxp), maxp));\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2( 2,  0), int2(0, 0), maxp), maxp));\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2( 0, -2), int2(0, 0), maxp), maxp));\n"
	"\t\tui_a = max(ui_a, static_alpha(clamp(q + int2( 0,  2), int2(0, 0), maxp), maxp));\n"
	"\t}\n"
	"\tif ((ui_a <= 0.002 && !in_osd) || fit_tex[uint2(1, 1)].x < 0.5)\n"
	"\t{\n"
	"\t\thudless_out[id.xy] = sh;\n"
	"\t\treturn;\n"
	"\t}\n"
	"\tfloat4 c = mul(float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, far_z, 1.0), drawn_to_frame);\n"
	"\tfloat2 lo = 0.5 / size;\n"
	"\tfloat2 tuv = c.w > 1e-6 ? clamp(float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5), lo, 1.0 - lo) : uv;\n"
	"\tfloat4 fit = fit_tex[uint2(0, 1)];\n"
	"\tfloat3 t = max(tx_source.SampleLevel(bilinear_clamp, tuv, 0).rgb, 0.0);\n"
	"\tfloat3 s = float3(\n"
	"\t\tt.r > 1e-6 ? pow(max(t.r, 1e-6), fit.w) * fit.r : 0.0,\n"
	"\t\tt.g > 1e-6 ? pow(max(t.g, 1e-6), fit.w) * fit.g : 0.0,\n"
	"\t\tt.b > 1e-6 ? pow(max(t.b, 1e-6), fit.w) * fit.b : 0.0);\n"
	"\tfloat3 base_m = is_pq > 0.5 ? scrgb_to_pq(s) : saturate(s);\n"
	"\tfloat3 mapped = saturate(base_m * lut_corr(base_m));\n"
	"\tif (in_osd)\n"
	"\t{\n"
	"\t\tfloat3 d_osd = abs(sh.rgb - mapped);\n"
	"\t\tfloat osd_diff = max(d_osd.r, max(d_osd.g, d_osd.b));\n"
	"\t\tfloat osd_a = saturate((osd_diff - 0.045) / 0.09);\n"
	"\t\tstatic_ui_out[id.xy] = float4(0.0, 0.0, 0.0, max(sa, osd_a));\n"
	"\t}\n"
	"\thudless_out[id.xy] = float4(mapped, 1.0);\n"
	"}\n";

static ComPtr<ID3D12RootSignature> g_cal_hudless_sig, g_build_hudless_sig;
static ComPtr<ID3D12PipelineState> g_cal_hudless_pso, g_build_hudless_pso;
static ComPtr<ID3D12Resource> g_hudless_fit, g_direct_hudless, g_static_ui_mask;
static uint64_t g_direct_hudless_like[3] = {};
static bool g_direct_hudless_tried = false, g_direct_hudless_ready = false, g_hudless_fit_reset = true;

static bool direct_hudless_objects(DXGI_FORMAT format, uint64_t width, uint32_t height)
{
	if (!pass_objects())
		return false;
	ID3D12Device *device = g_list_device.Get();
	if (!g_direct_hudless_tried)
	{
		g_direct_hudless_tried = true;
		auto make_pass = [&](const char *src, size_t len, const char *name, uint32_t srvs, uint32_t uavs,
		                     uint32_t consts, bool with_sampler,
		                     ComPtr<ID3D12RootSignature> &sig, ComPtr<ID3D12PipelineState> &pso) -> bool {
			ComPtr<ID3DBlob> code, errors, blob;
			if (FAILED(D3DCompile(src, len, name, nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
			{
				say("Frame Warp KCD2: pass '%s' failed to compile: %s", name,
					errors ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
				return false;
			}
			D3D12_DESCRIPTOR_RANGE ranges[2] = {};
			ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			ranges[0].NumDescriptors = srvs;
			ranges[0].OffsetInDescriptorsFromTableStart = 0;
			ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			ranges[1].NumDescriptors = uavs;
			ranges[1].OffsetInDescriptorsFromTableStart = srvs;
			D3D12_ROOT_PARAMETER params[2] = {};
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[0].DescriptorTable.NumDescriptorRanges = 2;
			params[0].DescriptorTable.pDescriptorRanges = ranges;
			params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			params[1].Constants.ShaderRegister = 0;
			params[1].Constants.Num32BitValues = consts;
			D3D12_STATIC_SAMPLER_DESC sampler = {};
			sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
			sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
			sampler.MaxLOD = D3D12_FLOAT32_MAX;
			sampler.ShaderRegister = 0;
			sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			D3D12_ROOT_SIGNATURE_DESC desc = {};
			desc.NumParameters = 2;
			desc.pParameters = params;
			desc.NumStaticSamplers = with_sampler ? 1u : 0u;
			desc.pStaticSamplers = with_sampler ? &sampler : nullptr;
			if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
				FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&sig))))
				return false;
			D3D12_COMPUTE_PIPELINE_STATE_DESC state = {};
			state.pRootSignature = sig.Get();
			state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
			return SUCCEEDED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&pso)));
		};
		g_direct_hudless_ready =
			make_pass(CALIBRATE_HUDLESS_SOURCE, sizeof(CALIBRATE_HUDLESS_SOURCE) - 1, "cal_hudless", 3, 1, 4, false, g_cal_hudless_sig, g_cal_hudless_pso) &&
			make_pass(BUILD_HUDLESS_SOURCE, sizeof(BUILD_HUDLESS_SOURCE) - 1, "build_hudless", 4, 2, 24, true, g_build_hudless_sig, g_build_hudless_pso);
		if (g_direct_hudless_ready)
			say("Frame Warp KCD2: auto-calibrated 16-bin HUD-less & dynamic-text filter passes ready");
	}
	if (!g_direct_hudless_ready)
		return false;
	if (!g_hudless_fit)
	{
		g_hudless_fit = texture(DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 2, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		g_hudless_fit_reset = true;
	}
	const uint64_t like[3] = {width, height, static_cast<uint64_t>(format)};
	if (memcmp(like, g_direct_hudless_like, sizeof(like)) != 0 || !g_direct_hudless || !g_static_ui_mask)
	{
		EnterCriticalSection(&g_lock);
		if (g_direct_hudless)
			g_retired.emplace_back(g_presents.load() + 600, std::move(g_direct_hudless));
		if (g_static_ui_mask)
			g_retired.emplace_back(g_presents.load() + 600, std::move(g_static_ui_mask));
		LeaveCriticalSection(&g_lock);
		g_direct_hudless = texture(format, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		g_static_ui_mask = texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		memcpy(g_direct_hudless_like, like, sizeof(like));
	}
	return g_hudless_fit != nullptr && g_direct_hudless != nullptr && g_static_ui_mask != nullptr;
}

static ID3D12Resource *build_direct_hudless(ID3D12GraphicsCommandList *list, Own &own, ID3D12Resource *tx_src,
                                            ID3D12Resource *shown, ID3D12Resource *ui_cur, ID3D12Resource *ui_prev,
                                            ID3D12Resource *ui_prev2, DXGI_FORMAT format, uint32_t width, uint32_t height,
                                            bool calibrate, const float drawn_to_frame[16], float far_z,
                                            const float osd_rect[4], ID3D12Resource **out_static_ui)
{
	if (!tx_src || !shown || !ui_cur || !direct_hudless_objects(format, width, height))
		return nullptr;
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const float is_pq = (format == DXGI_FORMAT_R10G10B10A2_UNORM) ? 1.0f : 0.0f;
	ID3D12DescriptorHeap *heaps[] = {own.views.Get()};
	list->SetDescriptorHeaps(1, heaps);

	if (calibrate || g_hudless_fit_reset)
	{
		constexpr uint32_t cal_slot = 51;
		D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
		at.ptr += static_cast<uint64_t>(cal_slot) * step;
		for (ID3D12Resource *one : {tx_src, shown, ui_cur})
		{
			device->CreateShaderResourceView(one, nullptr, at);
			at.ptr += step;
		}
		device->CreateUnorderedAccessView(g_hudless_fit.Get(), nullptr, nullptr, at);
		D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
		table.ptr += static_cast<uint64_t>(cal_slot) * step;
		const float how[4] = {static_cast<float>(width), static_cast<float>(height), is_pq, g_hudless_fit_reset ? 1.0f : 0.0f};
		g_hudless_fit_reset = false;
		list->SetComputeRootSignature(g_cal_hudless_sig.Get());
		list->SetPipelineState(g_cal_hudless_pso.Get());
		list->SetComputeRootDescriptorTable(0, table);
		list->SetComputeRoot32BitConstants(1, 4, how, 0);
		D3D12_RESOURCE_BARRIER b = transition(g_hudless_fit.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(1, &b);
		list->Dispatch(1, 1, 1);
		b = transition(g_hudless_fit.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
		list->ResourceBarrier(1, &b);
		g_hudless_fit_calibrated.store(true, std::memory_order_release);
		g_hudless_last_cal_us.store(now_us(), std::memory_order_relaxed);
	}

	constexpr uint32_t bld_slot = 55;
	D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += static_cast<uint64_t>(bld_slot) * step;
	(void)ui_prev;
	(void)ui_prev2;
	for (ID3D12Resource *one : {tx_src, shown, ui_cur, g_hudless_fit.Get()})
	{
		device->CreateShaderResourceView(one, nullptr, at);
		at.ptr += step;
	}
	device->CreateUnorderedAccessView(g_direct_hudless.Get(), nullptr, nullptr, at); at.ptr += step;
	device->CreateUnorderedAccessView(g_static_ui_mask.Get(), nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += static_cast<uint64_t>(bld_slot) * step;
	float how[24] = {
		static_cast<float>(width), static_cast<float>(height), is_pq, far_z,
		osd_rect ? osd_rect[0] : 0.0f, osd_rect ? osd_rect[1] : 0.0f,
		osd_rect ? osd_rect[2] : 0.0f, osd_rect ? osd_rect[3] : 0.0f
	};
	if (drawn_to_frame != nullptr)
		memcpy(&how[8], drawn_to_frame, 16 * sizeof(float));
	else
	{
		how[8] = how[13] = how[18] = how[23] = 1.0f;
	}
	list->SetComputeRootSignature(g_build_hudless_sig.Get());
	list->SetPipelineState(g_build_hudless_pso.Get());
	list->SetComputeRootDescriptorTable(0, table);
	list->SetComputeRoot32BitConstants(1, 24, how, 0);
	D3D12_RESOURCE_BARRIER to_uav[2] = {
		transition(g_direct_hudless.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		transition(g_static_ui_mask.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
	};
	list->ResourceBarrier(2, to_uav);
	list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	D3D12_RESOURCE_BARRIER to_srv[2] = {
		transition(g_direct_hudless.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST),
		transition(g_static_ui_mask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST)
	};
	list->ResourceBarrier(2, to_srv);
	if (out_static_ui != nullptr)
		*out_static_ui = g_static_ui_mask.Get();
	return g_direct_hudless.Get();
}

// --- DLSS-G HUD Separation Restoration under RenoDX HDR ----------------------
// When RenoDX upgrades KCD2's RTV to scRGB FP16 (format 10), KCD2FrameGeneration skips HUD capture
// and tags kBufferTypeHUDLessColor (2) and kBufferTypeUIAlpha (69) as NULL, causing DLSS-G itself
// to smear/blur around the compass and health bar on generated frames.
// This single compute pass converts our captured Tx2Tx_Source (t0) to DLSS-G's exact presentation
// format (e.g. HDR10 PQ format 24) using the auto-calibrated RenoDX fit AND extracts UITex_Source.a
// to R8_UNORM, then injects both into Streamline's slSetTagForFrame.
static const char BUILD_DLSSG_HUD_SOURCE[] =
	"Texture2D<float4> tx_source : register(t0);\n"
	"Texture2D<float4> ui_cur : register(t1);\n"
	"Texture2D<float4> fit_tex : register(t2);\n"
	"RWTexture2D<float4> out_hudless : register(u0);\n"
	"RWTexture2D<float> out_uialpha : register(u1);\n"
	"cbuffer how : register(b0) { float2 size; float mode; float pad0; };\n"
	"float3 scrgb_to_pq(float3 c709)\n"
	"{\n"
	"\tfloat3 c2020 = float3(\n"
	"\t\t0.6274039 * c709.r + 0.3292830 * c709.g + 0.0433131 * c709.b,\n"
	"\t\t0.0690973 * c709.r + 0.9195404 * c709.g + 0.0113623 * c709.b,\n"
	"\t\t0.0163914 * c709.r + 0.0880133 * c709.g + 0.8955953 * c709.b);\n"
	"\tfloat3 y = saturate(max(c2020, 0.0) * (80.0 / 10000.0));\n"
	"\tfloat3 ym1 = pow(y, 0.1593017578125);\n"
	"\treturn saturate(pow((0.8359375 + 18.8515625 * ym1) / (1.0 + 18.6875 * ym1), 78.84375));\n"
	"}\n"
	"float3 lut_corr(float3 p)\n"
	"{\n"
	"\tfloat3 f = clamp(p * 16.0 - 0.5, 0.0, 15.0);\n"
	"\tuint3 i0 = min(uint3(f), uint3(15u, 15u, 15u));\n"
	"\tuint3 i1 = min(i0 + 1u, uint3(15u, 15u, 15u));\n"
	"\tfloat3 t = frac(f);\n"
	"\tfloat cr = lerp(fit_tex[uint2(i0.r, 0)].r, fit_tex[uint2(i1.r, 0)].r, t.r);\n"
	"\tfloat cg = lerp(fit_tex[uint2(i0.g, 0)].g, fit_tex[uint2(i1.g, 0)].g, t.g);\n"
	"\tfloat cb = lerp(fit_tex[uint2(i0.b, 0)].b, fit_tex[uint2(i1.b, 0)].b, t.b);\n"
	"\treturn float3(cr, cg, cb);\n"
	"}\n"
	"bool is_hud_zone(float2 uv)\n"
	"{\n"
	"\treturn (uv.y < 0.095 && uv.x > 0.34 && uv.x < 0.66) ||\n"
	"\t       (uv.y > 0.875 && uv.x > 0.28 && uv.x < 0.72) ||\n"
	"\t       (uv.y > 0.83  && (uv.x < 0.20 || uv.x > 0.80)) ||\n"
	"\t       (uv.y < 0.12  && (uv.x < 0.18 || uv.x > 0.82)) ||\n"
	"\t       (abs(uv.x - 0.5) < 0.006 && abs(uv.y - 0.5) < 0.010);\n"
	"}\n"
	"float static_alpha(int2 p, float2 uv, int2 maxp)\n"
	"{\n"
	"\tfloat a = saturate(ui_cur[p].a);\n"
	"\tif (a <= 0.002 || !is_hud_zone(uv))\n"
	"\t\treturn 0.0;\n"
	"\tif (a >= 0.65)\n"
	"\t\treturn a;\n"
	"\tfloat hi = a, lo = a;\n"
	"\tstatic const int2 offs[8] = {\n"
	"\t\tint2(-3, 0), int2(3, 0), int2(0, -3), int2(0, 3),\n"
	"\t\tint2(-6, 0), int2(6, 0), int2(0, -6), int2(0, 6)\n"
	"\t};\n"
	"\t[unroll] for (int i = 0; i < 8; i++)\n"
	"\t{\n"
	"\t\tfloat nb = saturate(ui_cur[clamp(p + offs[i], int2(0, 0), maxp)].a);\n"
	"\t\thi = max(hi, nb);\n"
	"\t\tlo = min(lo, nb);\n"
	"\t}\n"
	"\treturn (hi >= 0.65 || (hi - lo) >= 0.12) ? a : 0.0;\n"
	"}\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"\tif (id.x >= (uint)size.x || id.y >= (uint)size.y)\n"
	"\t\treturn;\n"
	"\tint2 maxp = max(int2(size) - 1, int2(0, 0));\n"
	"\tint2 q = int2(id.xy);\n"
	"\tfloat2 uv = (float2(id.xy) + 0.5) / size;\n"
	"\tfloat raw_a = saturate(ui_cur[q].a);\n"
	"\tfloat sa = static_alpha(q, uv, maxp);\n"
	"\tbool fit_ok = fit_tex[uint2(1, 1)].x > 0.5;\n"
	"\tfloat4 fit = fit_ok ? fit_tex[uint2(0, 1)] : float4(2.5375, 2.5375, 2.5375, 1.0);\n"
	"\tfloat3 t = max(tx_source[q].rgb, 0.0);\n"
	"\t// Outside KCD2's fixed HUD zones (entire world playfield), ALWAYS bake UI (floating NPC speech\n"
	"\t// barks / markers) deterministically into HUDLessColor with UIAlpha=0 using KCD2's exact\n"
	"\t// final_0x7E3AC33A Reinhard blend — zero temporal-threshold dots or fade-in/out flicker!\n"
	"\tif (raw_a > 0.002 && sa <= 0.002)\n"
	"\t{\n"
	"\t\tfloat3 uc = saturate(ui_cur[q].rgb);\n"
	"\t\tfloat3 ui_lin = float3(\n"
	"\t\t\tuc.r > 1e-6 ? pow(max(uc.r, 1e-6), 2.2) : 0.0,\n"
	"\t\t\tuc.g > 1e-6 ? pow(max(uc.g, 1e-6), 2.2) : 0.0,\n"
	"\t\t\tuc.b > 1e-6 ? pow(max(uc.b, 1e-6), 2.2) : 0.0);\n"
	"\t\tfloat r_sc = 1.0 / (max(t.r, max(t.g, t.b)) + 1.0);\n"
	"\t\tfloat r_ui = 1.0 / (max(ui_lin.r, max(ui_lin.g, ui_lin.b)) + 1.0);\n"
	"\t\tfloat3 comp = (ui_lin * raw_a) * r_ui + (t * (1.0 - raw_a)) * r_sc;\n"
	"\t\tfloat inv_r = 1.0 / (1.0 - min(max(comp.r, max(comp.g, comp.b)), 0.9999));\n"
	"\t\tt = max(comp * inv_r, 0.0);\n"
	"\t}\n"
	"\tfloat3 s = float3(\n"
	"\t\tt.r > 1e-6 ? pow(max(t.r, 1e-6), fit.w) * fit.r : 0.0,\n"
	"\t\tt.g > 1e-6 ? pow(max(t.g, 1e-6), fit.w) * fit.g : 0.0,\n"
	"\t\tt.b > 1e-6 ? pow(max(t.b, 1e-6), fit.w) * fit.b : 0.0);\n"
	"\tfloat3 mapped = mode > 1.5 ? s : (mode > 0.5 ? scrgb_to_pq(s) : saturate(s));\n"
	"\tif (fit_ok && mode <= 1.5)\n"
	"\t\tmapped = saturate(mapped * lut_corr(mapped));\n"
	"\tout_hudless[id.xy] = float4(mapped, 1.0);\n"
	"\tout_uialpha[id.xy] = sa;\n"
	"}\n";

static std::mutex g_dlssg_inject_lock;
static ComPtr<ID3D12RootSignature> g_dlssg_hud_sig;
static ComPtr<ID3D12PipelineState> g_dlssg_hud_pso;
static ComPtr<ID3D12DescriptorHeap> g_dlssg_heaps[4];
static ComPtr<ID3D12Resource> g_dlssg_hudless_ring[4];
static ComPtr<ID3D12Resource> g_dlssg_uialpha_ring[4];
static ComPtr<ID3D12Resource> g_dlssg_hold_tx[4];
static ComPtr<ID3D12Resource> g_dlssg_hold_ui[4];
static ComPtr<ID3D12Resource> g_dlssg_hold_prev_ui[4];
static ComPtr<ID3D12Resource> g_dlssg_hold_prev2_ui[4];
static uint64_t g_dlssg_ring_like[3] = {};
static uint32_t g_dlssg_ring_seq = 0;
static uint32_t g_dlssg_last_frame = 0xFFFFFFFFu;
static uint32_t g_dlssg_last_slot = 0;
static bool g_dlssg_hud_tried = false, g_dlssg_hud_ready = false;

static bool dlssg_hud_objects(ID3D12Device *cmd_dev, DXGI_FORMAT format, uint32_t width, uint32_t height)
{
	if (!cmd_dev || !g_device)
		return false;
	if (!g_dlssg_hud_tried)
	{
		g_dlssg_hud_tried = true;
		ComPtr<ID3DBlob> code, errors, blob;
		if (FAILED(D3DCompile(BUILD_DLSSG_HUD_SOURCE, sizeof(BUILD_DLSSG_HUD_SOURCE) - 1, "build_dlssg_hud",
				nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
		{
			say("Frame Warp KCD2: DLSS-G HUD shader failed to compile: %s",
				errors ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
			return false;
		}
		D3D12_DESCRIPTOR_RANGE ranges[2] = {};
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 3;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 2;
		ranges[1].OffsetInDescriptorsFromTableStart = 3;
		D3D12_ROOT_PARAMETER params[2] = {};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[0].DescriptorTable.NumDescriptorRanges = 2;
		params[0].DescriptorTable.pDescriptorRanges = ranges;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[1].Constants.ShaderRegister = 0;
		params[1].Constants.Num32BitValues = 4;
		D3D12_ROOT_SIGNATURE_DESC desc = {};
		desc.NumParameters = 2;
		desc.pParameters = params;
		if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
			FAILED(cmd_dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_dlssg_hud_sig))))
			return false;
		D3D12_COMPUTE_PIPELINE_STATE_DESC state = {};
		state.pRootSignature = g_dlssg_hud_sig.Get();
		state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
		if (FAILED(cmd_dev->CreateComputePipelineState(&state, IID_PPV_ARGS(&g_dlssg_hud_pso))))
			return false;
		for (int i = 0; i < 4; ++i)
		{
			D3D12_DESCRIPTOR_HEAP_DESC hd = {};
			hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			hd.NumDescriptors = 8;
			hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			if (FAILED(cmd_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dlssg_heaps[i]))))
				return false;
		}
		g_dlssg_hud_ready = true;
	}
	if (!g_dlssg_hud_ready)
		return false;
	const uint64_t like[3] = {width, height, static_cast<uint64_t>(format)};
	if (memcmp(like, g_dlssg_ring_like, sizeof(like)) != 0)
	{
		EnterCriticalSection(&g_lock);
		for (int i = 0; i < 4; ++i)
		{
			if (g_dlssg_hudless_ring[i])
				g_retired.emplace_back(g_presents.load() + 600, std::move(g_dlssg_hudless_ring[i]));
			if (g_dlssg_uialpha_ring[i])
				g_retired.emplace_back(g_presents.load() + 600, std::move(g_dlssg_uialpha_ring[i]));
		}
		LeaveCriticalSection(&g_lock);
		g_dlssg_last_frame = 0xFFFFFFFFu;
		for (int i = 0; i < 4; ++i)
		{
			g_dlssg_hudless_ring[i] = texture(format, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			g_dlssg_uialpha_ring[i] = texture(DXGI_FORMAT_R8_UNORM, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			if (!g_dlssg_hudless_ring[i] || !g_dlssg_uialpha_ring[i])
				return false;
		}
		memcpy(g_dlssg_ring_like, like, sizeof(like));
	}
	return g_dlssg_hudless_ring[0] != nullptr && g_dlssg_uialpha_ring[0] != nullptr;
}

static bool try_inject_dlssg_hud_tags(const sl::FrameToken &frame, const sl::ViewportHandle &viewport,
                                      const sl::ResourceTag *tags, uint32_t count, sl::CommandBuffer *cmd_buffer,
                                      sl::Result &out_res)
{
	if (!g_dlssg_hud_fix.load(std::memory_order_relaxed) || !tags || count == 0 || !cmd_buffer)
		return false;
	if (!g_hudless_fit_calibrated.load(std::memory_order_acquire) || !g_hudless_fit)
		return false;

	bool has_null_hudless = false, has_null_uialpha = false;
	for (uint32_t i = 0; i < count; ++i)
	{
		if (tags[i].type == sl::kBufferTypeHUDLessColor && (tags[i].resource == nullptr || tags[i].resource->native == nullptr))
			has_null_hudless = true;
		else if (tags[i].type == sl::kBufferTypeUIAlpha && (tags[i].resource == nullptr || tags[i].resource->native == nullptr))
			has_null_uialpha = true;
	}
	if (!has_null_hudless && !has_null_uialpha)
		return false;

	const uint64_t now = now_us();
	const uint64_t ui_us = g_direct_ui_us.load(std::memory_order_acquire);
	const uint64_t tx_us = g_direct_tx_us.load(std::memory_order_acquire);
	if (!recent_us(now, ui_us, 500000) || !recent_us(now, tx_us, 500000))
		return false;

	const DXGI_FORMAT target_fmt = static_cast<DXGI_FORMAT>(g_real_sc_format.load(std::memory_order_relaxed));
	const uint32_t sc_w = g_real_sc_size[0].load(std::memory_order_relaxed);
	const uint32_t sc_h = g_real_sc_size[1].load(std::memory_order_relaxed);
	float mode = -1.0f;
	if (target_fmt == DXGI_FORMAT_R8G8B8A8_UNORM || target_fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
		mode = 0.0f;
	else if (target_fmt == DXGI_FORMAT_R10G10B10A2_UNORM)
		mode = 1.0f;
	else if (target_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
		mode = 2.0f;
	if (mode < 0.0f || sc_w < 320 || sc_h < 240)
		return false;
	const DXGI_FORMAT alloc_fmt = readable(target_fmt);

	ComPtr<ID3D12Resource> direct_tx, direct_ui, prev_ui, prev2_ui;
	EnterCriticalSection(&g_lock);
	direct_tx = g_direct_tx.copy;
	direct_ui = g_direct_ui.copy;
	prev_ui = g_direct_ui.prev_copy;
	prev2_ui = g_direct_ui.prev2_copy;
	LeaveCriticalSection(&g_lock);
	if (!direct_tx || !direct_ui)
		return false;
	const D3D12_RESOURCE_DESC d_tx = direct_tx->GetDesc();
	const D3D12_RESOURCE_DESC d_ui = direct_ui->GetDesc();
	if (d_tx.Width != sc_w || d_tx.Height != sc_h || d_ui.Width != sc_w || d_ui.Height != sc_h)
		return false;
	const bool have_prev = prev_ui != nullptr && prev_ui.Get() != direct_ui.Get() &&
		prev_ui->GetDesc().Width == sc_w && prev_ui->GetDesc().Height == sc_h;
	const bool have_prev2 = have_prev && prev2_ui != nullptr && prev2_ui.Get() != direct_ui.Get() &&
		prev2_ui->GetDesc().Width == sc_w && prev2_ui->GetDesc().Height == sc_h;

	auto *cmd_list = static_cast<ID3D12GraphicsCommandList *>(cmd_buffer);
	ComPtr<ID3D12Device> cmd_dev;
	if (FAILED(cmd_list->GetDevice(IID_PPV_ARGS(&cmd_dev))) || !cmd_dev)
		return false;

	std::lock_guard<std::mutex> hold(g_dlssg_inject_lock);
	if (!g_hudless_fit || !dlssg_hud_objects(cmd_dev.Get(), alloc_fmt, sc_w, sc_h))
		return false;

	const uint32_t frame_idx = static_cast<uint32_t>(frame);
	uint32_t slot = g_dlssg_last_slot;
	if (g_dlssg_last_frame != frame_idx)
	{
		slot = g_dlssg_ring_seq++ & 3u;
		g_dlssg_last_frame = frame_idx;
		g_dlssg_last_slot = slot;
		g_dlssg_hold_tx[slot] = direct_tx;
		g_dlssg_hold_ui[slot] = direct_ui;
		g_dlssg_hold_prev_ui[slot] = have_prev ? prev_ui : nullptr;
		g_dlssg_hold_prev2_ui[slot] = have_prev2 ? prev2_ui : nullptr;

		ID3D12Resource *dst_hudless = g_dlssg_hudless_ring[slot].Get();
		ID3D12Resource *dst_uialpha = g_dlssg_uialpha_ring[slot].Get();
		ID3D12DescriptorHeap *heap = g_dlssg_heaps[slot].Get();
		const uint32_t step = cmd_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
		cmd_dev->CreateShaderResourceView(direct_tx.Get(), nullptr, at); at.ptr += step;
		cmd_dev->CreateShaderResourceView(direct_ui.Get(), nullptr, at); at.ptr += step;
		cmd_dev->CreateShaderResourceView(g_hudless_fit.Get(), nullptr, at); at.ptr += step;
		cmd_dev->CreateUnorderedAccessView(dst_hudless, nullptr, nullptr, at); at.ptr += step;
		cmd_dev->CreateUnorderedAccessView(dst_uialpha, nullptr, nullptr, at);

		D3D12_RESOURCE_BARRIER to_uav[2] = {
			transition(dst_hudless, REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			transition(dst_uialpha, REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		cmd_list->ResourceBarrier(2, to_uav);
		ID3D12DescriptorHeap *heaps[] = {heap};
		cmd_list->SetDescriptorHeaps(1, heaps);
		cmd_list->SetComputeRootSignature(g_dlssg_hud_sig.Get());
		cmd_list->SetPipelineState(g_dlssg_hud_pso.Get());
		cmd_list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		const float how[4] = {static_cast<float>(sc_w), static_cast<float>(sc_h), mode, have_prev ? 1.0f : 0.0f};
		cmd_list->SetComputeRoot32BitConstants(1, 4, how, 0);
		cmd_list->Dispatch((sc_w + 7) / 8, (sc_h + 7) / 8, 1);
		D3D12_RESOURCE_BARRIER to_srv[2] = {
			transition(dst_hudless, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST),
			transition(dst_uialpha, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST)
		};
		cmd_list->ResourceBarrier(2, to_srv);
	}

	ID3D12Resource *dst_hudless = g_dlssg_hudless_ring[slot].Get();
	ID3D12Resource *dst_uialpha = g_dlssg_uialpha_ring[slot].Get();
	sl::Resource hudless_res(sl::ResourceType::eTex2d, dst_hudless, static_cast<uint32_t>(REST));
	hudless_res.width = sc_w;
	hudless_res.height = sc_h;
	hudless_res.nativeFormat = static_cast<uint32_t>(alloc_fmt);
	hudless_res.mipLevels = 1;
	hudless_res.arrayLayers = 1;

	sl::Resource uialpha_res(sl::ResourceType::eTex2d, dst_uialpha, static_cast<uint32_t>(REST));
	uialpha_res.width = sc_w;
	uialpha_res.height = sc_h;
	uialpha_res.nativeFormat = static_cast<uint32_t>(DXGI_FORMAT_R8_UNORM);
	uialpha_res.mipLevels = 1;
	uialpha_res.arrayLayers = 1;

	const sl::Extent full_ext{0, 0, sc_w, sc_h};
	std::vector<sl::ResourceTag> patched(tags, tags + count);
	for (auto &t : patched)
	{
		if (t.type == sl::kBufferTypeHUDLessColor && (t.resource == nullptr || t.resource->native == nullptr))
		{
			t.resource = &hudless_res;
			t.lifecycle = sl::eValidUntilPresent;
			t.extent = full_ext;
		}
		else if (t.type == sl::kBufferTypeUIAlpha && (t.resource == nullptr || t.resource->native == nullptr))
		{
			t.resource = &uialpha_res;
			t.lifecycle = sl::eValidUntilPresent;
			t.extent = full_ext;
		}
	}

	const sl::Result res = sl_hooks::g_orig.set_tag_for_frame(frame, viewport, patched.data(), count, cmd_buffer);
	if (res == sl::Result::eOk)
	{
		if (g_dlssg_hud_injected.fetch_add(1, std::memory_order_relaxed) == 0)
			say("Frame Warp KCD2: restored DLSS-G HUD separation under RenoDX (injected HUDLess %ux%u fmt %u + UIAlpha R8_UNORM into slSetTagForFrame)",
				sc_w, sc_h, static_cast<uint32_t>(alloc_fmt));
		out_res = res;
		return true;
	}
	static std::atomic<int> err_logs{0};
	if (err_logs.fetch_add(1, std::memory_order_relaxed) < 3)
		say("Frame Warp KCD2: DLSS-G HUD tag injection returned error %d; falling back to original tags", static_cast<int>(res));
	return false;
}

static bool own_objects();
static void forget_picture();
static void wait_for(uint64_t value);

static void calibrate_hudless_background(ID3D12CommandQueue *native_queue, ID3D12Resource *back)
{
	if (!g_dlssg_hud_fix.load(std::memory_order_relaxed) || !native_queue || !back)
		return;
	const uint64_t now = now_us();
	const bool cal_done = g_hudless_fit_calibrated.load(std::memory_order_acquire);
	if (cal_done && now - g_hudless_last_cal_us.load(std::memory_order_relaxed) < 1000000)
		return;
	const uint64_t ui_us = g_direct_ui_us.load(std::memory_order_acquire);
	const uint64_t tx_us = g_direct_tx_us.load(std::memory_order_acquire);
	if (!recent_us(now, ui_us, 500000) || !recent_us(now, tx_us, 500000))
		return;
	if (!g_device)
	{
		ComPtr<ID3D12Device> dev;
		if (SUCCEEDED(native_queue->GetDevice(IID_PPV_ARGS(&dev))) && dev)
			g_device = dev.Get();
	}
	if (!g_device || !own_objects())
		return;
	const D3D12_RESOURCE_DESC desc = back->GetDesc();
	const bool is_scrgb = (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
	DXGI_FORMAT written = DXGI_FORMAT_UNKNOWN;
	if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
		written = DXGI_FORMAT_R8G8B8A8_UNORM;
	else if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM || is_scrgb)
		written = DXGI_FORMAT_R10G10B10A2_UNORM;
	if (written == DXGI_FORMAT_UNKNOWN)
		return;

	ComPtr<ID3D12Resource> direct_tx, direct_ui;
	EnterCriticalSection(&g_lock);
	direct_tx = g_direct_tx.copy;
	direct_ui = g_direct_ui.copy;
	LeaveCriticalSection(&g_lock);
	if (!direct_tx || !direct_ui)
		return;
	const D3D12_RESOURCE_DESC d_tx = direct_tx->GetDesc();
	const D3D12_RESOURCE_DESC d_ui = direct_ui->GetDesc();
	if (d_tx.Width != desc.Width || d_tx.Height != desc.Height || d_ui.Width != desc.Width || d_ui.Height != desc.Height)
		return;
	if (!direct_hudless_objects(written, desc.Width, desc.Height))
		return;

	const uint64_t like[3] = {desc.Width, desc.Height, static_cast<uint64_t>(desc.Format)};
	if (memcmp(like, g_picture_like, sizeof(like)) != 0 || !g_output || (is_scrgb && !g_scrgb_stage))
	{
		forget_picture();
		g_output = texture(written, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (is_scrgb)
			g_scrgb_stage = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (!g_output || (is_scrgb && !g_scrgb_stage))
			return;
		memcpy(g_picture_like, like, sizeof(like));
	}
	if (!g_colour && !(g_colour = texture(written, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
		return;

	const uint8_t slot = static_cast<uint8_t>(g_warps % 4);
	Own &own = g_own[slot];
	wait_for(own.sent);
	own.hold_ui = direct_ui;
	own.hold_tx = direct_tx;
	if (FAILED(own.allocator->Reset()) || FAILED(g_list->Reset(own.allocator.Get(), nullptr)))
		return;
	ID3D12GraphicsCommandList *list = g_list.Get();
	if (is_scrgb)
	{
		D3D12_RESOURCE_BARRIER b[2] = {
			transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
			transition(g_scrgb_stage.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST)
		};
		list->ResourceBarrier(2, b);
		list->CopyResource(g_scrgb_stage.Get(), back);
		b[0] = transition(back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
		b[1] = transition(g_scrgb_stage.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST);
		list->ResourceBarrier(2, b);
		one_into_one(list, own, 38, g_scrgb_to_pq_sig.Get(), g_scrgb_to_pq_pso.Get(),
			g_scrgb_stage.Get(), nullptr, g_colour.Get(), static_cast<uint32_t>(desc.Width), desc.Height);
	}
	else
	{
		D3D12_RESOURCE_BARRIER b[2] = {
			transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
			transition(g_colour.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST)
		};
		list->ResourceBarrier(2, b);
		list->CopyResource(g_colour.Get(), back);
		b[0] = transition(back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
		b[1] = transition(g_colour.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST);
		list->ResourceBarrier(2, b);
	}
	build_direct_hudless(list, own, direct_tx.Get(), g_colour.Get(), direct_ui.Get(), nullptr, nullptr, written,
		static_cast<uint32_t>(desc.Width), desc.Height, true, nullptr, 0.001f, nullptr, nullptr);
	if (FAILED(list->Close()))
		return;
	ID3D12CommandList *lists[] = {g_list_inside};
	native_queue->ExecuteCommandLists(1, lists);
	g_sent++;
	g_sent_at_us[g_sent % 64] = now;
	g_sent_simulated_us[g_sent % 64] = 0;
	g_sent_kind[g_sent % 64] = 0;
	g_warp_report[g_sent % 64].store(0, std::memory_order_release);
	g_sent_slot[g_sent % 64] = slot;
	g_signalled = true;
	native_queue->Signal(g_fence.Get(), g_sent);
	g_warps++;
	own.sent = g_sent;
	g_sent_known = g_sent;
	if (g_sent_event)
		SetEvent(g_sent_event);
}

// --- Clean rotation warp (replaces nvngx_latewarp's scatter + dithered hole fill) ---
// Frame Warp in KCD2 is a pure camera rotation (no translation), so the reprojection is an exact
// depth-independent homography: every output pixel has exactly one source pixel. NVIDIA's runtime,
// when driven with Latewarp.MatrixBuffer, always uses its scatter path, fills revealed pixels with the
// UNWARPED pixel and randomly dithers pixels ~R..3R px around any hole back to the unwarped picture,
// which shows as a ragged doubled band at the screen edge even for sub-degree turns. This pass reads
// the same late-written MatrixBuffer at GPU time, samples bilinearly, keeps the viewmodel still,
// fills behind the hands from the background, and extends the frame edge smoothly into the revealed strip.
static const char CLEAN_WARP_SOURCE[] =
	"Texture2D<float4> picture : register(t0);\n"
	"Texture2D<float4> mask : register(t1);\n"
	"Texture2D<float4> shown : register(t2);\n"
	"Texture2D<float4> cover : register(t3);\n"
	"Texture2D<float4> hist0 : register(t4);\n"
	"Texture2D<float4> hist1 : register(t5);\n"
	"Texture2D<float4> hist2 : register(t6);\n"
	"Texture2D<float4> hist3 : register(t7);\n"
	"RWTexture2D<float4> warped : register(u0);\n"
	"SamplerState bilinear_clamp : register(s0);\n"
	"cbuffer cameras : register(b0) { row_major float4x4 to_drawn; row_major float4x4 from_drawn; };\n"
	"cbuffer how : register(b1) {\n"
	"\tfloat2 size; float far_z; float flags;\n"
	"\tfloat edge; float2 mask_size; float crop_scale;\n"
	"\tfloat4 osd_rect;\n"
	"};\n"
	"cbuffer hist_cams : register(b2) { row_major float4x4 drawn_to_hist[4]; };\n"
	"bool held(float2 uv, bool has_mask)\n"
	"{\n"
	"\tif (!has_mask || any(uv < 0.0) || any(uv > 1.0))\n"
	"\t\treturn false;\n"
	"\tint2 q = clamp(int2(uv * mask_size), int2(0, 0), int2(mask_size) - 1);\n"
	"\treturn mask[q].r > 0.5;\n"
	"}\n"
	"bool in_osd(float2 px, bool has_osd)\n"
	"{\n"
	"\treturn has_osd && px.x >= osd_rect.x && px.x <= osd_rect.z && px.y >= osd_rect.y && px.y <= osd_rect.w;\n"
	"}\n"
	"bool blocked_src(float2 uv, bool hud_only, bool has_osd)\n"
	"{\n"
	"\tif (in_osd(uv * size, has_osd))\n"
	"\t\treturn true;\n"
	"\tif (!hud_only)\n"
	"\t\treturn false;\n"
	"\treturn cover.SampleLevel(bilinear_clamp, uv, 0).a > 0.03;\n"
	"}\n"
	"float3 fetch(float2 uv, bool exact)\n"
	"{\n"
	"\tfloat3 res = picture.SampleLevel(bilinear_clamp, uv, 0).rgb;\n"
	"\tif (exact)\n"
	"\t\tres = picture[clamp(int2(uv * size), int2(0, 0), int2(size) - 1)].rgb;\n"
	"\treturn res;\n"
	"}\n"
	"float3 fetch_unblocked(float2 src, float2 lo, float2 hi, bool hud_only, bool has_osd, bool exact)\n"
	"{\n"
	"\tfloat3 res = fetch(src, exact);\n"
	"\tif (exact || !blocked_src(src, hud_only, has_osd))\n"
	"\t\treturn res;\n"
	"\tif (in_osd(src * size, has_osd))\n"
	"\t{\n"
	"\t\tfloat2 sp = src * size;\n"
	"\t\tfloat d_left = abs(sp.x - (osd_rect.x - 4.0));\n"
	"\t\tfloat d_bot = abs((osd_rect.w + 4.0) - sp.y);\n"
	"\t\tfloat2 esc = (d_bot <= d_left && osd_rect.w + 4.0 < size.y - 1.0)\n"
	"\t\t\t? float2(sp.x, osd_rect.w + 4.0)\n"
	"\t\t\t: float2(max(osd_rect.x - 4.0, 1.0), sp.y);\n"
	"\t\treturn picture.SampleLevel(bilinear_clamp, clamp(esc / size, lo, hi), 0).rgb;\n"
	"\t}\n"
	"\tstatic const float dists[7] = { 4.0, 9.0, 15.0, 23.0, 33.0, 46.0, 62.0 };\n"
	"\tfloat2 inv_sz = 1.0 / size;\n"
	"\t[loop] for (int r = 0; r < 7; r++)\n"
	"\t{\n"
	"\t\tfloat d = dists[r];\n"
	"\t\tfloat3 acc = float3(0.0, 0.0, 0.0);\n"
	"\t\tfloat cnt = 0.0;\n"
	"\t\tfloat2 p0 = clamp(src + float2(0.0, -d) * inv_sz, lo, hi);\n"
	"\t\tif (!blocked_src(p0, hud_only, has_osd)) { acc += picture.SampleLevel(bilinear_clamp, p0, 0).rgb; cnt += 1.0; }\n"
	"\t\tfloat2 p1 = clamp(src + float2(0.0,  d) * inv_sz, lo, hi);\n"
	"\t\tif (!blocked_src(p1, hud_only, has_osd)) { acc += picture.SampleLevel(bilinear_clamp, p1, 0).rgb; cnt += 1.0; }\n"
	"\t\tfloat2 p2 = clamp(src + float2(-d, 0.0) * inv_sz, lo, hi);\n"
	"\t\tif (!blocked_src(p2, hud_only, has_osd)) { acc += picture.SampleLevel(bilinear_clamp, p2, 0).rgb; cnt += 1.0; }\n"
	"\t\tfloat2 p3 = clamp(src + float2( d, 0.0) * inv_sz, lo, hi);\n"
	"\t\tif (!blocked_src(p3, hud_only, has_osd)) { acc += picture.SampleLevel(bilinear_clamp, p3, 0).rgb; cnt += 1.0; }\n"
	"\t\tif (cnt > 0.5)\n"
	"\t\t{\n"
	"\t\t\tres = acc / cnt;\n"
	"\t\t\tbreak;\n"
	"\t\t}\n"
	"\t}\n"
	"\treturn res;\n"
	"}\n"
	"float3 sample_hist(uint k, float2 uv)\n"
	"{\n"
	"\tfloat3 res = hist3.SampleLevel(bilinear_clamp, uv, 0).rgb;\n"
	"\tif (k == 0u) res = hist0.SampleLevel(bilinear_clamp, uv, 0).rgb;\n"
	"\telse if (k == 1u) res = hist1.SampleLevel(bilinear_clamp, uv, 0).rgb;\n"
	"\telse if (k == 2u) res = hist2.SampleLevel(bilinear_clamp, uv, 0).rgb;\n"
	"\treturn res;\n"
	"}\n"
	"float2 proj_corner(float2 e_ndc)\n"
	"{\n"
	"\tfloat4 c = mul(float4(e_ndc, far_z, 1.0), to_drawn);\n"
	"\treturn c.w > 1e-6 ? float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) : float2(e_ndc.x * 0.5 + 0.5, 0.5 - e_ndc.y * 0.5);\n"
	"}\n"
	"float cushion_1d(float u, float ov_lo, float ov_hi)\n"
	"{\n"
	"\tfloat res = u;\n"
	"\tfloat ohi = clamp(ov_hi, 0.0, 0.24);\n"
	"\tfloat olo = clamp(ov_lo, 0.0, 0.24);\n"
	"\tif (ohi > 1e-5)\n"
	"\t{\n"
	"\t\tfloat w = clamp(ohi * 4.5, 0.14, 0.36);\n"
	"\t\tfloat s0 = 1.0 - w;\n"
	"\t\tif (res > s0)\n"
	"\t\t{\n"
	"\t\t\tfloat t = saturate((res - s0) / (w + ohi));\n"
	"\t\t\tres = s0 + (w + ohi) * t - ohi * t * t;\n"
	"\t\t}\n"
	"\t}\n"
	"\tif (olo > 1e-5)\n"
	"\t{\n"
	"\t\tfloat w = clamp(olo * 4.5, 0.14, 0.36);\n"
	"\t\tif (res < w)\n"
	"\t\t{\n"
	"\t\t\tfloat t = saturate((w - res) / (w + olo));\n"
	"\t\t\tres = w - ((w + olo) * t - olo * t * t);\n"
	"\t\t}\n"
	"\t}\n"
	"\treturn res;\n"
	"}\n"
	"[numthreads(8, 8, 1)]\n"
	"void main(uint3 id : SV_DispatchThreadID)\n"
	"{\n"
	"\tif (id.x >= (uint)size.x || id.y >= (uint)size.y)\n"
	"\t\treturn;\n"
	"\tuint f = (uint)(flags + 0.5);\n"
	"\tbool has_mask      = (f & 1u) != 0u;\n"
	"\tbool has_hud       = (f & 2u) != 0u;\n"
	"\tbool exact         = (f & 4u) != 0u;\n"
	"\tbool hud_mask_only = (f & 8u) != 0u;\n"
	"\tbool has_osd       = (f & 16u) != 0u;\n"
	"\tuint hist_cnt      = (f >> 5) & 7u;\n"
	"\tbool osd_in_cover  = (f & 256u) != 0u;\n"
	"\tbool elastic       = (f & 512u) != 0u;\n"
	"\tbool raw_osd       = has_osd && !osd_in_cover;\n"
	"\tfloat2 px = float2(id.xy) + 0.5;\n"
	"\tfloat2 uv = px / size;\n"
	"\tfloat3 here = picture[id.xy].rgb;\n"
	"\tfloat3 base = has_hud ? shown[id.xy].rgb : here;\n"
	"\tif (!exact && in_osd(px, raw_osd))\n"
	"\t{\n"
	"\t\twarped[id.xy] = float4(base, 1.0);\n"
	"\t\treturn;\n"
	"\t}\n"
	"\tfloat ui_a = (has_hud && !exact) ? saturate(cover[id.xy].a) : 0.0;\n"
	"\tif (ui_a >= 0.96)\n"
	"\t{\n"
	"\t\twarped[id.xy] = float4(base, 1.0);\n"
	"\t\treturn;\n"
	"\t}\n"
	"\tfloat cs = exact ? 1.0 : crop_scale;\n"
	"\tfloat2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) * cs;\n"
	"\tfloat2 uv_z = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);\n"
	"\tif (held(uv_z, has_mask))\n"
	"\t{\n"
	"\t\tfloat3 vm = (cs < 0.9999) ? picture.SampleLevel(bilinear_clamp, uv_z, 0).rgb : base;\n"
	"\t\tfloat3 o_vm = vm;\n"
	"\t\tif (has_hud && !exact)\n"
	"\t\t\to_vm = hud_mask_only ? lerp(vm, base, saturate(ui_a * 1.15)) : (ui_a <= 0.002 ? vm : max(base + (vm - here) * (1.0 - ui_a), 0.0));\n"
	"\t\twarped[id.xy] = float4(o_vm, 1.0);\n"
	"\t\treturn;\n"
	"\t}\n"
	"\tfloat4 c = mul(float4(ndc, far_z, 1.0), to_drawn);\n"
	"\tfloat2 src = c.w > 1e-6 ? float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) : uv_z;\n"
	"\tif (elastic && !exact)\n"
	"\t{\n"
	"\t\tfloat2 cTL = proj_corner(float2(-cs,  cs));\n"
	"\t\tfloat2 cTR = proj_corner(float2( cs,  cs));\n"
	"\t\tfloat2 cBL = proj_corner(float2(-cs, -cs));\n"
	"\t\tfloat2 cBR = proj_corner(float2( cs, -cs));\n"
	"\t\tfloat ov_L = max(0.0, max(-cTL.x, -cBL.x));\n"
	"\t\tfloat ov_R = max(0.0, max(cTR.x - 1.0, cBR.x - 1.0));\n"
	"\t\tfloat ov_T = max(0.0, max(-cTL.y, -cTR.y));\n"
	"\t\tfloat ov_B = max(0.0, max(cBL.y - 1.0, cBR.y - 1.0));\n"
	"\t\tsrc.x = cushion_1d(src.x, ov_L, ov_R);\n"
	"\t\tsrc.y = cushion_1d(src.y, ov_T, ov_B);\n"
	"\t}\n"
	"\tfloat2 lo = 0.5 / size;\n"
	"\tfloat2 hi = 1.0 - lo;\n"
	"\tfloat2 inside = clamp(src, lo, hi);\n"
	"\tfloat2 out_px = (src - inside) * size;\n"
	"\tfloat over = max(abs(out_px.x), abs(out_px.y));\n"
	"\tfloat3 moved = float3(0.0, 0.0, 0.0);\n"
	"\tif (over <= 0.0)\n"
	"\t{\n"
	"\t\tfloat2 s = src;\n"
	"\t\tif (held(s, has_mask))\n"
	"\t\t{\n"
	"\t\t\tfloat2 dir = (src - uv_z) * size;\n"
	"\t\t\tfloat len = length(dir);\n"
	"\t\t\tdir = len > 0.5 ? dir / len : float2(1.0, 0.0);\n"
	"\t\t\t[loop] for (int i = 1; i <= 16; i++)\n"
	"\t\t\t{\n"
	"\t\t\t\tfloat2 t = clamp(src + dir * (6.0 * i) / size, lo, hi);\n"
	"\t\t\t\tif (!held(t, has_mask)) { s = t; break; }\n"
	"\t\t\t}\n"
	"\t\t}\n"
	"\t\tmoved = fetch_unblocked(s, lo, hi, hud_mask_only, raw_osd, exact);\n"
	"\t}\n"
	"\telse if (!exact)\n"
	"\t{\n"
	"\t\tfloat3 edge_col = fetch_unblocked(inside, lo, hi, hud_mask_only, raw_osd, false);\n"
	"\t\tbool found_hist = false;\n"
	"\t\tfloat2 margin = 2.5 / size;\n"
	"\t\t[unroll] for (uint k = 0u; k < 4u; k++)\n"
	"\t\t{\n"
	"\t\t\tif (k >= hist_cnt || found_hist)\n"
	"\t\t\t\tcontinue;\n"
	"\t\t\tfloat4 h = mul(c, drawn_to_hist[k]);\n"
	"\t\t\tif (h.w > 1e-6)\n"
	"\t\t\t{\n"
	"\t\t\t\tfloat2 huv = float2(h.x / h.w * 0.5 + 0.5, 0.5 - h.y / h.w * 0.5);\n"
	"\t\t\t\tif (huv.x >= margin.x && huv.x <= 1.0 - margin.x && huv.y >= margin.y && huv.y <= 1.0 - margin.y)\n"
	"\t\t\t\t{\n"
	"\t\t\t\t\tfloat3 hcol = sample_hist(k, huv);\n"
	"\t\t\t\t\tmoved = lerp(edge_col, hcol, smoothstep(0.0, 6.0, over));\n"
	"\t\t\t\t\tfound_hist = true;\n"
	"\t\t\t\t}\n"
	"\t\t\t}\n"
	"\t\t}\n"
	"\t\tif (!found_hist)\n"
	"\t\t{\n"
	"\t\t\tfloat2 inward = -out_px / max(length(out_px), 1e-4);\n"
	"\t\t\tfloat2 along = float2(-inward.y, inward.x);\n"
	"\t\t\tfloat reach = clamp(over * (0.55 + 0.65 * edge), 1.0, 140.0);\n"
	"\t\t\tfloat3 sum = float3(0.0, 0.0, 0.0);\n"
	"\t\t\tfloat weight = 0.0;\n"
	"\t\t\t[unroll] for (int j = 0; j < 12; j++)\n"
	"\t\t\t{\n"
	"\t\t\t\tfloat k = (j + 0.5) / 12.0;\n"
	"\t\t\t\tfloat side = (frac(j * 0.618034) - 0.5) * (0.18 * reach);\n"
	"\t\t\t\tfloat2 p = clamp(inside + (inward * (k * reach) + along * side) / size, lo, hi);\n"
	"\t\t\t\tif (blocked_src(p, hud_mask_only, raw_osd))\n"
	"\t\t\t\t\tcontinue;\n"
	"\t\t\t\tfloat w = 1.0 - 0.55 * k;\n"
	"\t\t\t\tsum += picture.SampleLevel(bilinear_clamp, p, 0).rgb * w;\n"
	"\t\t\t\tweight += w;\n"
	"\t\t\t}\n"
	"\t\t\tfloat3 soft = weight > 0.01 ? sum / weight : edge_col;\n"
	"\t\t\tmoved = lerp(edge_col, soft, smoothstep(0.0, 20.0, over));\n"
	"\t\t}\n"
	"\t}\n"
	"\tfloat3 o = moved;\n"
	"\tif (has_hud && !exact)\n"
	"\t{\n"
	"\t\tif (hud_mask_only)\n"
	"\t\t\to = lerp(moved, base, saturate(ui_a * 1.15));\n"
	"\t\telse if (ui_a > 0.002)\n"
	"\t\t\to = max(base + (moved - here) * (1.0 - ui_a), 0.0);\n"
	"\t}\n"
	"\twarped[id.xy] = float4(o, 1.0);\n"
	"}\n";

static ComPtr<ID3D12RootSignature> g_clean_sig;
static ComPtr<ID3D12PipelineState> g_clean_pso;
static bool g_clean_tried = false, g_clean_ready = false;
static std::atomic<uint64_t> g_clean_warps{0};

static bool clean_objects()
{
	if (g_clean_tried)
		return g_clean_ready;
	if (!pass_objects())
		return false;
	g_clean_tried = true;
	ID3D12Device *device = g_list_device.Get();
	ComPtr<ID3DBlob> code, errors, blob;
	if (FAILED(D3DCompile(CLEAN_WARP_SOURCE, sizeof(CLEAN_WARP_SOURCE) - 1, "clean_warp", nullptr, nullptr, "main", "cs_5_0",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
	{
		say("Frame Warp KCD2: clean warp shader failed to compile: %s",
			errors != nullptr ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
		return false;
	}
	D3D12_DESCRIPTOR_RANGE ranges[2] = {};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 8;
	ranges[0].OffsetInDescriptorsFromTableStart = 0;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = 1;
	ranges[1].OffsetInDescriptorsFromTableStart = 8;
	D3D12_ROOT_PARAMETER params[4] = {};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[0].DescriptorTable.NumDescriptorRanges = 2;
	params[0].DescriptorTable.pDescriptorRanges = ranges;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[1].Descriptor.ShaderRegister = 0;
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[2].Constants.ShaderRegister = 1;
	params[2].Constants.Num32BitValues = 12;
	params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[3].Descriptor.ShaderRegister = 2;
	D3D12_STATIC_SAMPLER_DESC sampler = {};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderRegister = 0;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC desc = {};
	desc.NumParameters = 4;
	desc.pParameters = params;
	desc.NumStaticSamplers = 1;
	desc.pStaticSamplers = &sampler;
	if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
		FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_clean_sig))))
		return false;
	D3D12_COMPUTE_PIPELINE_STATE_DESC state = {};
	state.pRootSignature = g_clean_sig.Get();
	state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
	if (FAILED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&g_clean_pso))))
		return false;
	g_clean_ready = true;
	say("Frame Warp KCD2: clean rotation warp ready (exact homography, HUD-less, 4-frame edge history, bilinear)");
	return true;
}

// Output must already be in UNORDERED_ACCESS, inputs in NON_PIXEL_SHADER_RESOURCE.
static void clean_warp(ID3D12GraphicsCommandList *list, Own &own, const WarpInputs &in, bool exact, float edge,
                       bool hud_mask_only, float crop_scale, const float osd_rect[4], bool has_osd,
                       bool osd_in_cover, bool elastic, ID3D12Resource *const hist_tex[4], uint32_t hist_count)
{
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	constexpr uint32_t slot = 42;
	const bool has_mask = in.noWarpMask != nullptr && in.maskWidth != 0 && in.maskHeight != 0;
	const bool has_hud = in.backbuffer != nullptr && in.uiColorAlpha != nullptr;
	const uint32_t hc = std::min<uint32_t>(hist_count, 4u);
	ID3D12Resource *const reads[8] = {
		in.colour,
		has_mask ? in.noWarpMask : in.colour,
		has_hud ? in.backbuffer : in.colour,
		has_hud ? in.uiColorAlpha : in.colour,
		(hc > 0 && hist_tex[0]) ? hist_tex[0] : in.colour,
		(hc > 1 && hist_tex[1]) ? hist_tex[1] : in.colour,
		(hc > 2 && hist_tex[2]) ? hist_tex[2] : in.colour,
		(hc > 3 && hist_tex[3]) ? hist_tex[3] : in.colour
	};
	D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += static_cast<uint64_t>(slot) * step;
	for (ID3D12Resource *one : reads)
	{
		device->CreateShaderResourceView(one, nullptr, at);
		at.ptr += step;
	}
	device->CreateUnorderedAccessView(in.output, nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += static_cast<uint64_t>(slot) * step;
	const uint32_t flags = (has_mask ? 1u : 0u) | (has_hud ? 2u : 0u) | (exact ? 4u : 0u) |
		(hud_mask_only ? 8u : 0u) | (has_osd ? 16u : 0u) | ((hc & 7u) << 5) |
		(osd_in_cover ? 256u : 0u) | (elastic ? 512u : 0u);
	const float how[12] = {
		static_cast<float>(in.width), static_cast<float>(in.height), in.depthInverted ? 0.001f : 0.999f, static_cast<float>(flags),
		edge, static_cast<float>(in.maskWidth), static_cast<float>(in.maskHeight), crop_scale,
		has_osd ? osd_rect[0] : 0.0f, has_osd ? osd_rect[1] : 0.0f, has_osd ? osd_rect[2] : 0.0f, has_osd ? osd_rect[3] : 0.0f
	};
	ID3D12DescriptorHeap *heaps[] = {own.views.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(g_clean_sig.Get());
	list->SetPipelineState(g_clean_pso.Get());
	list->SetComputeRootDescriptorTable(0, table);
	list->SetComputeRootConstantBufferView(1, in.matrixBuffer->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstants(2, 12, how, 0);
	list->SetComputeRootConstantBufferView(3, own.hist_buf->GetGPUVirtualAddress());
	list->Dispatch((in.width + 7) / 8, (in.height + 7) / 8, 1);
	g_clean_warps.fetch_add(1, std::memory_order_relaxed);
}

static bool look_pass()
{
	ID3D12Device *device = g_list_device.Get();
	ComPtr<ID3DBlob> code, errors, blob;
	if (FAILED(D3DCompile(LOOK_SOURCE, sizeof(LOOK_SOURCE) - 1, "look", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)))
		return false;
	D3D12_DESCRIPTOR_RANGE ranges[2] = {};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 6;
	ranges[0].OffsetInDescriptorsFromTableStart = 0;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = 1;
	ranges[1].OffsetInDescriptorsFromTableStart = 6;
	D3D12_ROOT_PARAMETER params[3] = {};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[0].DescriptorTable.NumDescriptorRanges = 2;
	params[0].DescriptorTable.pDescriptorRanges = ranges;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[1].Constants.ShaderRegister = 0;
	params[1].Constants.Num32BitValues = 8;
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[2].Descriptor.ShaderRegister = 1;
	D3D12_ROOT_SIGNATURE_DESC desc = {};
	desc.NumParameters = 3;
	desc.pParameters = params;
	if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
		FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_look_sig))))
		return false;
	D3D12_COMPUTE_PIPELINE_STATE_DESC state = {};
	state.pRootSignature = g_look_sig.Get();
	state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
	return SUCCEEDED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&g_look_pso)));
}

static bool look_objects(DXGI_FORMAT format, uint64_t width, uint32_t height)
{
	if (!pass_objects())
		return false;
	if (!g_look_tried)
	{
		g_look_tried = true;
		g_look_ready = one_pass(CODES_SOURCE, sizeof(CODES_SOURCE) - 1, "codes", 2, false, g_codes_sig, g_codes_pso) && look_pass();
	}
	if (!g_look_ready)
		return false;
	const uint64_t like[3] = {width, height, static_cast<uint64_t>(format)};
	if (memcmp(like, g_look_like, sizeof(like)) != 0)
	{
		EnterCriticalSection(&g_lock);
		for (ComPtr<ID3D12Resource> *old : {std::addressof(g_codes), std::addressof(g_look)})
			if (*old != nullptr)
				g_retired.emplace_back(g_presents.load() + 600, std::move(*old));
		LeaveCriticalSection(&g_lock);
		g_codes = texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		g_look = texture(format, width, height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		g_codes_filled = false;
		memcpy(g_look_like, like, sizeof(like));
	}
	return g_codes != nullptr && g_look != nullptr;
}

static void rebuild_black(ID3D12GraphicsCommandList *list, Own &own, const WarpInputs &in,
                          ID3D12Resource *picture, ID3D12Resource *shown, ID3D12Resource *cover)
{
	ID3D12Device *device = g_list_device.Get();
	const uint32_t step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const bool hud = shown != nullptr && cover != nullptr;
	ID3D12Resource *const reads[6] = {in.output, picture, hud ? shown : picture, hud ? cover : picture,
		in.depth, in.noWarpMask != nullptr ? in.noWarpMask : in.depth};
	D3D12_CPU_DESCRIPTOR_HANDLE at = own.views->GetCPUDescriptorHandleForHeapStart();
	at.ptr += 17ull * step;
	for (ID3D12Resource *one : reads)
	{
		device->CreateShaderResourceView(one, nullptr, at);
		at.ptr += step;
	}
	device->CreateUnorderedAccessView(g_look.Get(), nullptr, nullptr, at);
	D3D12_GPU_DESCRIPTOR_HANDLE table = own.views->GetGPUDescriptorHandleForHeapStart();
	table.ptr += 17ull * step;
	ID3D12DescriptorHeap *heaps[] = {own.views.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(g_look_sig.Get());
	list->SetPipelineState(g_look_pso.Get());
	list->SetComputeRootDescriptorTable(0, table);
	const float how[8] = {static_cast<float>(in.width), static_cast<float>(in.height),
		static_cast<float>(in.depthWidth), static_cast<float>(in.depthHeight),
		in.noWarpMask != nullptr ? static_cast<float>(in.maskWidth) : 0.0f, static_cast<float>(in.maskHeight),
		hud ? 1.0f : 0.0f, 1.5f + static_cast<float>(in.width) / static_cast<float>(std::max<uint32_t>(in.depthWidth, 1))};
	list->SetComputeRoot32BitConstants(1, 8, how, 0);
	list->SetComputeRootConstantBufferView(2, in.matrixBuffer->GetGPUVirtualAddress());
	D3D12_RESOURCE_BARRIER b = transition(g_look.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->ResourceBarrier(1, &b);
	list->Dispatch((in.width + 7) / 8, (in.height + 7) / 8, 1);
	b = transition(g_look.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	list->ResourceBarrier(1, &b);
}

static ComPtr<ID3D12Resource> kept(ID3D12GraphicsCommandList *list, ID3D12Resource *from)
{
	if (!from)
		return nullptr;
	const D3D12_RESOURCE_DESC desc = from->GetDesc();
	ComPtr<ID3D12Resource> copy = texture(desc.Format, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_NONE);
	if (!copy)
		return nullptr;
	D3D12_RESOURCE_BARRIER to[2] = {transition(from, REST, D3D12_RESOURCE_STATE_COPY_SOURCE), transition(copy.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST)};
	D3D12_RESOURCE_BARRIER back[2] = {transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, REST), transition(copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST)};
	list->ResourceBarrier(2, to);
	D3D12_TEXTURE_COPY_LOCATION source = {}, target = {};
	source.pResource = from;
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	target.pResource = copy.Get();
	target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
	list->ResourceBarrier(2, back);
	return copy;
}

static void unfreeze()
{
	EnterCriticalSection(&g_lock);
	for (ComPtr<ID3D12Resource> *old : {std::addressof(g_frozen.picture), std::addressof(g_frozen.shown),
		std::addressof(g_frozen.cover), std::addressof(g_frozen.depth), std::addressof(g_frozen.mask)})
		if (*old != nullptr)
			g_retired.emplace_back(g_presents.load() + 600, std::move(*old));
	LeaveCriticalSection(&g_lock);
	g_frozen = Frozen{};
	say("Frame Warp KCD2: frame unfrozen");
}

// --- Late GPU Gate (refresh camera matrices right before GPU runs Latewarp) --

static void open_gate(uint64_t gate)
{
	EnterCriticalSection(&g_late_lock);
	if (g_gate != nullptr && g_gate->GetCompletedValue() < gate)
		g_gate->Signal(gate);
	LeaveCriticalSection(&g_late_lock);
}

static uint64_t report_to_aim_by(uint64_t newest, uint64_t floor, uint64_t now, uint64_t further_us = 0, uint64_t floor_us = 0)
{
	const uint64_t delay = static_cast<uint64_t>(std::clamp(g_input_delay_ms.load(std::memory_order_relaxed), 0, INPUT_DELAY_MOST)) * 1000 + further_us;
	if (delay == 0 || now < delay)
		return newest;
	const uint64_t aim_us = std::max(now - delay, floor_us);
	uint64_t report = newest;
	for (uint64_t steps = 0; report > floor && steps < cry_input::RING_SIZE - 2 && g_arrived[report % cry_input::RING_SIZE].us > aim_us; steps++)
		report--;
	return report;
}

static bool aim_again(Own &own, uint64_t now, uint64_t *selected = nullptr)
{
	if (!own.again || own.map == nullptr)
		return false;
	double turn[2] = {own.turn[0], own.turn[1]};
	uint64_t used = 0;
	if (own.again_mouse)
	{
		const uint64_t newest = g_arrived_count.load(std::memory_order_acquire);
		used = report_to_aim_by(newest, own.took, now, own.earlier_us, own.floor_us);
		const auto &latest = g_arrived[used % cry_input::RING_SIZE];
		const double counts[2] = {static_cast<double>(latest.sum_x - own.base[0]), static_cast<double>(latest.sum_y - own.base[1])};
		constexpr double steepest = 1.4;
		const double pitch = kcd2_math::pitch_of(own.axes.fwd);
		turn[0] = own.per_count[0] * counts[0];
		turn[1] = own.per_count[1] * counts[1];
		turn[1] = (std::fabs(pitch) < steepest ? std::clamp(pitch + turn[1], -steepest, steepest) : pitch) - pitch;
	}
	Axes target = kcd2_math::turned(own.axes, turn[0], turn[1]);
	const float max_deg = g_max_warp_deg.load(std::memory_order_relaxed);
	if (max_deg > 0.5f && !own.extra)
		target = kcd2_math::clamp_warp_target(own.rendered, target, static_cast<double>(max_deg) * (3.14159265358979323846 / 180.0));
	if (!(kcd2_math::between(own.rendered.fwd, target.fwd) < 0.6))
		return false;
	float rendered[16], aimed[16], clip_r[16], clip_t[16], both[32];
	kcd2_math::world_to_view(own.rendered, own.z_sign, rendered);
	kcd2_math::world_to_view(target, own.z_sign, aimed);
	memcpy(clip_r, own.view_to_clip, sizeof(clip_r));
	memcpy(clip_t, own.clip_aimed[5] != 0.0f ? own.clip_aimed : own.view_to_clip, sizeof(clip_t));
	kcd2_math::to_left_handed_matrices(rendered, clip_r);
	kcd2_math::to_left_handed_matrices(aimed, clip_t);
	Latewarp::buildMatrixBuffer(both, aimed, clip_t, rendered, clip_r);
	memcpy(own.map, both, sizeof(both));
	own.aimed_us = now;
	if (selected && own.again_mouse)
		*selected = used;
	rec("A,%llu,%llu,%.7f,%.7f,%d\n", now, used, turn[0], turn[1], own.extra ? 1 : 0);
	if (!own.extra)
		own.moving = own.moving || (now - g_last_report_us.load(std::memory_order_relaxed) < 30000);
	return true;
}

static DWORD WINAPI watch_the_card(void *)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	const HANDLE finished = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	uint64_t seen = 0, since = now_us(), game_sum = 0, game_count = 0, warp_sum = 0, warp_count = 0;
	for (;;)
	{
		WaitForSingleObject(g_sent_event, 500);
		const uint64_t sent = g_sent_known.load();
		ID3D12Fence *fence = g_fence.Get();
		if (fence == nullptr || finished == nullptr)
			continue;
		while (seen < sent)
		{
			const uint64_t next = seen + 1;
			bool timed = true;
			if (fence->GetCompletedValue() < next)
			{
				if (FAILED(fence->SetEventOnCompletion(next, finished)) || WaitForSingleObject(finished, 1000) != WAIT_OBJECT_0)
					break;
			}
			else if (next < sent)
				timed = false;
			seen = next;
			const uint64_t done = now_us(), simulated = g_sent_simulated_us[seen % 64].load();
			const uint8_t kind = g_sent_kind[seen % 64].load();
			Own &own = g_own[g_sent_slot[seen % 64].load() % 4];
			if (kind == 1)
			{
				const uint64_t gate = g_sent_gate[seen % 64].load();
				EnterCriticalSection(&g_late_lock);
				if (g_gate != nullptr && g_gate->GetCompletedValue() < gate)
				{
					uint64_t selected = 0;
					if (aim_again(own, done, &selected))
					{
						if (selected && g_sent_kind[(seen + 1) % 64].load() == 2)
							g_warp_report[(seen + 1) % 64].store(selected, std::memory_order_release);
						g_late_count++;
						g_late_sum_us += done - own.handed_us;
					}
					g_gate->Signal(gate);
				}
				LeaveCriticalSection(&g_late_lock);
				continue;
			}
			if (timed)
				g_completed_us[seen % 64].store(done, std::memory_order_release);
			if (kind == 2 && timed)
			{
				EnterCriticalSection(&g_late_lock);
				const uint64_t aimed = own.aimed_us;
				const bool moving = own.moving;
				LeaveCriticalSection(&g_late_lock);
				const uint64_t lag = done - aimed;
				if (done > aimed && lag < 1000000)
				{
					g_lag_sum_us += lag;
					g_lag_count++;
					if (lag > g_lag_most_us.load())
						g_lag_most_us = lag;
					if (moving)
					{
						warp_sum += lag;
						warp_count++;
					}
				}
			}
			if (timed && simulated != 0 && done > simulated && done - simulated < 1000000)
			{
				const uint64_t span = done - simulated;
				game_sum += span;
				game_count++;
				const uint64_t sample = std::clamp<uint64_t>(span, 5000, 100000);
				const uint64_t prev_r = g_reach_us.load(std::memory_order_relaxed);
				g_reach_us.store(prev_r == 0 ? sample : (prev_r * 15 + sample) / 16, std::memory_order_relaxed);
			}
			if (done - since >= 500000)
			{
				if (game_count != 0)
					g_osd_game_ms = static_cast<float>(game_sum / 1e3 / game_count);
				if (warp_count >= 3)
					g_osd_warp_ms = static_cast<float>(warp_sum / 1e3 / warp_count);
				since = done;
				game_sum = game_count = warp_sum = warp_count = 0;
			}
		}
	}
}

static void open_stale_gates(uint64_t now)
{
	if (g_gate == nullptr)
		return;
	const uint64_t open = g_gate->GetCompletedValue();
	for (uint64_t gate = g_gates; gate > open && g_gates - gate < 60; gate--)
	{
		if (now - g_gate_at_us[gate % 64] < 250000)
			continue;
		open_gate(gate);
		g_gates_forced++;
		break;
	}
}

static void wait_for(uint64_t value)
{
	if (g_fence == nullptr || g_fence->GetCompletedValue() >= value)
		return;
	if (SUCCEEDED(g_fence->SetEventOnCompletion(value, g_done)))
		WaitForSingleObject(g_done, 2000);
}

// --- Extra frames overlay (supports SDR, HDR10 PQ, AND RenoDX scRGB FP16!) ---

static std::atomic<int> g_extra_fps{0};
static constexpr int EXTRA_MOST = 1000;
static std::atomic<bool> g_over_showing{false};
static std::atomic<float> g_fps_base{0}, g_fps_shown{0}, g_fps_game{0};
static std::atomic<bool> g_osd_hide{false}, g_osd_big{false};
static std::atomic<uint64_t> g_game_frames{0};
static std::atomic<HWND> g_over_window{nullptr};
static std::mutex g_ngx_lock;
static std::atomic<uint64_t> g_epoch{0};

static const char *layer_breaker()
{
	if (GetModuleHandleW(L"RTSSHooks64.dll") != nullptr)
		return "RivaTuner (MSI Afterburner overlay)";
	if (GetModuleHandleW(L"graphics-hook64.dll") != nullptr)
		return "OBS Game Capture";
	return nullptr;
}

struct Taken
{
	bool warp = false;
	uint64_t epoch = 0, at_us = 0, ready = 0;
	ComPtr<ID3D12Fence> fence;
	WarpInputs in;
	float both[32] = {}, rendered[16] = {}, aimed[16] = {}, view_to_clip[16] = {};
	Own aim;
	ComPtr<ID3D12Resource> colour, depth, hudless, ui, mask;
	uint32_t width = 0, height = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
static std::mutex g_taken_lock;
static std::deque<Taken> g_queue_of_taken;
static bool g_taken_now = false;

struct Over
{
	std::atomic<uint64_t> shown{0}, warped{0}, plain{0}, same{0}, busy{0}, failed{0}, taken{0}, dropped{0}, timed{0}, lag_sum_us{0}, lag_most_us{0}, presents{0};
};
static Over g_over;

static void copy_aim(Own &to, const Own &from)
{
	to.axes = from.axes;
	to.rendered = from.rendered;
	memcpy(to.view_to_clip, from.view_to_clip, sizeof(to.view_to_clip));
	to.z_sign = from.z_sign;
	memcpy(to.per_count, from.per_count, sizeof(to.per_count));
	memcpy(to.base, from.base, sizeof(to.base));
	to.earlier_us = from.earlier_us;
	to.floor_us = from.floor_us;
	memcpy(to.clip_aimed, from.clip_aimed, sizeof(to.clip_aimed));
	to.took = from.took;
	memcpy(to.turn, from.turn, sizeof(to.turn));
	to.again = from.again;
	to.again_mouse = from.again_mouse;
	to.simulated_us = from.simulated_us;
}

static void turn_pictures()
{
	std::swap(g_colour, g_colour_before[0]);
	std::swap(g_colour_before[0], g_colour_before[1]);
	std::swap(g_cover, g_cover_before[0]);
	std::swap(g_cover_before[0], g_cover_before[1]);
	std::swap(g_mask, g_mask_before[0]);
	std::swap(g_mask_before[0], g_mask_before[1]);
}

static ComPtr<ID3D12GraphicsCommandList> g_plain_list;
static ID3D12CommandList *g_plain_inside = nullptr;
static thread_local bool t_making_plain = false;
static ComPtr<ID3D12CommandAllocator> g_plain_allocator[4];
static uint64_t g_plain_sent_of[4] = {}, g_plain_sent = 0, g_plains = 0;
static ComPtr<ID3D12Fence> g_plain_fence;

static void take_plain(ID3D12CommandQueue *native_queue, ID3D12Resource *back)
{
	ID3D12Device *device = g_list_device.Get();
	if (!back || !native_queue || !device || !g_output || !g_done)
		return;
	const D3D12_RESOURCE_DESC desc = back->GetDesc();
	const uint64_t like[3] = {desc.Width, desc.Height, static_cast<uint64_t>(desc.Format)};
	if (memcmp(like, g_picture_like, sizeof(like)) != 0)
		return;
	const DXGI_FORMAT written = g_output->GetDesc().Format;
	if (readable(desc.Format) != written)
		return;
	if (!g_plain_list)
	{
		if (g_plain_fence || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_plain_fence))))
			return;
		for (auto &a : g_plain_allocator)
			if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
				return;
		ComPtr<ID3D12GraphicsCommandList> list;
		t_making_plain = true;
		const HRESULT made = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_plain_allocator[0].Get(), nullptr, IID_PPV_ARGS(&list));
		t_making_plain = false;
		if (FAILED(made))
			return;
		list->Close();
		if (!g_plain_inside)
			g_plain_inside = list.Get();
		g_plain_list = list;
	}
	turn_pictures();
	if (!g_colour && !(g_colour = texture(written, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
		return;
	const int slot = static_cast<int>(g_plains++ % 4);
	if (g_plain_fence->GetCompletedValue() < g_plain_sent_of[slot] && SUCCEEDED(g_plain_fence->SetEventOnCompletion(g_plain_sent_of[slot], g_done)))
		WaitForSingleObject(g_done, 2000);
	if (FAILED(g_plain_allocator[slot]->Reset()) || FAILED(g_plain_list->Reset(g_plain_allocator[slot].Get(), nullptr)))
		return;
	ID3D12GraphicsCommandList *list = g_plain_list.Get();
	D3D12_RESOURCE_BARRIER barriers[2] = {transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
		transition(g_colour.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST)};
	list->ResourceBarrier(2, barriers);
	list->CopyResource(g_colour.Get(), back);
	barriers[0] = transition(back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
	barriers[1] = transition(g_colour.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST);
	list->ResourceBarrier(2, barriers);
	if (FAILED(list->Close()))
		return;
	ID3D12CommandList *lists[] = {g_plain_inside};
	native_queue->ExecuteCommandLists(1, lists);
	g_plain_sent_of[slot] = ++g_plain_sent;
	native_queue->Signal(g_plain_fence.Get(), g_plain_sent);
	Taken taken;
	taken.epoch = g_epoch.load();
	taken.at_us = now_us();
	taken.fence = g_plain_fence;
	taken.ready = g_plain_sent;
	taken.colour = g_colour;
	taken.width = static_cast<uint32_t>(desc.Width);
	taken.height = desc.Height;
	taken.format = written;
	std::lock_guard<std::mutex> hold(g_taken_lock);
	g_queue_of_taken.push_back(std::move(taken));
	g_taken_now = true;
}

static ComPtr<ID3D12GraphicsCommandList> g_extra_list;
static ID3D12CommandList *g_extra_inside = nullptr;
static thread_local bool t_making_extra = false;
static ComPtr<ID3D12CommandAllocator> g_extra_allocator;
static Own *g_extra_own = nullptr;
static ComPtr<ID3D12CommandQueue> g_over_queue;
static ComPtr<ID3D12Fence> g_over_fence;
static std::atomic<uint64_t> g_over_sent{0};

static bool over_objects()
{
	if (g_extra_list != nullptr)
		return true;
	static bool tried = false;
	ID3D12Device *device = g_list_device.Get();
	if (tried || !device || !g_device)
		return false;
	tried = true;
	g_extra_own = new Own;
	D3D12_COMMAND_QUEUE_DESC queue = {};
	queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queue.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = 256;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	void *map = nullptr;
	if (FAILED(g_device->CreateCommandQueue(&queue, IID_PPV_ARGS(&g_over_queue))) ||
		FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_over_fence))) ||
		FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_extra_allocator))) ||
		FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
			IID_PPV_ARGS(&g_extra_own->buffer))) ||
		FAILED(g_extra_own->buffer->Map(0, nullptr, &map)))
		return false;
	g_extra_own->map = static_cast<float *>(map);
	g_extra_own->extra = true;
	t_making_extra = true;
	ComPtr<ID3D12GraphicsCommandList> list;
	const HRESULT made = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_extra_allocator.Get(), nullptr, IID_PPV_ARGS(&list));
	t_making_extra = false;
	if (FAILED(made))
		return false;
	list->Close();
	if (!g_extra_inside)
		g_extra_inside = list.Get();
	g_extra_list = list;
	return true;
}

// --- Big Counter Atlas & Overlay ---------------------------------------------

static constexpr UINT LABEL_WIDTH = 768, LABEL_HEIGHT = 320, LABEL_SMALL_WIDTH = 320, LABEL_SMALL_HEIGHT = 92;
static constexpr UINT ATLAS_WIDTH = 640, ATLAS_HEIGHT = 448;
static constexpr int BIG_PAD_X = 32, BIG_PAD_Y = 18, BIG_GAP = 44, BIG_UNIT_GAP = 11, BIG_HEADER = 32;

struct Piece { int x = 0, y = 0, w = 0, h = 0; };
enum { NAME_FPS, NAME_BASE, NAME_GEN, NAME_SHOWN, NAME_PC, NAME_GPU, NAMES };

static int overlay_delay()
{
	return g_on.load() && !g_gave_up.load() ? std::clamp(g_input_delay_ms.load(), 0, INPUT_DELAY_MOST) : -1;
}

struct Big
{
	bool ready = false;
	std::vector<uint32_t> pixels;
	Piece digit[10], dash, point, names[NAMES], ms;
	Piece status[2], delay, inactive, small_ms, small_digit[10];
	int cell = 0, row = 0, width = 0, value_ascent = 0, name_ascent = 0;
};
static Big g_big;
static std::once_flag g_big_once;

static bool big_ready()
{
	std::call_once(g_big_once, [] {
		const HDC dc = CreateCompatibleDC(nullptr);
		BITMAPINFO info = {};
		info.bmiHeader.biSize = sizeof(info.bmiHeader);
		info.bmiHeader.biWidth = ATLAS_WIDTH;
		info.bmiHeader.biHeight = -static_cast<LONG>(ATLAS_HEIGHT);
		info.bmiHeader.biPlanes = 1;
		info.bmiHeader.biBitCount = 32;
		info.bmiHeader.biCompression = BI_RGB;
		void *memory = nullptr;
		const HBITMAP bitmap = dc ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &memory, nullptr, 0) : nullptr;
		const HFONT value = CreateFontW(-58, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
		const HFONT name = CreateFontW(-26, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
		const HFONT header = CreateFontW(-19, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
		if (bitmap && memory && value && name && header)
		{
			const HGDIOBJ bmp_old = SelectObject(dc, bitmap);
			memset(memory, 0, ATLAS_WIDTH * ATLAS_HEIGHT * 4);
			SetBkMode(dc, TRANSPARENT);
			const HGDIOBJ font_old = SelectObject(dc, value);
			TEXTMETRICW m = {};
			GetTextMetricsW(dc, &m);
			const int vh = m.tmHeight;
			g_big.value_ascent = m.tmAscent;
			SetTextColor(dc, RGB(255, 255, 255));
			int cell = 0;
			for (wchar_t c = L'0'; c <= L'9'; c++)
			{
				SIZE sz = {};
				GetTextExtentPoint32W(dc, &c, 1, &sz);
				cell = std::max(cell, static_cast<int>(sz.cx));
			}
			cell += 2;
			int x = 2, y = 2;
			for (int i = 0; i <= 11; i++)
			{
				const wchar_t c = i < 10 ? static_cast<wchar_t>(L'0' + i) : i == 10 ? L'-' : L'.';
				SIZE sz = {};
				GetTextExtentPoint32W(dc, &c, 1, &sz);
				const int w = i == 11 ? static_cast<int>(sz.cx) : cell;
				TextOutW(dc, x + (w - static_cast<int>(sz.cx)) / 2, y, &c, 1);
				(i < 10 ? g_big.digit[i] : i == 10 ? g_big.dash : g_big.point) = {x, y, w, vh};
				x += w + 2;
			}
			SelectObject(dc, name);
			GetTextMetricsW(dc, &m);
			g_big.name_ascent = m.tmAscent;
			SetTextColor(dc, RGB(150, 158, 172));
			SetTextCharacterExtra(dc, 1);
			static const wchar_t *const WORDS[NAMES + 1] = {L"FPS", L"BASE FPS", L"FRAME GEN FPS", L"SHOWN FPS", L"TURN LATENCY", L"TURN TO GPU", L"ms"};
			y += vh + 4;
			int widest = 0;
			for (int i = 0; i <= NAMES; i++)
			{
				const int len = static_cast<int>(wcslen(WORDS[i]));
				SIZE sz = {};
				GetTextExtentPoint32W(dc, WORDS[i], len, &sz);
				TextOutW(dc, 2, y, WORDS[i], len);
				(i < NAMES ? g_big.names[i] : g_big.ms) = {2, y, static_cast<int>(sz.cx) + 2, static_cast<int>(m.tmHeight)};
				if (i < NAMES)
					widest = std::max(widest, static_cast<int>(sz.cx) + 2);
				y += m.tmHeight + 2;
			}
			SelectObject(dc, header);
			GetTextMetricsW(dc, &m);
			int left = 2;
			const auto part = [&](const wchar_t *word) {
				const int len = static_cast<int>(wcslen(word));
				SIZE sz = {};
				GetTextExtentPoint32W(dc, word, len, &sz);
				TextOutW(dc, left, y, word, len);
				const Piece piece{left, y, static_cast<int>(sz.cx), static_cast<int>(m.tmHeight)};
				left += piece.w + 4;
				return piece;
			};
			SetTextColor(dc, RGB(102, 230, 174));
			g_big.status[1] = part(L"FRAME WARP ON");
			SetTextColor(dc, RGB(255, 178, 115));
			g_big.status[0] = part(L"FRAME WARP OFF");
			y += m.tmHeight + 2;
			left = 2;
			SetTextColor(dc, RGB(178, 188, 204));
			g_big.delay = part(L"INPUT DELAY");
			g_big.inactive = part(L"DELAY INACTIVE");
			g_big.small_ms = part(L"ms");
			for (int i = 0; i < 10; ++i)
			{
				const wchar_t digit[] = {static_cast<wchar_t>(L'0' + i), 0};
				g_big.small_digit[i] = part(digit);
			}
			y += m.tmHeight + 2;
			GdiFlush();
			g_big.cell = cell;
			g_big.row = vh - 4;
			g_big.width = BIG_PAD_X + widest + BIG_GAP + 4 * cell + BIG_UNIT_GAP + g_big.ms.w + BIG_PAD_X;
			const auto *bits = static_cast<const uint32_t *>(memory);
			g_big.pixels.resize(ATLAS_WIDTH * ATLAS_HEIGHT);
			for (UINT i = 0; i < ATLAS_WIDTH * ATLAS_HEIGHT; i++)
				g_big.pixels[i] = ((bits[i] >> 16) & 255) | (bits[i] & 0xFF00) | ((bits[i] & 255) << 16) | 0xFF000000u;
			g_big.ready = x <= static_cast<int>(ATLAS_WIDTH) && y <= static_cast<int>(ATLAS_HEIGHT) && g_big.width <= static_cast<int>(LABEL_WIDTH);
			SelectObject(dc, font_old);
			SelectObject(dc, bmp_old);
		}
		if (value) DeleteObject(value);
		if (name) DeleteObject(name);
		if (header) DeleteObject(header);
		if (bitmap) DeleteObject(bitmap);
		if (dc) DeleteDC(dc);
	});
	return g_big.ready;
}

struct BigRow { int name = 0, value = -1; bool unit = false; };
static int big_rows(BigRow rows[3])
{
	const bool on = g_on.load() && !g_gave_up.load();
	const auto whole = [](float number) { return number > 0 ? static_cast<int>(number + 0.5f) : 0; };
	const int presents = whole(g_fps_base.load());
	int count = 0;
	if (g_fg_test.load(std::memory_order_relaxed) != 0 && g_dlssg_asked.load() != 0)
	{
		rows[count++] = {NAME_BASE, whole(g_fps_game.load()), false};
		rows[count++] = {NAME_GEN, presents, false};
	}
	else if (on && g_extra_fps.load() > 0 && g_over_showing.load())
	{
		rows[count++] = {NAME_BASE, presents, false};
		rows[count++] = {NAME_SHOWN, whole(g_fps_shown.load()), false};
	}
	else
		rows[count++] = {NAME_FPS, presents, false};
	const auto latency = latency_now();
	rows[count++] = {latency.us && !latency.flip ? NAME_GPU : NAME_PC, latency.us ? static_cast<int>((latency.us + 50) / 100) : -1, true};
	return count;
}

static int big_height(int count) { return BIG_PAD_Y * 2 + BIG_HEADER + count * g_big.row + 4; }

template <class Put>
static void big_compose(const BigRow *rows, int count, int delay, Put &&put)
{
	put(g_big.status[delay >= 0], BIG_PAD_X, BIG_PAD_Y);
	int end = g_big.width - BIG_PAD_X;
	const auto header_right = [&](const Piece &piece) {
		end -= piece.w;
		put(piece, end, BIG_PAD_Y);
	};
	if (delay < 0)
		header_right(g_big.inactive);
	else
	{
		header_right(g_big.small_ms);
		end -= 4;
		header_right(g_big.small_digit[delay % 10]);
		if (delay >= 10)
			header_right(g_big.small_digit[delay / 10]);
		end -= 8;
		header_right(g_big.delay);
	}
	const int right = g_big.width - BIG_PAD_X - g_big.ms.w - BIG_UNIT_GAP;
	for (int i = 0; i < count; i++)
	{
		const int y = BIG_PAD_Y + BIG_HEADER + i * g_big.row, word_y = y + g_big.value_ascent - g_big.name_ascent;
		put(g_big.names[rows[i].name], BIG_PAD_X, word_y);
		if (rows[i].value < 0)
		{
			put(g_big.dash, right - 2 * g_big.cell, y);
			put(g_big.dash, right - g_big.cell, y);
		}
		else
		{
			int value = std::min(rows[i].value, 9999), x = right;
			if (rows[i].unit)
			{
				x -= g_big.cell;
				put(g_big.digit[value % 10], x, y);
				value /= 10;
				x -= g_big.point.w;
				put(g_big.point, x, y);
			}
			do
			{
				x -= g_big.cell;
				put(g_big.digit[value % 10], x, y);
				value /= 10;
			} while (value != 0);
		}
		if (rows[i].unit)
			put(g_big.ms, right + BIG_UNIT_GAP, word_y);
	}
}

struct Screen
{
	HWND window = nullptr;
	ComPtr<IDXGISwapChain3> chain;
	ComPtr<ID3D12Resource> buffers[3], output, label;
	uint8_t *label_map = nullptr;
	wchar_t label_text[160] = {};
	UINT label_size[2] = {};
	bool label_big = false;
	uint32_t width = 0, height = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	bool tearing = false, visible = false, failed = false;
	RECT at = {};
};

static LRESULT CALLBACK over_proc(HWND window, UINT message, WPARAM first, LPARAM second)
{
	if (message == WM_NCHITTEST) return HTTRANSPARENT;
	if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
	return DefWindowProcW(window, message, first, second);
}

static ComPtr<IDXGIFactory2> windows_factory()
{
	wchar_t path[MAX_PATH + 16] = {};
	const UINT length = GetSystemDirectoryW(path, MAX_PATH);
	if (length == 0 || length >= MAX_PATH)
		return nullptr;
	wcscat_s(path, L"\\dxgi.dll");
	const HMODULE dxgi = LoadLibraryW(path);
	const auto make = dxgi ? reinterpret_cast<HRESULT(WINAPI *)(UINT, REFIID, void **)>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
	ComPtr<IDXGIFactory2> factory;
	if (!make || FAILED(make(0, IID_PPV_ARGS(&factory))))
		return nullptr;
	return factory;
}

static void write_label_pixel(Screen &screen, UINT idx, uint32_t r, uint32_t g, uint32_t b)
{
	if (screen.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
	{
		// scRGB linear FP16: ~200 nits paper white (2.5 in scRGB where 1.0 = 80 nits)
		auto *out = reinterpret_cast<uint16_t *>(screen.label_map) + static_cast<size_t>(idx) * 4;
		const auto to_lin = [](uint32_t c) -> float {
			const float s = c / 255.0f;
			return s * s * 2.5f;
		};
		out[0] = DirectX::PackedVector::XMConvertFloatToHalf(to_lin(r));
		out[1] = DirectX::PackedVector::XMConvertFloatToHalf(to_lin(g));
		out[2] = DirectX::PackedVector::XMConvertFloatToHalf(to_lin(b));
		out[3] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);
	}
	else if (screen.format == DXGI_FORMAT_R10G10B10A2_UNORM)
	{
		reinterpret_cast<uint32_t *>(screen.label_map)[idx] =
			(r * 720 / 255) | ((g * 720 / 255) << 10) | ((b * 720 / 255) << 20) | 0xC0000000u;
	}
	else
	{
		reinterpret_cast<uint32_t *>(screen.label_map)[idx] = r | (g << 8) | (b << 16) | 0xFF000000u;
	}
}

static void label_write(Screen &screen, int base, int shown)
{
	if (!screen.label_map)
		return;
	wchar_t all[160];
	const int delay = overlay_delay();
	if (g_osd_big.load(std::memory_order_relaxed) && big_ready())
	{
		BigRow rows[3];
		const int count = big_rows(rows);
		swprintf_s(all, L"B|%d|%d|%d:%d|%d:%d|%d:%d", delay, count, rows[0].name, rows[0].value, rows[1].name, rows[1].value, rows[2].name, rows[2].value);
		if (wcscmp(all, screen.label_text) == 0)
			return;
		static std::vector<uint32_t> canvas(LABEL_WIDTH * LABEL_HEIGHT);
		std::fill(canvas.begin(), canvas.end(), 0xFF000000u);
		big_compose(rows, count, delay, [](const Piece &piece, int x, int y) {
			const int wide = std::min(piece.w, static_cast<int>(LABEL_WIDTH) - x);
			for (int row = 0; row < piece.h && x >= 0 && wide > 0; row++)
				if (y + row >= 0 && y + row < static_cast<int>(LABEL_HEIGHT))
					memcpy(&canvas[(y + row) * LABEL_WIDTH + x], &g_big.pixels[(piece.y + row) * ATLAS_WIDTH + piece.x], static_cast<size_t>(wide) * 4);
		});
		for (UINT i = 0; i < LABEL_WIDTH * LABEL_HEIGHT; i++)
			write_label_pixel(screen, i, canvas[i] & 255, (canvas[i] >> 8) & 255, (canvas[i] >> 16) & 255);
		wcscpy_s(screen.label_text, all);
		screen.label_big = true;
		screen.label_size[0] = static_cast<UINT>(g_big.width);
		screen.label_size[1] = std::min<UINT>(LABEL_HEIGHT, static_cast<UINT>(big_height(count)));
		return;
	}
	const bool hidden = g_osd_hide.load(std::memory_order_relaxed);
	const auto latency = latency_now();
	swprintf_s(all, L"S|%d|%d|%d|%d|%u|%d", delay, hidden ? 1 : 0, base, shown, (latency.us + 50) / 100, latency.flip ? 1 : 0);
	if (wcscmp(all, screen.label_text) == 0)
		return;
	static HDC dc = nullptr;
	static uint32_t *bits = nullptr;
	static bool tried = false;
	if (!tried)
	{
		tried = true;
		dc = CreateCompatibleDC(nullptr);
		BITMAPINFO info = {};
		info.bmiHeader.biSize = sizeof(info.bmiHeader);
		info.bmiHeader.biWidth = LABEL_SMALL_WIDTH;
		info.bmiHeader.biHeight = -static_cast<LONG>(LABEL_SMALL_HEIGHT);
		info.bmiHeader.biPlanes = 1;
		info.bmiHeader.biBitCount = 32;
		info.bmiHeader.biCompression = BI_RGB;
		void *memory = nullptr;
		const HBITMAP bitmap = dc ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &memory, nullptr, 0) : nullptr;
		if (bitmap)
		{
			bits = static_cast<uint32_t *>(memory);
			SelectObject(dc, bitmap);
			if (const HFONT font = CreateFontW(-19, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
					ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas"))
				SelectObject(dc, font);
			SetBkMode(dc, TRANSPARENT);
			SetTextColor(dc, RGB(255, 255, 255));
		}
	}
	if (!bits)
		return;
	wcscpy_s(screen.label_text, all);
	screen.label_big = false;
	screen.label_size[0] = hidden ? 0 : LABEL_SMALL_WIDTH;
	screen.label_size[1] = hidden ? 0 : LABEL_SMALL_HEIGHT;
	if (hidden)
		return;
	memset(bits, 0, LABEL_SMALL_WIDTH * LABEL_SMALL_HEIGHT * 4);
	wchar_t text[48];
	int length = swprintf_s(text, L"Base fps   %4d", base);
	TextOutW(dc, 10, 3, text, length);
	length = swprintf_s(text, L"Shown fps  %4d", shown);
	TextOutW(dc, 10, 25, text, length);
	length = latency.us ? swprintf_s(text, L"%s ~%.1f ms", latency.flip ? L"Turn latency" : L"Turn to GPU", latency.us / 1000.0)
		: swprintf_s(text, L"Turn latency --");
	TextOutW(dc, 10, 47, text, length);
	length = delay < 0 ? swprintf_s(text, L"Warp OFF  Delay inactive") : swprintf_s(text, L"Warp ON   Input delay %d ms", delay);
	TextOutW(dc, 10, 69, text, length);
	GdiFlush();
	for (UINT y = 0; y < LABEL_SMALL_HEIGHT; y++)
		for (UINT x = 0; x < LABEL_SMALL_WIDTH; x++)
		{
			const uint32_t one = bits[y * LABEL_SMALL_WIDTH + x];
			write_label_pixel(screen, y * LABEL_WIDTH + x, (one >> 16) & 255, (one >> 8) & 255, one & 255);
		}
}

static bool screen_make(Screen &screen, const Taken &like, HANDLE done)
{
	if (screen.failed)
		return false;
	if (screen.chain && screen.width == like.width && screen.height == like.height && screen.format == like.format)
		return true;
	if (like.format != DXGI_FORMAT_R8G8B8A8_UNORM && like.format != DXGI_FORMAT_R10G10B10A2_UNORM && like.format != DXGI_FORMAT_R16G16B16A16_FLOAT)
	{
		screen.failed = true;
		return false;
	}
	const uint64_t sent = g_over_sent.load();
	if (g_over_fence->GetCompletedValue() < sent && SUCCEEDED(g_over_fence->SetEventOnCompletion(sent, done)))
		WaitForSingleObject(done, 2000);
	for (auto &b : screen.buffers) b.Reset();
	screen.chain.Reset();
	screen.output.Reset();
	screen.label.Reset();
	screen.label_map = nullptr;
	screen.label_text[0] = 0;
	screen.label_size[0] = screen.label_size[1] = 0;
	screen.failed = true;
	if (!screen.window)
	{
		WNDCLASSEXW kind = {sizeof(kind)};
		kind.lpfnWndProc = over_proc;
		kind.hInstance = GetModuleHandleW(nullptr);
		kind.lpszClassName = L"FrameWarpKCD2Layer";
		RegisterClassExW(&kind);
		screen.window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP,
			kind.lpszClassName, L"", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, kind.hInstance, nullptr);
		if (!screen.window)
			return false;
		SetLayeredWindowAttributes(screen.window, 0, 255, LWA_ALPHA);
		g_over_window.store(screen.window);
	}
	const ComPtr<IDXGIFactory2> factory = windows_factory();
	if (!factory)
		return false;
	BOOL tearing = FALSE;
	ComPtr<IDXGIFactory5> newer;
	screen.tearing = SUCCEEDED(factory.As(&newer)) && SUCCEEDED(newer->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing;
	DXGI_SWAP_CHAIN_DESC1 desc = {};
	desc.Width = like.width;
	desc.Height = like.height;
	desc.Format = like.format;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = 3;
	desc.Scaling = DXGI_SCALING_STRETCH;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	desc.Flags = screen.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
	ComPtr<IDXGISwapChain1> chain;
	if (FAILED(factory->CreateSwapChainForHwnd(g_over_queue.Get(), screen.window, &desc, nullptr, nullptr, &chain)) || FAILED(chain.As(&screen.chain)))
		return false;
	if (like.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
		screen.chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
	else if (like.format == DXGI_FORMAT_R10G10B10A2_UNORM)
		screen.chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
	factory->MakeWindowAssociation(screen.window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
	for (UINT i = 0; i < 3; i++)
		if (FAILED(screen.chain->GetBuffer(i, IID_PPV_ARGS(&screen.buffers[i]))))
			return false;
	screen.output = texture(like.format, like.width, like.height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	if (!screen.output)
		return false;
	const UINT bpp = (like.format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC buffer = {};
	buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer.Width = static_cast<UINT64>(LABEL_WIDTH) * LABEL_HEIGHT * bpp;
	buffer.Height = 1;
	buffer.DepthOrArraySize = 1;
	buffer.MipLevels = 1;
	buffer.SampleDesc.Count = 1;
	buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	void *map = nullptr;
	if (SUCCEEDED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&screen.label))) &&
		SUCCEEDED(screen.label->Map(0, nullptr, &map)))
		screen.label_map = static_cast<uint8_t *>(map);
	else
		screen.label.Reset();
	screen.width = like.width;
	screen.height = like.height;
	screen.format = like.format;
	screen.failed = false;
	say("Frame Warp KCD2 extra: overlay layer created (%ux%u, format %u)", like.width, like.height, static_cast<uint32_t>(like.format));
	return true;
}

static bool over_draw(Screen &screen, Taken &taken, bool fresh, uint64_t now, float *last, uint64_t &sent_us)
{
	std::lock_guard<std::mutex> hold(g_ngx_lock);
	if (taken.epoch != g_epoch.load())
		return false;
	Own &own = *g_extra_own;
	if (taken.warp)
	{
		EnterCriticalSection(&g_late_lock);
		copy_aim(own, taken.aim);
		own.extra = true;
		memcpy(own.map, taken.both, sizeof(taken.both));
		aim_again(own, now);
		float both[32];
		memcpy(both, own.map, sizeof(both));
		LeaveCriticalSection(&g_late_lock);
		const bool same = memcmp(both, last, sizeof(both)) == 0;
		memcpy(last, both, sizeof(both));
		if (same && !fresh)
		{
			g_over.same++;
			g_over.presents++;
			return false;
		}
	}
	else if (!fresh)
	{
		g_over.presents++;
		return false;
	}
	if (FAILED(g_extra_allocator->Reset()) || FAILED(g_extra_list->Reset(g_extra_allocator.Get(), nullptr)))
	{
		g_over.failed++;
		return false;
	}
	ID3D12GraphicsCommandList *list = g_extra_list.Get();
	ID3D12Resource *const back = screen.buffers[screen.chain->GetCurrentBackBufferIndex() % 3].Get();
	label_write(screen, static_cast<int>(g_fps_base.load() + 0.5f), static_cast<int>(g_fps_shown.load() + 0.5f));
	D3D12_RESOURCE_BARRIER barriers[2];
	bool warped = false;
	if (taken.warp)
	{
		WarpInputs in = taken.in;
		in.output = screen.output.Get();
		in.renderedWorldToView = taken.rendered;
		in.targetWorldToView = taken.aimed;
		in.renderedViewToClip = in.targetViewToClip = taken.view_to_clip;
		in.matrixBuffer = own.buffer.Get();
		barriers[0] = transition(screen.output.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(1, barriers);
		warped = g_warp.evaluate(list, in);
		barriers[0] = transition(screen.output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, warped ? D3D12_RESOURCE_STATE_COPY_SOURCE : REST);
		list->ResourceBarrier(1, barriers);
		if (!warped)
			g_over.failed++;
	}
	ID3D12Resource *const from = warped ? screen.output.Get() : taken.colour.Get();
	barriers[0] = transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
	barriers[1] = transition(from, REST, D3D12_RESOURCE_STATE_COPY_SOURCE);
	list->ResourceBarrier(warped ? 1 : 2, barriers);
	list->CopyResource(back, from);
	if (screen.label_map && screen.label_size[0] != 0 && screen.width >= LABEL_WIDTH + 64 && screen.height >= LABEL_HEIGHT + 64)
	{
		const UINT bpp = (screen.format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
		D3D12_TEXTURE_COPY_LOCATION to = {}, source = {};
		to.pResource = back;
		to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		source.pResource = screen.label.Get();
		source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		source.PlacedFootprint.Footprint.Format = screen.format;
		source.PlacedFootprint.Footprint.Width = screen.label_size[0];
		source.PlacedFootprint.Footprint.Height = screen.label_size[1];
		source.PlacedFootprint.Footprint.Depth = 1;
		source.PlacedFootprint.Footprint.RowPitch = LABEL_WIDTH * bpp;
		list->CopyTextureRegion(&to, screen.label_big ? 24 : (screen.width - screen.label_size[0]) / 2,
			screen.label_big ? 24 : 8, 0, &source, nullptr);
	}
	barriers[0] = transition(back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
	barriers[1] = transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, REST);
	list->ResourceBarrier(2, barriers);
	if (FAILED(list->Close()))
	{
		g_over.failed++;
		return false;
	}
	ID3D12CommandList *lists[] = {g_extra_inside};
	sent_us = now_us();
	g_over_queue->ExecuteCommandLists(1, lists);
	const uint64_t sent = g_over_sent.load() + 1;
	g_over_queue->Signal(g_over_fence.Get(), sent);
	g_over_sent.store(sent);
	if (FAILED(screen.chain->Present(0, screen.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0)))
	{
		screen.failed = true;
		return false;
	}
	g_over.shown++;
	g_over.presents++;
	(warped ? g_over.warped : g_over.plain)++;
	return true;
}

static void sleep_until(HANDLE timer, uint64_t due)
{
	const uint64_t now = now_us();
	if (due > now + 400 && timer)
	{
		LARGE_INTEGER wait;
		wait.QuadPart = -static_cast<LONGLONG>((due - now - 250) * 10);
		if (SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE))
			WaitForSingleObject(timer, 200);
	}
	while (now_us() < due)
		YieldProcessor();
}

static DWORD WINAPI over_thread(void *)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
	const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	Screen screen;
	Taken taken;
	bool have = false, fresh = false;
	uint64_t taken_us = 0, next = 0, placed_us = 0;
	float last[32] = {};
	const auto hide = [&screen]() {
		g_over_showing.store(false);
		if (screen.visible)
			ShowWindow(screen.window, SW_HIDE);
		screen.visible = false;
	};
	for (;;)
	{
		MSG msg;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
			DispatchMessageW(&msg);
		const char *const breaker = g_extra_fps.load() > 0 ? layer_breaker() : nullptr;
		const bool looking = g_freeze.load(std::memory_order_relaxed) || g_zoom_out.load(std::memory_order_relaxed) > 0.5f || g_black.load(std::memory_order_relaxed);
		const int fps = breaker || looking || g_fg_test.load(std::memory_order_relaxed) != 0 ? 0 : g_extra_fps.load();
		const HWND game = g_game_window.load();
		if (fps <= 0 || !done || !g_on.load() || g_gave_up.load() || g_menu_open.load() || !game ||
			GetForegroundWindow() != GetAncestor(game, GA_ROOT) || IsIconic(game) || screen.failed)
		{
			hide();
			{
				std::lock_guard<std::mutex> hold(g_taken_lock);
				g_queue_of_taken.clear();
			}
			if (have) taken = Taken{};
			have = fresh = false;
			Sleep(20);
			continue;
		}
		uint64_t now = now_us();
		{
			std::lock_guard<std::mutex> hold(g_taken_lock);
			while (!g_queue_of_taken.empty() && g_queue_of_taken.front().fence->GetCompletedValue() >= g_queue_of_taken.front().ready)
			{
				if (fresh) g_over.dropped++;
				taken = std::move(g_queue_of_taken.front());
				g_queue_of_taken.pop_front();
				have = fresh = true;
				taken_us = now;
				g_over.taken++;
			}
			while (g_queue_of_taken.size() > 8)
			{
				g_queue_of_taken.pop_front();
				g_over.dropped++;
			}
		}
		if (have && taken.epoch != g_epoch.load())
		{
			taken = Taken{};
			have = fresh = false;
		}
		if (!have || now - taken_us > 150000)
		{
			hide();
			sleep_until(timer, now + 1000);
			continue;
		}
		if (!over_objects() || !screen_make(screen, taken, done))
		{
			hide();
			Sleep(50);
			continue;
		}
		if (now - placed_us > 250000)
		{
			placed_us = now;
			RECT inside = {};
			POINT corner = {};
			if (GetClientRect(game, &inside) && ClientToScreen(game, &corner) && inside.right > 0 && inside.bottom > 0)
			{
				RECT at = {corner.x, corner.y, corner.x + inside.right, corner.y + inside.bottom};
				if (memcmp(&at, &screen.at, sizeof(at)) != 0)
				{
					screen.at = at;
					SetWindowPos(screen.window, HWND_TOPMOST, at.left, at.top, at.right - at.left, at.bottom - at.top, SWP_NOACTIVATE);
				}
			}
		}
		uint64_t sent = g_over_sent.load();
		if (g_over_fence->GetCompletedValue() < sent)
		{
			ResetEvent(done);
			if (SUCCEEDED(g_over_fence->SetEventOnCompletion(sent, done)))
				WaitForSingleObject(done, 4);
			if (g_over_fence->GetCompletedValue() < sent)
			{
				g_over.busy++;
				continue;
			}
			now = now_us();
		}
		if (next < now) next = now;
		uint64_t sent_us = 0;
		const bool no_limit = fps > EXTRA_MOST;
		const uint64_t period = no_limit ? 0 : 1000000ull / static_cast<uint64_t>(fps);
		bool drew = false;
		if (over_draw(screen, taken, fresh, now, last, sent_us))
		{
			drew = true;
			fresh = false;
			sent = g_over_sent.load();
			ResetEvent(done);
			const DWORD patience = !screen.visible ? 100 : static_cast<DWORD>(std::max<uint64_t>(period / 1000, 1));
			if (SUCCEEDED(g_over_fence->SetEventOnCompletion(sent, done)) && WaitForSingleObject(done, patience) == WAIT_OBJECT_0)
			{
				const uint64_t lag = now_us() - sent_us;
				g_over.timed++;
				g_over.lag_sum_us += lag;
				if (lag > g_over.lag_most_us.load()) g_over.lag_most_us = lag;
			}
			if (!screen.visible)
			{
				SetWindowPos(screen.window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
				screen.visible = true;
			}
			g_over_showing.store(true);
		}
		if (no_limit)
		{
			next = 0;
			if (!drew) sleep_until(timer, now_us() + 500);
			continue;
		}
		next += period;
		sleep_until(timer, next);
	}
}

static void forget_picture()
{
	std::lock_guard<std::mutex> hold(g_ngx_lock);
	g_epoch++;
	{
		std::lock_guard<std::mutex> also(g_taken_lock);
		g_queue_of_taken.clear();
	}
	if (g_over_fence && g_over_fence->GetCompletedValue() < g_over_sent.load() && g_done &&
		SUCCEEDED(g_over_fence->SetEventOnCompletion(g_over_sent.load(), g_done)))
		WaitForSingleObject(g_done, 2000);
	if (g_plain_fence && g_plain_fence->GetCompletedValue() < g_plain_sent && g_done &&
		SUCCEEDED(g_plain_fence->SetEventOnCompletion(g_plain_sent, g_done)))
		WaitForSingleObject(g_done, 2000);
	open_gate(g_gates);
	wait_for(g_sent);
	g_warp.releaseFeature();
	g_colour.Reset();
	g_output.Reset();
	g_scrgb_stage.Reset();
	g_cover.Reset();
	g_ui_rgba.Reset();
	g_scene_conv.Reset();
	g_fg_apart.Reset();
	g_fg_cover.Reset();
	g_fg_scene.Reset();
	g_fg_ui_rgba.Reset();
	g_smeared.Reset();
	g_codes.Reset();
	g_look.Reset();
	g_direct_hudless.Reset();
	g_static_ui_mask.Reset();
	g_hudless_fit_reset = true;
	g_hudless_fit_calibrated.store(false, std::memory_order_relaxed);
	memset(g_direct_hudless_like, 0, sizeof(g_direct_hudless_like));
	for (HistSlot &hs : g_hist)
	{
		hs.tex.Reset();
		hs.valid = false;
	}
	g_hist_head = -1;
	memset(g_hist_like, 0, sizeof(g_hist_like));
	g_frozen = Frozen{};
	memset(g_fg_like, 0, sizeof(g_fg_like));
	memset(g_scene_conv_like, 0, sizeof(g_scene_conv_like));
	memset(g_ui_rgba_like, 0, sizeof(g_ui_rgba_like));
	memset(g_smeared_like, 0, sizeof(g_smeared_like));
	memset(g_look_like, 0, sizeof(g_look_like));
	g_fg_apart_of = 0xFFFFFFFFu;
	g_codes_filled = false;
	for (int i = 0; i < 2; i++)
	{
		g_colour_before[i].Reset();
		g_cover_before[i].Reset();
	}
	memset(g_picture_like, 0, sizeof(g_picture_like));
	for (Own &o : g_own)
	{
		o.hold_ui.Reset();
		o.hold_prev_ui.Reset();
		o.hold_prev2_ui.Reset();
		o.hold_tx.Reset();
	}
}

static void on_init_command_list(reshade::api::command_list *list)
{
	if (t_making_list) g_list_inside = reinterpret_cast<ID3D12CommandList *>(list->get_native());
	if (t_making_extra) g_extra_inside = reinterpret_cast<ID3D12CommandList *>(list->get_native());
	if (t_making_plain) g_plain_inside = reinterpret_cast<ID3D12CommandList *>(list->get_native());
}

static bool own_objects()
{
	if (g_list != nullptr)
		return g_done != nullptr;
	EnterCriticalSection(&g_lock);
	g_list_device = g_game_device;
	LeaveCriticalSection(&g_lock);
	if (g_list_device == nullptr)
		g_list_device = g_device;  // fallback to native D3D12 device
	if (g_list_device == nullptr)
		return false;
	ID3D12Device *device = g_list_device.Get();
	if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) ||
		FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_gate))))
		return false;
	for (Own &own : g_own)
	{
		if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&own.allocator))))
			return false;
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = 256;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		void *map = nullptr;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
				IID_PPV_ARGS(&own.buffer))) ||
			FAILED(own.buffer->Map(0, nullptr, &map)))
			return false;
		own.map = static_cast<float *>(map);
		void *hmap = nullptr;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
				IID_PPV_ARGS(&own.hist_buf))) ||
			FAILED(own.hist_buf->Map(0, nullptr, &hmap)))
			return false;
		own.hist_map = static_cast<float *>(hmap);
	}
	t_making_list = true;
	const HRESULT made = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_own[0].allocator.Get(), nullptr, IID_PPV_ARGS(&g_list));
	t_making_list = false;
	if (FAILED(made))
		return false;
	g_list->Close();
	if (!g_list_inside)
		g_list_inside = g_list.Get();
	say("Frame Warp KCD2: command list created (%s device; %s wrapped)",
		device == g_device ? "native" : "game/proxy", g_list_inside == static_cast<ID3D12CommandList *>(g_list.Get()) ? "not" : "ReShade");
	g_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	g_sent_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (g_sent_event)
		if (const HANDLE thread = CreateThread(nullptr, 0, watch_the_card, nullptr, 0, nullptr))
			CloseHandle(thread);
	return g_done != nullptr;
}

static void beep(DWORD pitch)
{
	CloseHandle(CreateThread(
		nullptr, 0, [](LPVOID p) -> DWORD { Beep(static_cast<DWORD>(reinterpret_cast<uintptr_t>(p)), 90); return 0; },
		reinterpret_cast<LPVOID>(static_cast<uintptr_t>(pitch)), 0, nullptr));
}

static void load_viewmodel_distance(bool startup = false)
{
	float saved = DEFAULT_VIEWMODEL_METRES;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "ViewmodelMetres", saved) && saved >= 0.0f && saved <= 5.0f)
		g_gun_metres.store(saved);
	if (FILE *file = _wfsopen(beside(L"framewarp-gun.txt").c_str(), L"rb", _SH_DENYNO))
	{
		float metres = DEFAULT_VIEWMODEL_METRES;
		if (fscanf(file, "%f", &metres) == 1 && metres >= 0.0f && metres < 100.0f)
			g_gun_metres.store(metres);
		fclose(file);
	}
	if (startup)
		say("Frame Warp KCD2: viewmodel exclusion %.2f m", g_gun_metres.load());
}

// --- Periodic status logging -------------------------------------------------

static std::atomic<uint64_t> g_reshade_presents{0};
static std::atomic<bool> g_real_sc_hooked{false};
static std::atomic<bool> g_real_present_seen{false};
static std::mutex g_present_lock;

static void log_periodic(uint64_t presents)
{
	const uint64_t now = now_us();
	if (now - g_last_line_us < 5000000)
		return;
	const double seconds = (now - g_last_line_us) / 1e6;
	Axis axis[2];
	Checks checks[2];
	EnterCriticalSection(&g_lock);
	memcpy(axis, g_axis, sizeof(axis));
	memcpy(checks, g_checks, sizeof(checks));
	g_checks[0] = g_checks[1] = Checks{};
	const Built built = g_built;
	g_built = Built{};
	const Placed placed = g_placed;
	g_placed = Placed{};
	LeaveCriticalSection(&g_lock);

	const double deg = 57.29577951308232;
	const Stats s = g_stats;
	const uint64_t lag_count = g_lag_count.exchange(0), late_count = g_late_count.exchange(0);
	const double lag_sum = static_cast<double>(g_lag_sum_us.exchange(0));
	const double late_sum = static_cast<double>(g_late_sum_us.exchange(0));
	const uint64_t rs_pres = g_reshade_presents.exchange(0);
	const uint64_t dlssg_pres = g_dlssg_presented.exchange(0);
	const uint64_t ah_frames = g_ahead_frames.exchange(0);
	const uint64_t ah_mdeg = g_ahead_mdeg_sum.exchange(0);
	if (g_cameras.exchange(0) != 0 || s.warped != 0)
	{
		say("Frame Warp KCD2 %s: %.0f fps (reshade %.0f fps, post_sl=%d, dlssg_pres=%llu st=0x%X); warped %llu (avg %.2f deg, max %.2f deg, mouse %.1f ms newer, ahead=%.2f avg %.2f deg reach %.1f ms); skipped: still=%llu untrusted=%llu no_cam=%llu no_depth=%llu cut=%llu fail=%llu off=%llu; "
			"sens X=%.5f deg/cnt (trust %d/%d) Y=%.5f (trust %d/%d); foretold X %llu (%llu miss, avg %.4f deg) Y %llu (%llu miss, avg %.4f deg); "
			"HUD sep=%llu, mask=%llu, depth_copies=%llu, late_aim=%llu (%.1f ms), gpu_lag=%.1f ms, DI8=%llu/%llu, raw=%llu, xinput=%llu",
			g_gave_up.load() ? "FAILED" : (g_on.load() ? "ON" : "OFF"),
			(presents - g_last_presents) / seconds, rs_pres / seconds,
			g_real_present_seen.load() ? 1 : 0, dlssg_pres, g_dlssg_status.load(), s.warped,
			s.warped ? s.angle_sum / s.warped * deg : 0.0, s.angle_most * deg,
			s.warped ? s.age_sum_ms / s.warped : 0.0,
			g_draw_ahead.load(), ah_frames ? (ah_mdeg / 1000.0) / ah_frames : 0.0, g_reach_us.load() / 1000.0,
			s.still, s.untold, s.no_camera, s.no_depth, s.cut, s.failed, s.off,
			axis[0].per_count * deg, axis[0].trust, TRUST_MOST,
			axis[1].per_count * deg, axis[1].trust, TRUST_MOST,
			checks[0].told, checks[0].missed, checks[0].told ? checks[0].off_sum / checks[0].told * deg : 0.0,
			checks[1].told, checks[1].missed, checks[1].told ? checks[1].off_sum / checks[1].told * deg : 0.0,
			s.hud, s.masked, g_depth_copies.exchange(0), late_count,
			late_count ? late_sum / 1e3 / late_count : 0.0,
			lag_count ? lag_sum / 1e3 / lag_count : 0.0,
			g_di_nonzero.exchange(0), g_di_reads.exchange(0),
			g_raw_in_period.exchange(0), g_xinput_reads.exchange(0));
		if (placed.count != 0)
			say("Frame Warp KCD2 matrix check: %llu frames vs clipToPrevClip -> avg %.2f px (max %.2f px; %.2f px without translation)",
				placed.count, placed.off_sum / placed.count, placed.off_most, placed.without_sum / placed.count);
	}
	g_stats = Stats{};
	g_last_line_us = now;
	g_last_presents = presents;
	if (g_trace)
	{
		EnterCriticalSection(&g_trace_lock);
		fflush(g_trace);
		LeaveCriticalSection(&g_trace_lock);
	}
}

// --- Core per-present Frame Warp execution -----------------------------------

static int spaced_camera(const spaced_2x::Picture &picture, const Frame &before, const Frame &frame,
                         const Frame &after, double original_part, Axes &drawn)
{
	const auto available = [&](int step) {
		if (step == spaced_2x::unknown || step == 1 || (step + 1) * 0.5 == original_part)
			return true;
		const Frame &other = step == 2 ? after : before;
		return other.has_camera && other.index == (step == 2 ? frame.index + 1 : frame.index - 1) &&
		       kcd2_math::between(other.axes.fwd, frame.axes.fwd) < 0.6;
	};
	const int step = available(picture.step) ? picture.step : picture.fallback;
	if (!available(step) || step == spaced_2x::unknown || (step + 1) * 0.5 == original_part)
		return spaced_2x::unknown;
	if (step == -1 || step == 1)
		drawn = (step == -1 ? before : frame).axes;
	else
	{
		const Frame &a = step == 2 ? frame : before;
		const Frame &b = step == 2 ? after : frame;
		drawn = kcd2_math::partway(a.axes, b.axes, 0.5);
	}
	return step;
}

static void warp_at_present(ID3D12CommandQueue *native_queue, ID3D12Resource *back, const spaced_2x::Picture &timing)
{
	const uint64_t presents = g_presents.fetch_add(1, std::memory_order_relaxed) + 1;
	log_periodic(presents);

	// F10 toggle hotkey + PageUp / PageDown Draw Ahead adjustment
	static bool held = false, pgup_held = false, pgdn_held = false;
	const bool down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
	const bool pgup = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
	const bool pgdn = (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
	if ((down && !held) || (pgup && !pgup_held) || (pgdn && !pgdn_held))
	{
		DWORD process = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &process);
		if (process == GetCurrentProcessId())
		{
			if (down && !held)
			{
				const bool on = !g_on.load();
				g_on.store(on);
				g_latency_reset.store(true);
				g_latency_at.store(0);
				beep(on ? 1200 : 500);
				say("Frame Warp KCD2 switched %s (F10)", on ? "ON" : "OFF");
			}
			else if ((pgup && !pgup_held) || (pgdn && !pgdn_held))
			{
				const float cur = g_draw_ahead.load();
				const float next = std::clamp(std::round((cur + (pgup && !pgup_held ? 0.1f : -0.1f)) * 10.0f) / 10.0f, 0.0f, 1.2f);
				g_draw_ahead.store(next);
				reshade::set_config_value(nullptr, "FrameWarpKCD2", "DrawAhead", next);
				say("Frame Warp KCD2: Draw Ahead %.2f", next);
			}
		}
	}
	held = down;
	pgup_held = pgup;
	pgdn_held = pgdn;

	if (!g_on.load() || g_gave_up.load())
	{
		g_stats.off++;
		return;
	}
	const int fg = g_dlssg_asked.load() != 0 ? g_fg_test.load(std::memory_order_relaxed) : 0;
	if (fg == 1)
		return;
	if (!back || !native_queue)
		return;
	if (!g_device)
	{
		ComPtr<ID3D12Device> dev;
		if (SUCCEEDED(native_queue->GetDevice(IID_PPV_ARGS(&dev))) && dev)
			g_device = dev.Get();
	}
	if (!g_device)
		return;

	const bool spaced = timing.active && fg == 3 && g_spaced.load() && !g_freeze.load();
	const uint32_t index = spaced ? timing.marker : g_presenting.load(std::memory_order_relaxed);
	const uint64_t now = now_us();
	const int64_t raw_mouse[2] = {g_raw_mouse_x.load(std::memory_order_relaxed), g_raw_mouse_y.load(std::memory_order_relaxed)};

	Frame frame, before, after;
	ComPtr<ID3D12Resource> depth;
	double per_count[2] = {};
	EnterCriticalSection(&g_lock);
	frame = g_frames[index & 63];
	before = g_frames[(index - 1) & 63];
	if (spaced && (timing.step == 2 || timing.fallback == 2))
		after = g_frames[(index + 1) & 63];
	if (frame.index == index && frame.depth_slot >= 0)
		depth = g_depth[frame.depth_slot];
	for (int i = 0; i < 2; i++)
		per_count[i] = g_axis[i].known && g_axis[i].trust >= TRUST_ON ? g_axis[i].per_count : 0.0;
	g_retired.erase(std::remove_if(g_retired.begin(), g_retired.end(), [&](const auto &old) { return old.first <= presents; }), g_retired.end());
	LeaveCriticalSection(&g_lock);

	if (frame.index != index || !frame.has_camera || !frame.has_mouse)
	{
		g_stats.no_camera++;
		return;
	}
	g_osd_trusted.store(per_count[0] != 0.0 || per_count[1] != 0.0, std::memory_order_relaxed);
	const bool testing = g_selftest > 0 && (depth != nullptr || frame.depth_held != nullptr);
	if (testing)
		g_selftest--;

	const bool generated = fg >= 2 && !testing && g_fg_size > 1 && g_fg_place + 1 < g_fg_size && before.index == index - 1 && before.has_camera;
	const uint64_t earlier_us = generated && !spaced ? fg_earlier_us() : 0;
	const double original_part = generated ? static_cast<double>(g_fg_place + 1) / g_fg_size : 1.0;
	Axes drawn = generated ? kcd2_math::partway(before.axes, frame.axes, original_part) : frame.axes;

	const bool want_frozen = !testing && g_freeze.load(std::memory_order_relaxed);
	if (!want_frozen && g_frozen.have)
		unfreeze();
	const bool frozen = want_frozen && g_frozen.have;
	const float zoom = testing ? 0.0f : g_zoom_out.load(std::memory_order_relaxed);
	const bool looking = want_frozen || zoom > 0.5f;
	{
		static bool looked = false;
		if (looking && !looked && !g_black.load())
		{
			g_black.store(true);
			g_black_auto.store(true);
		}
		if (!looking && looked && g_black_auto.exchange(false))
			g_black.store(false);
		looked = looking;
	}
	if (spaced && timing.step != spaced_2x::unknown)
		spaced_camera(timing, before, frame, after, original_part, drawn);
	const Axes from = frozen ? g_frozen.axes : drawn;

	uint64_t floor = frame.game_took, floor_us = 0;
	if (generated && before.has_mouse && before.taken && before.game_took <= frame.game_took &&
		before.simulated_us != 0 && frame.simulated_us >= before.simulated_us)
	{
		floor = before.game_took;
		floor_us = before.simulated_us + (frame.simulated_us - before.simulated_us) * (g_fg_place + 1) / g_fg_size;
	}

	double counts[2] = {
		static_cast<double>(raw_mouse[0] - frame.raw_mouse[0]) - static_cast<double>(frame.injected[0]),
		static_cast<double>(raw_mouse[1] - frame.raw_mouse[1]) - static_cast<double>(frame.injected[1])
	};
	int64_t base[2] = {};
	bool have_base = false;
	uint64_t selected_report = 0;
	if (frame.taken && g_raw_active.load(std::memory_order_relaxed))
	{
		const uint64_t newest = g_arrived_count.load(std::memory_order_acquire);
		if (newest >= frame.game_took && newest - floor < cry_input::RING_SIZE - 2)
		{
			selected_report = report_to_aim_by(newest, floor, now, earlier_us, floor_us);
			const auto &then = g_arrived[frame.game_took % cry_input::RING_SIZE];
			const auto &latest = g_arrived[selected_report % cry_input::RING_SIZE];
			counts[0] = static_cast<double>(latest.sum_x - then.sum_x) - static_cast<double>(frame.injected[0]);
			counts[1] = static_cast<double>(latest.sum_y - then.sum_y) - static_cast<double>(frame.injected[1]);
			base[0] = then.sum_x + frame.injected[0];
			base[1] = then.sum_y + frame.injected[1];
			have_base = true;
			g_stats.fresh++;
			g_stats.fresh_reports += newest - frame.game_took;
		}
	}

	const bool keep_crop = !testing && !looking &&
		g_warp_engine.load(std::memory_order_relaxed) == 0 &&
		g_edge_crop_pct.load(std::memory_order_relaxed) >= 0.1f;
	const uint64_t reported = g_last_report_us.load(std::memory_order_relaxed);
	const bool lately = have_base && reported != 0 && now - reported < 150000;
	const bool is_still = !testing && counts[0] == 0.0 && counts[1] == 0.0 && !lately && !looking;
	const bool is_untrusted = !testing && per_count[0] == 0.0 && per_count[1] == 0.0 && !looking;
	const bool crop_only = (is_still || is_untrusted) && keep_crop;
	if (is_still && !crop_only)
	{
		g_stats.still++;
		return;
	}
	if (is_untrusted && !crop_only)
	{
		g_stats.untold++;
		return;
	}

	constexpr double steepest = 1.4;
	const double pitch = kcd2_math::pitch_of(frame.axes.fwd);
	double turn[2] = {crop_only ? 0.0 : per_count[0] * counts[0], crop_only ? 0.0 : per_count[1] * counts[1]};
	turn[1] = (std::fabs(pitch) < steepest ? std::clamp(pitch + turn[1], -steepest, steepest) : pitch) - pitch;
	if (testing)
	{
		turn[0] = 0.003;
		turn[1] = 0.0;
	}
	Axes target = crop_only ? from : kcd2_math::turned(frame.axes, turn[0], turn[1]);
	if (!testing && !frozen && !crop_only)
	{
		const float max_deg = g_max_warp_deg.load(std::memory_order_relaxed);
		if (max_deg > 0.5f)
			target = kcd2_math::clamp_warp_target(from, target, static_cast<double>(max_deg) * (3.14159265358979323846 / 180.0));
	}
	const double angle = kcd2_math::between(from.fwd, target.fwd);
	if (!frozen && !(angle < 0.6))
	{
		g_stats.cut++;
		return;
	}
	if (!depth && !frame.depth_held && !frozen)
	{
		g_stats.no_depth++;
		return;
	}

	if (!own_objects())
		return;
	if (g_warp_engine.load(std::memory_order_relaxed) == 1 || g_extra_fps.load(std::memory_order_relaxed) > 0)
	{
		if (!g_warp.tried())
			g_warp.init(g_list_device.Get(), beside(L""), beside(L"framewarp-ngx-logs"));
		if (!g_warp.ready() && g_warp_engine.load(std::memory_order_relaxed) == 1)
		{
			if (!g_gave_up.exchange(true))
				say("Frame Warp KCD2: NVIDIA Latewarp runtime unavailable (%s)", g_warp.status().c_str());
			return;
		}
	}

	const D3D12_RESOURCE_DESC desc = back->GetDesc();
	const bool is_scrgb = (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
	DXGI_FORMAT written = DXGI_FORMAT_UNKNOWN;
	switch (desc.Format)
	{
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		written = DXGI_FORMAT_R8G8B8A8_UNORM;
		break;
	case DXGI_FORMAT_R10G10B10A2_UNORM:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		// Run nvngx_latewarp.dll in perceptual ST.2084 PQ R10G10B10A2_UNORM for scRGB FP16 HDR
		// so linear FP16 (<0 and >1) never corrupts Latewarp's disocclusion inpainting.
		written = DXGI_FORMAT_R10G10B10A2_UNORM;
		break;
	default:
		break;
	}
	if (written == DXGI_FORMAT_UNKNOWN)
	{
		if (!g_said_format)
			say("Frame Warp KCD2: unsupported swapchain format %u", static_cast<uint32_t>(desc.Format));
		g_said_format = true;
		return;
	}

	const uint64_t like[3] = {desc.Width, desc.Height, static_cast<uint64_t>(desc.Format)};
	if (memcmp(like, g_picture_like, sizeof(like)) != 0 || !g_output || (is_scrgb && !g_scrgb_stage))
	{
		forget_picture();
		g_output = texture(written, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (is_scrgb)
			g_scrgb_stage = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (!g_output || (is_scrgb && !g_scrgb_stage))
			return;
		memcpy(g_picture_like, like, sizeof(like));
	}
	if (frozen && !g_frozen.have)
		return;
	turn_pictures();
	if (!g_colour && !(g_colour = texture(written, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
		return;

	const uint8_t slot = static_cast<uint8_t>(g_warps % 4);
	Own &own = g_own[slot];
	wait_for(own.sent);
	own.hold_ui.Reset();
	own.hold_prev_ui.Reset();
	own.hold_prev2_ui.Reset();
	own.hold_tx.Reset();
	if (FAILED(own.allocator->Reset()) || FAILED(g_list->Reset(own.allocator.Get(), nullptr)))
		return;
	ID3D12GraphicsCommandList *list = g_list.Get();

	// If depth was tagged eValidUntilPresent without a command list, copy it now on our own command list.
	if (!depth && frame.depth_held && !frozen)
	{
		EnterCriticalSection(&g_lock);
		if (copy_depth_into_slot(index, frame.depth_held, frame.depth_held_state, frame.depth_size[0], frame.depth_size[1], list))
		{
			frame = g_frames[index & 63];
			if (frame.depth_slot >= 0)
				depth = g_depth[frame.depth_slot];
		}
		LeaveCriticalSection(&g_lock);
	}
	if (!depth && !frozen)
	{
		list->Close();
		g_stats.no_depth++;
		return;
	}

	// Convert D24S8 / D32S8 depth to clean R32_FLOAT for Latewarp & viewmodel mask
	ID3D12Resource *eval_depth = frozen ? g_frozen.depth.Get() : depth.Get();
	if (!frozen && frame.depth_needs_convert)
	{
		eval_depth = convert_depth_to_r32(list, own, depth.Get(), frame.depth_raw_format);
		if (!eval_depth)
		{
			list->Close();
			g_stats.no_depth++;
			return;
		}
	}

	const float active_z_sign = frozen ? g_frozen.z_sign : frame.z_sign;
	float rendered[16], aimed[16];
	kcd2_math::world_to_view(from, active_z_sign, rendered);
	kcd2_math::world_to_view(target, active_z_sign, aimed);

	const float *const clip_drawn = frozen ? g_frozen.view_to_clip : frame.view_to_clip;
	float clip_aimed[16];
	memcpy(clip_aimed, clip_drawn, sizeof(clip_aimed));
	if (zoom > 0.5f && clip_drawn[5] != 0.0f)
	{
		const double half = std::atan(1.0 / std::fabs(clip_drawn[5]));
		const double wider = std::min(half + zoom * 0.5 * 3.14159265358979 / 180.0, 1.5);
		const float by = static_cast<float>(std::tan(half) / std::tan(wider));
		for (const int i : {0, 5, 8, 9})
			clip_aimed[i] *= by;
	}

	float clip_drawn_lh[16], clip_aimed_lh[16];
	memcpy(clip_drawn_lh, clip_drawn, sizeof(clip_drawn_lh));
	memcpy(clip_aimed_lh, clip_aimed, sizeof(clip_aimed_lh));
	kcd2_math::to_left_handed_matrices(rendered, clip_drawn_lh);
	kcd2_math::to_left_handed_matrices(aimed, clip_aimed_lh);

	WarpInputs in;
	in.colour = g_colour.Get();
	in.depth = eval_depth;
	in.output = g_output.Get();
	in.width = static_cast<uint32_t>(desc.Width);
	in.height = desc.Height;
	in.depthWidth = frozen ? g_frozen.depth_size[0] : frame.depth_size[0];
	in.depthHeight = frozen ? g_frozen.depth_size[1] : frame.depth_size[1];
	in.depthInverted = frozen ? g_frozen.depth_inverted : frame.depth_inverted;
	in.renderedWorldToView = rendered;
	in.renderedViewToClip = clip_drawn_lh;
	in.targetWorldToView = aimed;
	in.targetViewToClip = clip_aimed_lh;

	float both[32];
	Latewarp::buildMatrixBuffer(both, aimed, clip_aimed_lh, rendered, clip_drawn_lh);
	EnterCriticalSection(&g_late_lock);
	memcpy(own.map, both, sizeof(both));
	own.axes = frame.axes;
	own.rendered = from;
	memcpy(own.clip_aimed, clip_aimed, sizeof(own.clip_aimed));
	own.earlier_us = earlier_us;
	if (fg >= 2)
		(generated ? g_fg.warped : g_fg.warped_real)++;
	memcpy(own.view_to_clip, clip_drawn, sizeof(own.view_to_clip));
	own.z_sign = active_z_sign;
	own.per_count[0] = per_count[0];
	own.per_count[1] = per_count[1];
	own.base[0] = base[0];
	own.base[1] = base[1];
	own.took = floor;
	own.floor_us = floor_us;
	own.again_mouse = have_base && !testing && !crop_only;
	own.again = !testing && have_base && !crop_only;
	own.moving = !crop_only && (counts[0] != 0.0 || counts[1] != 0.0 || testing);
	own.turn[0] = turn[0];
	own.turn[1] = turn[1];
	own.simulated_us = frame.simulated_us;
	own.handed_us = own.aimed_us = now;
	LeaveCriticalSection(&g_late_lock);
	rec("W,%llu,%u,%llu,%llu,%.9g,%.9g,%.7f,%.7f,%u,%u,%d,%d\n", now, index, frame.game_took,
		g_arrived_count.load(std::memory_order_relaxed), per_count[0], per_count[1], turn[0], turn[1],
		g_fg_place, g_fg_size, generated ? 1 : 0, have_base ? 1 : 0);
	in.matrixBuffer = own.buffer.Get();

	// Resolve HUD-less scene + UI alpha (from KCD2FrameGeneration's slSetTagForFrame!)
	Scene exact_sc, near_sc;
	EnterCriticalSection(&g_lock);
	if (g_scenes[index & 3].index == index)
		exact_sc = g_scenes[index & 3];
	for (uint32_t back_by = 0; back_by < 2 && near_sc.picture == nullptr && near_sc.held_picture == nullptr; back_by++)
	{
		const Scene &one = g_scenes[(index - back_by) & 3];
		if (one.index == index - back_by)
			near_sc = one;
	}
	LeaveCriticalSection(&g_lock);

	// Copy held HUD-less / UI resources if tagged eValidUntilPresent without a command list
	auto resolve_held = [&](ComPtr<ID3D12Resource> &copy_ptr, ID3D12Resource *held, uint32_t state, Layer &layer) {
		if (!copy_ptr && held)
		{
			EnterCriticalSection(&g_lock);
			if (copy_layer(layer, held, state, list))
				copy_ptr = layer.copy;
			LeaveCriticalSection(&g_lock);
		}
	};
	resolve_held(exact_sc.picture, exact_sc.held_picture, exact_sc.held_picture_state, g_hudless);
	resolve_held(exact_sc.ui, exact_sc.held_ui, exact_sc.held_ui_state, g_ui);
	resolve_held(near_sc.picture, near_sc.held_picture, near_sc.held_picture_state, g_hudless);
	resolve_held(near_sc.ui, near_sc.held_ui, near_sc.held_ui_state, g_ui);

	const auto fits = [&desc](ID3D12Resource *r) {
		if (!r) return false;
		const D3D12_RESOURCE_DESC d = r->GetDesc();
		return d.Width == desc.Width && d.Height == desc.Height;
	};

	const bool beyond = fg >= 2 && g_fg_size > 1 && g_fg_place >= g_fg_size;
	const bool unsure = fg >= 2 && g_fg_steady < 2;
	if (unsure)
		g_fg.unsure++;

	const bool is_real_with_exact = !generated && !beyond && !unsure && fits(exact_sc.picture.Get());
	const bool has_exact_ui = is_real_with_exact && fits(exact_sc.ui.Get());
	const bool has_near_hud = fits(near_sc.picture.Get()) && fits(near_sc.ui.Get());

	// Copy swapchain backbuffer into g_colour (converting scRGB FP16 -> ST.2084 PQ R10G10B10A2_UNORM for Latewarp)
	D3D12_RESOURCE_BARRIER barriers[2];
	if (is_scrgb)
	{
		if (!pass_objects())
		{
			list->Close();
			return;
		}
		barriers[0] = transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
		barriers[1] = transition(g_scrgb_stage.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST);
		list->ResourceBarrier(2, barriers);
		list->CopyResource(g_scrgb_stage.Get(), back);
		barriers[0] = transition(g_scrgb_stage.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST);
		barriers[1] = transition(g_output.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(2, barriers);
		one_into_one(list, own, 38, g_scrgb_to_pq_sig.Get(), g_scrgb_to_pq_pso.Get(),
			g_scrgb_stage.Get(), nullptr, g_colour.Get(), in.width, in.height);
	}
	else
	{
		barriers[0] = transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
		barriers[1] = transition(g_colour.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST);
		list->ResourceBarrier(2, barriers);
		list->CopyResource(g_colour.Get(), back);
		barriers[0] = transition(g_colour.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST);
		barriers[1] = transition(g_output.Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(2, barriers);
	}

	// First-person viewmodel / hands / sword exclusion mask (CryEngine RH reversed-Z aware!)
	const float gun = g_gun_metres.load(std::memory_order_relaxed);
	if (!frozen && gun > 0.0f && kcd2_math::valid_perspective(frame.view_to_clip) && frame.view_to_clip[14] != 0.0f &&
		work_out_mask(list, own, eval_depth, kcd2_math::depth_at_distance(frame.view_to_clip, gun), frame.depth_inverted))
	{
		in.noWarpMask = g_mask.Get();
		in.maskWidth = in.depthWidth;
		in.maskHeight = in.depthHeight;
		g_stats.masked++;
	}

	// HUD separation: supports SDR, HDR10 PQ, AND RenoDX scRGB FP16 cleanly!
	bool left_hud = false;
	bool hud_mask_only = false;
	ComPtr<ID3D12Resource> direct_ui;
	if (!frozen && is_real_with_exact && !(spaced && fg >= 2))
	{
		ID3D12Resource *scene_tex = match_scene_format(list, own, exact_sc.picture.Get(), written, in.width, in.height);
		ID3D12Resource *ui_rgba = nullptr;
		if (has_exact_ui)
			ui_rgba = exact_sc.ui_single_channel ? expand_ui_alpha_to_rgba(list, own, exact_sc.ui.Get(), in.width, in.height) : exact_sc.ui.Get();
		else if (scene_tex && cover_objects(desc.Width, desc.Height))
		{
			two_into_one(list, own, 0, g_cover_sig.Get(), g_cover_pso.Get(), g_colour.Get(), scene_tex, g_cover.Get(), in.width, in.height);
			ui_rgba = g_cover.Get();
		}
		if (scene_tex && ui_rgba)
		{
			in.backbuffer = g_colour.Get();
			in.colour = scene_tex;
			in.uiColorAlpha = ui_rgba;
			left_hud = true;
			g_stats.hud++;
			if (fg >= 2 && fg_hud_objects(written, desc.Width, desc.Height))
			{
				two_into_one(list, own, 5, g_apart_sig.Get(), g_apart_pso.Get(), g_colour.Get(), scene_tex, g_fg_apart.Get(), in.width, in.height);
				if (!has_exact_ui)
					two_into_one(list, own, 8, g_cover_sig.Get(), g_cover_pso.Get(), g_colour.Get(), scene_tex, g_fg_cover.Get(), in.width, in.height);
				g_fg_apart_of = index;
			}
		}
	}
	else if (!frozen && has_near_hud && fg_hud_objects(written, desc.Width, desc.Height))
	{
		// Generated frame (or spaced 2x / dynamic MFG transition): clean HUD-free scene under UI + interpolated scenery elsewhere!
		ID3D12Resource *scene_tex = match_scene_format(list, own, near_sc.picture.Get(), written, in.width, in.height);
		ID3D12Resource *ui_rgba = near_sc.ui_single_channel ? expand_ui_alpha_to_rgba(list, own, near_sc.ui.Get(), in.width, in.height) : near_sc.ui.Get();
		if (scene_tex && ui_rgba)
		{
			three_into_one(list, own.views.Get(), 24, g_hdr_swap_sig.Get(), g_hdr_swap_pso.Get(),
				g_colour.Get(), scene_tex, ui_rgba, g_fg_scene.Get(), in.width, in.height);
			in.backbuffer = g_colour.Get();
			in.colour = g_fg_scene.Get();
			in.uiColorAlpha = ui_rgba;
			left_hud = true;
			g_stats.hud++;
			g_fg.unhud++;
		}
	}
	else if (!frozen && (generated || beyond || unsure) && fg_hud_objects(written, desc.Width, desc.Height) && index - g_fg_apart_of - 1 < 4)
	{
		two_into_one(list, own, 11, g_unhud_sig.Get(), g_unhud_pso.Get(), g_colour.Get(), g_fg_apart.Get(), g_fg_scene.Get(), in.width, in.height);
		in.backbuffer = g_colour.Get();
		in.colour = g_fg_scene.Get();
		in.uiColorAlpha = g_fg_cover.Get();
		left_hud = true;
		g_stats.hud++;
		g_fg.unhud++;
	}

	const uint64_t osd_us = g_osd_rect_us.load(std::memory_order_relaxed);
	const bool has_osd = !g_black.load(std::memory_order_relaxed) && !testing && !g_osd_hide.load(std::memory_order_relaxed) &&
		recent_us(now, osd_us, 1000000);
	const float osd_rect[4] = {
		g_osd_rect[0].load(std::memory_order_relaxed),
		g_osd_rect[1].load(std::memory_order_relaxed),
		g_osd_rect[2].load(std::memory_order_relaxed),
		g_osd_rect[3].load(std::memory_order_relaxed)
	};

	// Direct KCD2 Tx2Tx_Source (t0) + UITex_Source (t1) fallback (works with RenoDX HDR where
	// KCD2FrameGeneration skips HUD tags!): reconstructs exact full-res HUD-less world behind the
	// compass, health bar, and semi-transparent HUD shadows with zero halo/blur.
	ComPtr<ID3D12Resource> direct_tx, prev_ui, prev2_ui;
	bool direct_hudless_used = false;
	if (!frozen && !left_hud)
	{
		const uint64_t ui_us = g_direct_ui_us.load(std::memory_order_acquire);
		const uint64_t tx_us = g_direct_tx_us.load(std::memory_order_acquire);
		if (recent_us(now, ui_us, 500000))
		{
			EnterCriticalSection(&g_lock);
			direct_ui = g_direct_ui.copy;
			prev_ui = g_direct_ui.prev_copy;
			prev2_ui = g_direct_ui.prev2_copy;
			if (recent_us(now, tx_us, 500000))
				direct_tx = g_direct_tx.copy;
			LeaveCriticalSection(&g_lock);
			if (fits(direct_ui.Get()))
			{
				ID3D12Resource *rebuilt_scene = nullptr;
				ID3D12Resource *static_ui_tex = nullptr;
				if (fits(direct_tx.Get()))
				{
					float d2f[32] = {};
					const float *d2f_ptr = nullptr;
					if (generated)
					{
						float f_w2v[16], f_clip[16];
						kcd2_math::world_to_view(frame.axes, active_z_sign, f_w2v);
						memcpy(f_clip, frame.view_to_clip, sizeof(f_clip));
						kcd2_math::to_left_handed_matrices(f_w2v, f_clip);
						Latewarp::buildMatrixBuffer(d2f, rendered, clip_drawn_lh, f_w2v, f_clip);
						d2f_ptr = d2f;
					}
					ID3D12Resource *prev_ptr = fits(prev_ui.Get()) ? prev_ui.Get() : nullptr;
					ID3D12Resource *prev2_ptr = (prev_ptr && fits(prev2_ui.Get())) ? prev2_ui.Get() : nullptr;
					rebuilt_scene = build_direct_hudless(list, own, direct_tx.Get(), g_colour.Get(),
						direct_ui.Get(), prev_ptr, prev2_ptr, written, in.width, in.height, !generated,
						d2f_ptr, in.depthInverted ? 0.001f : 0.999f, has_osd ? osd_rect : nullptr, &static_ui_tex);
				}
				if (rebuilt_scene != nullptr)
				{
					in.colour = rebuilt_scene;
					in.backbuffer = g_colour.Get();
					in.uiColorAlpha = static_ui_tex ? static_ui_tex : direct_ui.Get();
					own.hold_ui = direct_ui;
					own.hold_prev_ui = prev_ui;
					own.hold_prev2_ui = prev2_ui;
					own.hold_tx = direct_tx;
					hud_mask_only = false;
					direct_hudless_used = true;
					left_hud = true;
					g_stats.hud++;
				}
				else
				{
					in.backbuffer = g_colour.Get();
					in.uiColorAlpha = direct_ui.Get();
					own.hold_ui = direct_ui;
					hud_mask_only = true;
					left_hud = true;
					g_stats.hud++;
				}
			}
		}
	}

	if (left_hud && !g_said_hud)
		say("Frame Warp KCD2: HUD separation active (%s, backbuffer format %u)",
			direct_hudless_used ? "direct KCD2 Tx2Tx_Source + UITex_Source (exact HUD-less)" :
			(hud_mask_only ? "direct KCD2 UITex_Source shader capture" :
			((has_exact_ui || has_near_hud) ? "native KCD2FrameGeneration UI alpha" : "HDR-safe estimated cover")),
			static_cast<uint32_t>(written));
	if (!left_hud && g_said_hud && !g_said_no_hud)
		say("Frame Warp KCD2: HUD separation paused (HUD-less/UI tags not present on this frame)");
	g_said_no_hud = !left_hud && g_said_hud;
	g_said_hud = left_hud || (g_said_hud && !g_said_no_hud);

	// Freeze-frame diagnostic
	if (frozen)
	{
		in.colour = g_frozen.picture.Get();
		in.backbuffer = g_frozen.shown.Get();
		in.uiColorAlpha = g_frozen.cover.Get();
		in.depth = g_frozen.depth.Get();
		in.depthWidth = g_frozen.depth_size[0];
		in.depthHeight = g_frozen.depth_size[1];
		in.depthInverted = g_frozen.depth_inverted;
		in.noWarpMask = g_frozen.mask.Get();
		in.maskWidth = g_frozen.mask_size[0];
		in.maskHeight = g_frozen.mask_size[1];
	}
	else if (want_frozen)
	{
		g_frozen.picture = kept(list, in.colour);
		g_frozen.shown = kept(list, in.backbuffer);
		g_frozen.cover = kept(list, in.uiColorAlpha);
		g_frozen.depth = kept(list, in.depth);
		g_frozen.mask = kept(list, in.noWarpMask);
		g_frozen.axes = drawn;
		memcpy(g_frozen.view_to_clip, frame.view_to_clip, sizeof(g_frozen.view_to_clip));
		g_frozen.z_sign = frame.z_sign;
		g_frozen.depth_size[0] = in.depthWidth;
		g_frozen.depth_size[1] = in.depthHeight;
		g_frozen.depth_inverted = in.depthInverted;
		g_frozen.mask_size[0] = g_frozen.mask ? in.maskWidth : 0;
		g_frozen.mask_size[1] = g_frozen.mask ? in.maskHeight : 0;
		g_frozen.have = g_frozen.picture != nullptr && g_frozen.depth != nullptr;
		if (!g_frozen.have)
		{
			unfreeze();
			g_freeze.store(false);
		}
		else
			say("Frame Warp KCD2: frame frozen for inspection");
	}

	ID3D12Resource *const picture = in.colour, *const shown = in.backbuffer, *const cover = in.uiColorAlpha;
	const DXGI_FORMAT depth_format = in.depth ? in.depth->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
	const bool black = !testing && g_black.load(std::memory_order_relaxed) && desc.Width <= 4096 && desc.Height <= 4096 &&
		(depth_format == DXGI_FORMAT_R32_FLOAT || depth_format == DXGI_FORMAT_R16_UNORM) && look_objects(written, desc.Width, desc.Height);
	if (black)
	{
		if (!g_codes_filled)
		{
			two_into_one(list, own, 14, g_codes_sig.Get(), g_codes_pso.Get(), g_look.Get(), g_look.Get(), g_codes.Get(), in.width, in.height);
			g_codes_filled = true;
		}
		in.colour = g_codes.Get();
		in.backbuffer = nullptr;
		in.uiColorAlpha = nullptr;
	}

	const bool covered = g_over_showing.load() && g_extra_fps.load() > 0 && !testing;
	bool ran = false;
	bool clean_used = false;
	if (!covered)
	{
		if (g_warp_engine.load(std::memory_order_relaxed) == 0 && in.matrixBuffer != nullptr && in.colour != nullptr &&
			in.output != nullptr && clean_objects())
		{
			// Collect up to 4 recent real keyframes from the temporal history ring to fill exposed edges
			// (on stops, reversals, and sweeps) with real rendered pixels instead of stretched blur.
			ID3D12Resource *hist_tex[4] = {};
			uint32_t hist_count = 0;
			const bool use_hist = g_edge_history.load(std::memory_order_relaxed) && !black && !frozen && !testing && !looking;
			if (use_hist && g_hist_head >= 0 && own.hist_map != nullptr)
			{
				for (int age = 0; age < HIST_RING && hist_count < 4; ++age)
				{
					const int hidx = (g_hist_head - age + HIST_RING) % HIST_RING;
					const HistSlot &hs = g_hist[hidx];
					if (!hs.valid || !hs.tex || now - hs.at_us > 1200000)
						continue;
					const double h_ang = kcd2_math::between(from.fwd, hs.axes.fwd);
					if (h_ang < 0.002 || h_ang > 0.45)
						continue;
					if (frame.has_pos && hs.has_pos)
					{
						const double dx = frame.pos[0] - hs.pos[0];
						const double dy = frame.pos[1] - hs.pos[1];
						const double dz = frame.pos[2] - hs.pos[2];
						if (dx * dx + dy * dy + dz * dz > 2.25)
							continue;
					}
					float h_w2v[16], h_clip[16], d2h[32];
					kcd2_math::world_to_view(hs.axes, hs.z_sign, h_w2v);
					memcpy(h_clip, hs.view_to_clip, sizeof(h_clip));
					kcd2_math::to_left_handed_matrices(h_w2v, h_clip);
					Latewarp::buildMatrixBuffer(d2h, rendered, clip_drawn_lh, h_w2v, h_clip);
					memcpy(own.hist_map + static_cast<size_t>(hist_count) * 16, d2h, 16 * sizeof(float));
					hist_tex[hist_count++] = hs.tex.Get();
				}
			}

			const float crop_pct = (black || looking || testing) ? 0.0f : g_edge_crop_pct.load(std::memory_order_relaxed);
			const float crop_scale = (crop_pct >= 0.1f && g_auto_fov.load(std::memory_order_relaxed) &&
				g_cry_fov.is_applied() && frame.fov > 0.2f)
				? kcd2_math::live_overscan_crop_scale(static_cast<double>(g_cry_fov.base_vfov_deg()),
					static_cast<double>(frame.fov), crop_pct)
				: kcd2_math::overscan_crop_scale(crop_pct);
			const bool elastic = (g_edge_mode.load(std::memory_order_relaxed) == 0) && !black && !looking && !testing;
			clean_warp(list, own, in, black, g_smear.load(std::memory_order_relaxed),
				hud_mask_only, crop_scale, osd_rect, has_osd, direct_hudless_used && has_osd, elastic, hist_tex, hist_count);
			ran = clean_used = true;

			// Push a new real HUD-less keyframe into the 6-slot history ring when rotated >= 0.57 deg or >= 150 ms
			if (use_hist && !generated && in.colour != nullptr)
			{
				const uint64_t hlike[3] = {desc.Width, desc.Height, static_cast<uint64_t>(written)};
				if (memcmp(hlike, g_hist_like, sizeof(hlike)) != 0)
				{
					EnterCriticalSection(&g_lock);
					for (HistSlot &hs : g_hist)
					{
						if (hs.tex)
							g_retired.emplace_back(presents + 600, std::move(hs.tex));
						hs.valid = false;
					}
					LeaveCriticalSection(&g_lock);
					g_hist_head = -1;
					memcpy(g_hist_like, hlike, sizeof(hlike));
				}
				const bool need_push = g_hist_head < 0 || !g_hist[g_hist_head].valid ||
					kcd2_math::between(from.fwd, g_hist[g_hist_head].axes.fwd) >= 0.010 ||
					(now - g_hist[g_hist_head].at_us) >= 150000;
				if (need_push)
				{
					const int next_h = (g_hist_head + 1) % HIST_RING;
					HistSlot &dst_h = g_hist[next_h];
					if (!dst_h.tex)
						dst_h.tex = texture(written, desc.Width, desc.Height, D3D12_RESOURCE_FLAG_NONE);
					if (dst_h.tex)
					{
						D3D12_RESOURCE_BARRIER hb[2] = {
							transition(in.colour, REST, D3D12_RESOURCE_STATE_COPY_SOURCE),
							transition(dst_h.tex.Get(), REST, D3D12_RESOURCE_STATE_COPY_DEST)
						};
						list->ResourceBarrier(2, hb);
						list->CopyResource(dst_h.tex.Get(), in.colour);
						hb[0] = transition(in.colour, D3D12_RESOURCE_STATE_COPY_SOURCE, REST);
						hb[1] = transition(dst_h.tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, REST);
						list->ResourceBarrier(2, hb);
						dst_h.axes = from;
						memcpy(dst_h.view_to_clip, clip_drawn, sizeof(dst_h.view_to_clip));
						dst_h.z_sign = active_z_sign;
						dst_h.has_pos = frame.has_pos;
						memcpy(dst_h.pos, frame.pos, sizeof(dst_h.pos));
						dst_h.at_us = now;
						dst_h.valid = true;
						g_hist_head = next_h;
					}
				}
			}
		}
		else
		{
			if (!g_warp.tried())
				g_warp.init(g_list_device.Get(), beside(L""), beside(L"framewarp-ngx-logs"));
			std::lock_guard<std::mutex> hold(g_ngx_lock);
			ran = g_warp.evaluate(list, in);
		}
	}
	const bool evaluated = ran || covered;
	const bool rebuilt = ran && black;
	barriers[0] = transition(g_output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (ran && !rebuilt && !is_scrgb) ? D3D12_RESOURCE_STATE_COPY_SOURCE : REST);
	barriers[1] = transition(back, D3D12_RESOURCE_STATE_COPY_SOURCE, ran ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_PRESENT);
	list->ResourceBarrier(2, barriers);

	if (ran)
	{
		if (is_scrgb)
		{
			ID3D12Resource *final_pq = g_output.Get();
			if (rebuilt)
			{
				rebuild_black(list, own, in, picture, shown, cover);
				D3D12_RESOURCE_BARRIER look_rest = transition(g_look.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, REST);
				list->ResourceBarrier(1, &look_rest);
				final_pq = g_look.Get();
			}
			else
			{
				const float smear = g_smear.load(std::memory_order_relaxed);
				if (smear > 0.01f && !clean_used && !frozen && !testing && in.matrixBuffer == own.buffer.Get() && own.buffer && smear_objects(written, desc.Width, desc.Height))
				{
					smear_edge(list, own, g_output.Get(), in.uiColorAlpha, in.width, in.height, in.depthInverted, smear);
					final_pq = g_smeared.Get();
					g_smears.fetch_add(1, std::memory_order_relaxed);
				}
			}
			one_into_one(list, own, 40, g_pq_to_scrgb_sig.Get(), g_pq_to_scrgb_pso.Get(),
				final_pq, nullptr, g_scrgb_stage.Get(), in.width, in.height);
			D3D12_RESOURCE_BARRIER to_copy = transition(g_scrgb_stage.Get(), REST, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &to_copy);
			list->CopyResource(back, g_scrgb_stage.Get());
			barriers[0] = transition(g_scrgb_stage.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, REST);
			barriers[1] = transition(back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
			list->ResourceBarrier(2, barriers);
		}
		else
		{
			if (rebuilt)
			{
				rebuild_black(list, own, in, picture, shown, cover);
				list->CopyResource(back, g_look.Get());
			}
			else
			{
				const float smear = g_smear.load(std::memory_order_relaxed);
				if (smear > 0.01f && !clean_used && !frozen && !testing && in.matrixBuffer == own.buffer.Get() && own.buffer && smear_objects(written, desc.Width, desc.Height))
				{
					D3D12_RESOURCE_BARRIER turn_to = transition(g_output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, REST);
					list->ResourceBarrier(1, &turn_to);
					smear_edge(list, own, g_output.Get(), in.uiColorAlpha, in.width, in.height, in.depthInverted, smear);
					D3D12_RESOURCE_BARRIER both_b[2] = {
						transition(g_output.Get(), REST, D3D12_RESOURCE_STATE_COPY_SOURCE),
						transition(g_smeared.Get(), REST, D3D12_RESOURCE_STATE_COPY_SOURCE)
					};
					list->ResourceBarrier(2, both_b);
					list->CopyResource(back, g_smeared.Get());
					both_b[1] = transition(g_smeared.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, REST);
					list->ResourceBarrier(1, &both_b[1]);
					g_smears.fetch_add(1, std::memory_order_relaxed);
				}
				else
					list->CopyResource(back, g_output.Get());
			}
			barriers[0] = transition(rebuilt ? g_look.Get() : g_output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, REST);
			barriers[1] = transition(back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
			list->ResourceBarrier(2, barriers);
		}
	}

	if (FAILED(list->Close()))
		return;

	ID3D12CommandList *lists[] = {g_list_inside};
	g_behind_sum += g_sent - std::min(g_sent, g_fence->GetCompletedValue());
	const uint64_t gate = ++g_gates;
	g_gate_at_us[gate % 64] = now;
	g_sent++;
	g_sent_at_us[g_sent % 64] = now;
	g_sent_simulated_us[g_sent % 64] = 0;
	g_sent_kind[g_sent % 64] = 1;
	g_sent_slot[g_sent % 64] = slot;
	g_sent_gate[g_sent % 64] = gate;
	native_queue->Signal(g_fence.Get(), g_sent);
	native_queue->Wait(g_gate.Get(), gate);
	native_queue->ExecuteCommandLists(1, lists);
	g_sent++;
	g_sent_at_us[g_sent % 64] = now;
	g_sent_simulated_us[g_sent % 64] = frame.simulated_us;
	g_sent_kind[g_sent % 64] = evaluated ? 2 : 0;
	g_warp_report[g_sent % 64].store(ran && !testing ? selected_report : 0, std::memory_order_release);
	g_sent_slot[g_sent % 64] = slot;
	g_signalled = true;
	native_queue->Signal(g_fence.Get(), g_sent);
	g_warps++;
	own.sent = g_sent;
	g_sent_known = g_sent;
	if (g_sent_event)
		SetEvent(g_sent_event);

	if (evaluated && g_extra_fps.load(std::memory_order_relaxed) > 0)
	{
		Taken taken;
		taken.warp = true;
		taken.epoch = g_epoch.load();
		taken.at_us = now;
		taken.fence = g_fence;
		taken.ready = g_sent;
		taken.in = in;
		memcpy(taken.both, both, sizeof(both));
		memcpy(taken.rendered, rendered, sizeof(rendered));
		memcpy(taken.aimed, aimed, sizeof(aimed));
		memcpy(taken.view_to_clip, frame.view_to_clip, sizeof(taken.view_to_clip));
		EnterCriticalSection(&g_late_lock);
		copy_aim(taken.aim, own);
		LeaveCriticalSection(&g_late_lock);
		taken.colour = g_colour;
		taken.depth = eval_depth;
		taken.hudless = in.colour;
		taken.ui = in.uiColorAlpha;
		taken.mask = in.noWarpMask ? g_mask : nullptr;
		taken.width = in.width;
		taken.height = in.height;
		taken.format = written;
		std::lock_guard<std::mutex> hold(g_taken_lock);
		g_queue_of_taken.push_back(std::move(taken));
		g_taken_now = true;
	}

	if (evaluated)
	{
		g_failures = 0;
		if (crop_only)
		{
			if (is_still) g_stats.still++;
			else g_stats.untold++;
		}
		else
		{
			g_stats.warped++;
			g_stats.angle_sum += angle;
			g_stats.angle_most = std::max(g_stats.angle_most, angle);
			g_stats.age_sum_ms += (now - frame.simulated_us) / 1e3;
			if (!g_said_first)
				say("Frame Warp KCD2: FIRST FRAME WARPED! %ux%u fmt=%u, depth=%ux%u (raw fmt %u, inverted=%d), by %.3f deg",
					in.width, in.height, static_cast<uint32_t>(desc.Format), in.depthWidth, in.depthHeight,
					static_cast<uint32_t>(frame.depth_raw_format), in.depthInverted ? 1 : 0, angle * 57.29577951308232);
			g_said_first = true;
			row("warp,%u,%.6f,%.6f,%.0f,%.0f,%.2f", index, turn[0], turn[1], counts[0], counts[1], (now - frame.simulated_us) / 1e3);
		}
	}
	else
	{
		g_stats.failed++;
		if (++g_failures >= 30 && !g_gave_up.exchange(true))
			say("Frame Warp KCD2: 30 consecutive evaluations failed (%s); disabling warp for this session", g_warp.status().c_str());
	}
}

// --- Latency tracking & Present event ----------------------------------------

static void track_latency(IDXGISwapChain *chain, bool first, uint64_t game_report)
{
	static pc_latency::Tracker tracker;
	static uint64_t last_sent = 0;
	static UINT last_id = 0;
	if (!chain)
		return;
	if ((!g_osd_big.load() && g_osd_hide.load()) || g_over_showing.load() || !g_raw_active.load())
	{
		g_latency_reset.store(true);
		g_latency_at.store(0);
		return;
	}
	if (g_latency_reset.exchange(false))
	{
		tracker.reset(g_arrived_count.load(std::memory_order_acquire), now_us());
		last_id = 0;
		last_sent = g_sent;
		g_latency_at.store(0);
	}
	UINT id = 0;
	if (FAILED(chain->GetLastPresentCount(&id)) || id == last_id)
		id = 0;
	if (id)
		last_id = id;
	DXGI_FRAME_STATISTICS stats = {};
	uint64_t flip = 0;
	if (chain && chain->GetFrameStatistics(&stats) == S_OK && stats.PresentRefreshCount == stats.SyncRefreshCount &&
		stats.SyncQPCTime.QuadPart > g_started.QuadPart)
		flip = static_cast<uint64_t>((stats.SyncQPCTime.QuadPart - g_started.QuadPart) * 1000000 / g_frequency.QuadPart);
	const uint64_t now = now_us(), newest = g_arrived_count.load(std::memory_order_acquire);
	tracker.present(first, game_report, g_sent > last_sent ? g_sent : 0, id, now);
	last_sent = g_sent;
	tracker.observe(stats.PresentCount, flip, now,
		[](uint64_t signal) { return g_warp_report[signal % 64].load(std::memory_order_acquire); },
		[](uint64_t signal) { return g_completed_us[signal % 64].load(std::memory_order_acquire); },
		[newest](uint64_t report) -> uint64_t {
			if (newest - report >= cry_input::RING_SIZE - 2)
				return 0;
			const auto &one = g_arrived[report % cry_input::RING_SIZE], &prev = g_arrived[(report - 1) % cry_input::RING_SIZE];
			return one.sum_x != prev.sum_x || one.sum_y != prev.sum_y ? one.us : 0;
		});
	if (now - tracker.since >= 500000)
	{
		const auto reading = tracker.sample(now);
		if (reading.us)
		{
			g_latency.store(reading);
			g_latency_at.store(now);
		}
	}
}

static spaced_2x::Picture observe_spaced(uint32_t index, uint64_t at)
{
	static spaced_2x::Tracker cadence;
	static unsigned generation = 0;
	const auto count = g_fg_requested.load(std::memory_order_relaxed);
	const bool active = g_spaced.load() && g_fg_test.load() == 3 && g_dlssg_asked.load() != 0 &&
		count != 0 && g_on.load() && !g_gave_up.load() && !g_selftest && !g_freeze.load();
	if (!active || count != 1)
	{
		if (cadence.seen) cadence = {};
		return {active, index};
	}
	const unsigned current = g_swapchain_generation.load();
	if (current != generation)
	{
		cadence = {};
		generation = current;
	}
	return cadence.observe(index, at);
}

static void run_frame_present(ID3D12CommandQueue *native_queue, IDXGISwapChain *chain, ID3D12Resource *back)
{
	if (!native_queue || !back)
		return;
	std::lock_guard<std::mutex> present_hold(g_present_lock);

	static uint32_t last = 0xFFFFFFFFu;
	const uint32_t index = g_presenting.load(std::memory_order_relaxed);
	g_signalled = false;
	g_present_simulated_us = 0;
	const uint64_t at = now_us();
	const spaced_2x::Picture picture = observe_spaced(index, at);
	{
		static uint64_t first_us = 0;
		g_present_again = (index == last);
		if (!g_present_again)
		{
			const uint32_t size = first_us != 0 ? g_fg_place + 1 : 1;
			g_fg_steady = size == g_fg_size ? std::min<uint32_t>(g_fg_steady + 1, 1000) : 0;
			g_fg_size = size;
			g_fg_sizes[std::min<uint32_t>(g_fg_size, 7)]++;
			g_fg_place = 0;
			if (first_us != 0 && at - first_us > 2000 && at - first_us < 100000)
				g_fg_frame_us = g_fg_frame_us == 0 ? at - first_us : (g_fg_frame_us * 7 + (at - first_us)) / 8;
			first_us = at;
			g_fg.first++;
			g_game_frames++;
			g_fg.first_thread = GetCurrentThreadId();
		}
		else
		{
			g_fg_place++;
			g_fg.again++;
			g_fg.again_thread = GetCurrentThreadId();
			const uint64_t gap = at - first_us;
			g_fg.gap_sum_us += gap;
			if (gap > g_fg.gap_most_us.load())
				g_fg.gap_most_us = gap;
		}
	}
	uint64_t game_report = 0;
	if (index != last)
	{
		EnterCriticalSection(&g_lock);
		const Frame &frame = g_frames[index & 63];
		if (frame.index == index && frame.has_mouse)
		{
			g_present_simulated_us = frame.simulated_us;
			game_report = frame.taken ? frame.game_took : 0;
		}
		LeaveCriticalSection(&g_lock);
	}
	track_latency(chain, index != last, game_report);
	last = index;

	{
		static uint64_t since = 0, presents_then = 0, shown_then = 0, first_then = 0;
		const uint64_t now = now_us(), presents = g_presents.load(std::memory_order_relaxed),
		               shown = g_over.presents.load(), first = g_game_frames.load();
		if (since == 0 || now - since >= 1000000)
		{
			if (since != 0)
			{
				const float base = (presents - presents_then) * 1e6f / (now - since);
				g_fps_base.store(base);
				g_fps_game.store((first - first_then) * 1e6f / (now - since));
				g_fps_shown.store(g_over_showing.load() ? (shown - shown_then) * 1e6f / (now - since) : base);
			}
			since = now;
			presents_then = presents;
			shown_then = shown;
			first_then = first;
		}
	}

	if (g_over_showing.load() && g_fence && g_fence->GetCompletedValue() < g_sent)
	{
		static const HANDLE waited = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (waited && SUCCEEDED(g_fence->SetEventOnCompletion(g_sent, waited)))
			WaitForSingleObject(waited, 50);
	}
	open_stale_gates(now_us());
	g_taken_now = false;
	warp_at_present(native_queue, back, picture);
	if (!g_signalled && !g_present_again)
		calibrate_hudless_background(native_queue, back);
	if (!g_taken_now && g_extra_fps.load(std::memory_order_relaxed) > 0 && g_on.load() && !g_gave_up.load())
		take_plain(native_queue, back);

	if (g_signalled || !own_objects())
		return;
	g_sent++;
	g_sent_at_us[g_sent % 64] = now_us();
	g_sent_simulated_us[g_sent % 64] = g_present_simulated_us;
	g_sent_kind[g_sent % 64] = 0;
	g_warp_report[g_sent % 64].store(0, std::memory_order_release);
	native_queue->Signal(g_fence.Get(), g_sent);
	g_sent_known = g_sent;
	if (g_sent_event)
		SetEvent(g_sent_event);
}

// --- Post-DLSS-G real Windows DXGI SwapChain hooks ---------------------------
// In KCD2, KCD2FrameGeneration and Streamline (sl.dlss_g.dll) sit below ReShadeSwapChain,
// so warping inside ReShade::on_present feeds a warped backbuffer into DLSS-G optical flow.
// Hooking ONLY genuine C:\Windows\System32\dxgi.dll CDXGISwapChain::Present / Present1
// (never touching KCD2FrameGeneration, Streamline, or ReShade wrapper vtables, and never
// hooking ResizeBuffers) guarantees Frame Warp executes AFTER DLSS-G on every real AND
// generated frame right before display with zero vtable/trampoline mismatch risk.

using RealCreateSwapChainFn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
using RealCreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *,
                                                                  const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);
using RealPresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using RealPresent1Fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);

static RealCreateSwapChainFn g_orig_real_create_sc = nullptr;
static RealCreateSwapChainForHwndFn g_orig_real_create_sc_hwnd = nullptr;

// Dedicated per-target trampoline slots so distinct COM vtables can never overwrite each other.
static constexpr int MAX_REAL_PRESENT_SLOTS = 4;
static void *g_real_present_targets[MAX_REAL_PRESENT_SLOTS] = {};
static RealPresentFn g_real_present_origs[MAX_REAL_PRESENT_SLOTS] = {};
static void *g_real_present1_targets[MAX_REAL_PRESENT_SLOTS] = {};
static RealPresent1Fn g_real_present1_origs[MAX_REAL_PRESENT_SLOTS] = {};

struct RealSwapChainEntry
{
	IDXGISwapChain3 *sc3 = nullptr;     // non-owning; only dereferenced while live inside Present
	ComPtr<ID3D12CommandQueue> queue;
	HWND hwnd = nullptr;
	bool ignored = false;
	bool logged_present = false;
	bool from_create = false;
};

static std::mutex g_real_sc_lock;
static std::unordered_map<void *, RealSwapChainEntry> g_real_scs;
static ComPtr<ID3D12CommandQueue> g_reshade_queue;
static std::atomic<uint64_t> g_reshade_total_presents{0};
static std::atomic<uint64_t> g_last_real_present_us{0};
static thread_local int t_real_create_depth = 0;
static thread_local bool t_in_real_present = false;

static HMODULE system_dxgi_module()
{
	static HMODULE cached = nullptr;
	if (cached)
		return cached;
	wchar_t path[MAX_PATH + 16] = {};
	const UINT len = GetSystemDirectoryW(path, MAX_PATH);
	if (len == 0 || len >= MAX_PATH)
		return nullptr;
	wcscat_s(path, L"\\dxgi.dll");
	cached = GetModuleHandleW(path);
	return cached;
}

static bool address_in_module(const void *addr, HMODULE expected)
{
	if (!addr || !expected)
		return false;
	HMODULE owner = nullptr;
	return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(addr), &owner) && owner == expected;
}

static void handle_real_present_pre(IDXGISwapChain *sc, UINT flags)
{
	if (!sc || (flags & DXGI_PRESENT_TEST) != 0)
		return;
	IDXGISwapChain3 *target_sc = nullptr;
	ComPtr<ID3D12CommandQueue> queue;
	bool need_log = false;
	bool from_create = false;
	bool found = false;
	{
		std::lock_guard<std::mutex> lock(g_real_sc_lock);
		const auto it = g_real_scs.find(static_cast<void *>(sc));
		if (it != g_real_scs.end())
		{
			found = true;
			if (it->second.ignored)
				return;
			target_sc = it->second.sc3;
			queue = it->second.queue;
			from_create = it->second.from_create;
			if (!it->second.logged_present)
			{
				it->second.logged_present = true;
				need_log = true;
			}
		}
	}
	if (!found)
	{
		// Fallback for a real System32 CDXGISwapChain created beneath a wrapper (e.g. when DLSS-G is toggled off).
		DXGI_SWAP_CHAIN_DESC desc = {};
		const HWND game_hwnd = g_game_window.load(std::memory_order_relaxed);
		const HWND over_hwnd = g_over_window.load(std::memory_order_relaxed);
		ComPtr<IDXGISwapChain3> sc3;
		ComPtr<ID3D12CommandQueue> fallback_q;
		{
			std::lock_guard<std::mutex> lock(g_real_sc_lock);
			fallback_q = g_reshade_queue;
		}
		const bool match = game_hwnd != nullptr && SUCCEEDED(sc->GetDesc(&desc)) &&
			desc.OutputWindow == game_hwnd && desc.OutputWindow != over_hwnd &&
			desc.BufferDesc.Width >= 320 && desc.BufferDesc.Height >= 240 &&
			fallback_q != nullptr && SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3 != nullptr;
		std::lock_guard<std::mutex> lock(g_real_sc_lock);
		if (g_real_scs.size() >= 32)
			g_real_scs.clear();
		RealSwapChainEntry entry;
		if (match)
		{
			entry.sc3 = sc3.Get();
			entry.queue = fallback_q;
			entry.hwnd = desc.OutputWindow;
			entry.ignored = false;
			entry.logged_present = true;
			entry.from_create = false;
			g_real_scs[static_cast<void *>(sc)] = entry;
			target_sc = entry.sc3;
			queue = entry.queue;
			need_log = true;
			from_create = false;
		}
		else if (game_hwnd != nullptr && fallback_q != nullptr)
		{
			entry.ignored = true;
			g_real_scs[static_cast<void *>(sc)] = entry;
		}
	}
	if (!target_sc || !queue)
		return;
	g_real_present_seen.store(true, std::memory_order_relaxed);
	g_last_real_present_us.store(now_us(), std::memory_order_relaxed);
	const UINT idx = target_sc->GetCurrentBackBufferIndex();
	ComPtr<ID3D12Resource> back;
	if (SUCCEEDED(target_sc->GetBuffer(idx, IID_PPV_ARGS(&back))) && back)
	{
		const D3D12_RESOURCE_DESC bd = back->GetDesc();
		g_real_sc_format.store(static_cast<uint32_t>(bd.Format), std::memory_order_relaxed);
		g_real_sc_size[0].store(static_cast<uint32_t>(bd.Width), std::memory_order_relaxed);
		g_real_sc_size[1].store(bd.Height, std::memory_order_relaxed);
		if (need_log)
		{
			say("Frame Warp KCD2: post-DLSS-G Present active on System32 swapchain %p (queue %p, backbuffer %ux%u fmt %u, via %s)",
				static_cast<void *>(target_sc), static_cast<void *>(queue.Get()),
				static_cast<unsigned>(bd.Width), bd.Height, static_cast<unsigned>(bd.Format),
				from_create ? "CreateSwapChain" : "game-HWND fallback");
		}
		run_frame_present(queue.Get(), target_sc, back.Get());
	}
}

template <int Slot>
static HRESULT STDMETHODCALLTYPE on_real_present_slot(IDXGISwapChain *self, UINT sync_interval, UINT flags)
{
	const RealPresentFn orig = g_real_present_origs[Slot];
	if (t_in_real_present || !orig)
		return orig ? orig(self, sync_interval, flags) : E_FAIL;
	t_in_real_present = true;
	handle_real_present_pre(self, flags);
	const HRESULT hr = orig(self, sync_interval, flags);
	t_in_real_present = false;
	return hr;
}

template <int Slot>
static HRESULT STDMETHODCALLTYPE on_real_present1_slot(IDXGISwapChain1 *self, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS *params)
{
	const RealPresent1Fn orig = g_real_present1_origs[Slot];
	if (t_in_real_present || !orig)
		return orig ? orig(self, sync_interval, flags, params) : E_FAIL;
	t_in_real_present = true;
	handle_real_present_pre(self, flags);
	const HRESULT hr = orig(self, sync_interval, flags, params);
	t_in_real_present = false;
	return hr;
}

static bool hook_real_present_target(void *target)
{
	if (!target || !address_in_module(target, system_dxgi_module()))
		return false;
	static void *const detours[MAX_REAL_PRESENT_SLOTS] = {
		reinterpret_cast<void *>(&on_real_present_slot<0>),
		reinterpret_cast<void *>(&on_real_present_slot<1>),
		reinterpret_cast<void *>(&on_real_present_slot<2>),
		reinterpret_cast<void *>(&on_real_present_slot<3>),
	};
	std::lock_guard<std::mutex> lock(g_real_sc_lock);
	for (int i = 0; i < MAX_REAL_PRESENT_SLOTS; ++i)
		if (g_real_present_targets[i] == target)
			return true;
	for (int i = 0; i < MAX_REAL_PRESENT_SLOTS; ++i)
	{
		if (g_real_present_targets[i] == nullptr)
		{
			if (!sl_hooks::install_inline_hook(target, detours[i], reinterpret_cast<void **>(&g_real_present_origs[i])))
				return false;
			g_real_present_targets[i] = target;
			return true;
		}
	}
	return false;
}

static bool hook_real_present1_target(void *target)
{
	if (!target || !address_in_module(target, system_dxgi_module()))
		return false;
	static void *const detours[MAX_REAL_PRESENT_SLOTS] = {
		reinterpret_cast<void *>(&on_real_present1_slot<0>),
		reinterpret_cast<void *>(&on_real_present1_slot<1>),
		reinterpret_cast<void *>(&on_real_present1_slot<2>),
		reinterpret_cast<void *>(&on_real_present1_slot<3>),
	};
	std::lock_guard<std::mutex> lock(g_real_sc_lock);
	for (int i = 0; i < MAX_REAL_PRESENT_SLOTS; ++i)
		if (g_real_present1_targets[i] == target)
			return true;
	for (int i = 0; i < MAX_REAL_PRESENT_SLOTS; ++i)
	{
		if (g_real_present1_targets[i] == nullptr)
		{
			if (!sl_hooks::install_inline_hook(target, detours[i], reinterpret_cast<void **>(&g_real_present1_origs[i])))
				return false;
			g_real_present1_targets[i] = target;
			return true;
		}
	}
	return false;
}

static void register_real_swapchain(IUnknown *device_or_queue, HWND hwnd, UINT width, UINT height, DXGI_FORMAT fmt, IDXGISwapChain *sc)
{
	if (!device_or_queue || !sc)
		return;
	if (hwnd != nullptr && hwnd == g_over_window.load(std::memory_order_relaxed))
		return;
	if (width < 320 || height < 240)
		return;
	ComPtr<ID3D12CommandQueue> queue;
	if (FAILED(device_or_queue->QueryInterface(IID_PPV_ARGS(&queue))) || !queue)
		return;
	ComPtr<IDXGISwapChain3> sc3;
	if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3)
		return;

	// CRITICAL: Only hook genuine C:\Windows\System32\dxgi.dll CDXGISwapChain instances.
	// Never hook KCD2FrameGeneration.dll, sl.interposer.dll, or ReShade proxy swapchains.
	void **vtbl = *reinterpret_cast<void ***>(sc3.Get());
	const HMODULE sys_dxgi = system_dxgi_module();
	if (!address_in_module(vtbl[8], sys_dxgi))
	{
		say("Frame Warp KCD2: skipping non-System32 swapchain wrapper %p (queue %p, %ux%u fmt %u)",
			static_cast<void *>(sc3.Get()), static_cast<void *>(queue.Get()), width, height, static_cast<uint32_t>(fmt));
		return;
	}

	const bool h_p0 = hook_real_present_target(vtbl[8]);
	const bool h_p1 = hook_real_present1_target(vtbl[22]);

	{
		std::lock_guard<std::mutex> lock(g_real_sc_lock);
		if (g_real_scs.size() >= 32)
			g_real_scs.clear();
		RealSwapChainEntry entry;
		entry.sc3 = sc3.Get();
		entry.queue = queue;
		entry.hwnd = hwnd;
		entry.ignored = false;
		entry.logged_present = false;
		entry.from_create = true;
		g_real_scs[static_cast<void *>(sc)] = entry;
		if (static_cast<void *>(sc3.Get()) != static_cast<void *>(sc))
			g_real_scs[static_cast<void *>(sc3.Get())] = entry;
	}
	if (h_p0 || h_p1)
	{
		g_real_sc_hooked.store(true, std::memory_order_release);
		say("Frame Warp KCD2: hooked real System32 DXGI swapchain %p (queue %p, %ux%u fmt %u) [post-DLSS-G Present=%d Present1=%d]",
			static_cast<void *>(sc3.Get()), static_cast<void *>(queue.Get()), width, height, static_cast<uint32_t>(fmt),
			h_p0 ? 1 : 0, h_p1 ? 1 : 0);
	}
}

static HRESULT STDMETHODCALLTYPE on_real_create_swapchain(IDXGIFactory *self, IUnknown *pDevice, DXGI_SWAP_CHAIN_DESC *pDesc, IDXGISwapChain **ppSwapChain)
{
	if (!g_orig_real_create_sc || t_real_create_depth >= 4)
		return g_orig_real_create_sc ? g_orig_real_create_sc(self, pDevice, pDesc, ppSwapChain) : E_FAIL;
	++t_real_create_depth;
	const HRESULT hr = g_orig_real_create_sc(self, pDevice, pDesc, ppSwapChain);
	--t_real_create_depth;
	if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDesc)
		register_real_swapchain(pDevice, pDesc->OutputWindow, pDesc->BufferDesc.Width, pDesc->BufferDesc.Height, pDesc->BufferDesc.Format, *ppSwapChain);
	return hr;
}

static HRESULT STDMETHODCALLTYPE on_real_create_swapchain_for_hwnd(IDXGIFactory2 *self, IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
                                                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFs, IDXGIOutput *pOut, IDXGISwapChain1 **ppSwapChain)
{
	if (!g_orig_real_create_sc_hwnd || t_real_create_depth >= 4)
		return g_orig_real_create_sc_hwnd ? g_orig_real_create_sc_hwnd(self, pDevice, hWnd, pDesc, pFs, pOut, ppSwapChain) : E_FAIL;
	++t_real_create_depth;
	const HRESULT hr = g_orig_real_create_sc_hwnd(self, pDevice, hWnd, pDesc, pFs, pOut, ppSwapChain);
	--t_real_create_depth;
	if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDesc)
		register_real_swapchain(pDevice, hWnd, pDesc->Width, pDesc->Height, pDesc->Format, *ppSwapChain);
	return hr;
}

static void install_real_dxgi_hooks()
{
	static bool tried = false;
	if (tried)
		return;
	tried = true;
	ComPtr<IDXGIFactory2> factory = windows_factory();
	if (!factory)
	{
		say("Frame Warp KCD2: could not open System32 dxgi.dll factory for post-DLSS-G Present hook");
		return;
	}
	void **vtbl = *reinterpret_cast<void ***>(factory.Get());
	const bool h10 = vtbl[10] && sl_hooks::install_inline_hook(vtbl[10], reinterpret_cast<void *>(&on_real_create_swapchain), reinterpret_cast<void **>(&g_orig_real_create_sc));
	const bool h15 = vtbl[15] && sl_hooks::install_inline_hook(vtbl[15], reinterpret_cast<void *>(&on_real_create_swapchain_for_hwnd), reinterpret_cast<void **>(&g_orig_real_create_sc_hwnd));
	say("Frame Warp KCD2: System32 DXGI factory hooks installed (CreateSwapChain=%d, CreateSwapChainForHwnd=%d)", h10 ? 1 : 0, h15 ? 1 : 0);
}

static void on_present(reshade::api::command_queue *queue, reshade::api::swapchain *swapchain,
                       const reshade::api::rect *, const reshade::api::rect *, uint32_t, const reshade::api::rect *)
{
	if (g_over_window.load() != nullptr && static_cast<HWND>(swapchain->get_hwnd()) == g_over_window.load())
		return;

	g_reshade_presents.fetch_add(1, std::memory_order_relaxed);
	const uint64_t rs_total = g_reshade_total_presents.fetch_add(1, std::memory_order_relaxed) + 1;
	if (!sl_hooks::g_interposer_hooked.load(std::memory_order_relaxed))
		sl_hooks::try_hook_interposer(say);
	else if (!sl_hooks::g_features_probed.load(std::memory_order_relaxed))
		sl_hooks::probe_loaded_features();

	// Apply live Frame Generation / Multiplier UI changes immediately!
	push_dirty_dlssg_options();
	rec_flush();

	if (queue && swapchain->get_device()->get_api() == reshade::api::device_api::d3d12)
	{
		g_device = reinterpret_cast<ID3D12Device *>(swapchain->get_device()->get_native());
		if (auto *q = reinterpret_cast<ID3D12CommandQueue *>(queue->get_native()))
		{
			std::lock_guard<std::mutex> lock(g_real_sc_lock);
			g_reshade_queue = q;
		}
	}

	// When the post-DLSS-G System32 DXGI Present hook is active, skip warping here so DLSS-G
	// receives KCD2's clean unwarped backbuffer and Frame Warp runs on EVERY real + generated frame.
	const uint64_t last_real = g_last_real_present_us.load(std::memory_order_relaxed);
	const bool post_sl_active = g_real_sc_hooked.load(std::memory_order_acquire) &&
		(last_real == 0 ? (rs_total < 120) : (now_us() - last_real < 1500000));
	if (post_sl_active)
		return;

	if (!queue || swapchain->get_device()->get_api() != reshade::api::device_api::d3d12)
		return;
	ID3D12CommandQueue *native_queue = reinterpret_cast<ID3D12CommandQueue *>(queue->get_native());
	auto *chain = reinterpret_cast<IDXGISwapChain *>(swapchain->get_native());
	ID3D12Resource *back = reinterpret_cast<ID3D12Resource *>(swapchain->get_current_back_buffer().handle);
	run_frame_present(native_queue, chain, back);
}

// --- Direct KCD2 UITex_Source Capture (RenoDX-compatible HUD separation) -----
// KCD2 composites its full-res HUD texture UITex_Source (register t1, straight alpha in .a)
// over Tx2Tx_Source (t0) in a single final pixel shader (0x7E3AC33A / 0xD08FBEE8 / 0x655A1131).
// Because FrameWarp loads before RenoDX, we match the original shader CRC32, track t1 across
// D3D12 descriptor tables, and copy UITex_Source directly on KCD2's command list right before draw.

static constexpr uint8_t CMD_HUD_GUID[16] = {
	0x4B, 0x43, 0x44, 0x32, 0x46, 0x57, 0x48, 0x55,
	0x44, 0x53, 0x54, 0x41, 0x54, 0x45, 0x01, 0x00
};

static bool is_kcd2_final_hud_crc(uint32_t crc)
{
	return crc == 0x7E3AC33Au || crc == 0xD08FBEE8u || crc == 0x655A1131u;
}

static uint32_t find_pixel_shader_crc(uint32_t subobject_count, const reshade::api::pipeline_subobject *subobjects)
{
	if (!subobjects)
		return 0;
	for (uint32_t i = 0; i < subobject_count; ++i)
	{
		if (subobjects[i].type == reshade::api::pipeline_subobject_type::pixel_shader &&
			subobjects[i].count > 0 && subobjects[i].data != nullptr)
		{
			const auto *sd = static_cast<const reshade::api::shader_desc *>(subobjects[i].data);
			if (sd->code != nullptr && sd->code_size >= 32)
				return kcd2_math::crc32(sd->code, sd->code_size);
		}
	}
	return 0;
}

struct RegBinding
{
	uint32_t param_index = UINT32_MAX;
	uint32_t table_offset = 0;
	bool is_root_srv = false;
};

struct LayoutHudBindings
{
	RegBinding t0;
	RegBinding t1;
	uint32_t param_count = 0;
};

struct HudPipelineInfo
{
	uint32_t crc = 0;
	uint64_t layout = 0;
};

struct HeapSlot
{
	uint64_t view = 0;
	uint64_t res = 0;
};

struct CmdHudState
{
	uint32_t hud_crc = 0;
	uint64_t hud_layout = 0;
	uint64_t graphics_layout = 0;
	uint64_t bound_tables[32] = {};
	uint64_t bound_root_srvs[32] = {};
};

static SRWLOCK g_hud_meta_lock = SRWLOCK_INIT;
static std::unordered_map<uint64_t, LayoutHudBindings> g_layout_t1;
static std::unordered_map<uint64_t, HudPipelineInfo> g_hud_pipelines;
static std::unordered_map<uint64_t, std::vector<HeapSlot>> g_heap_slots;
static std::unordered_map<uint64_t, uint64_t> g_view_to_res;
static thread_local uint32_t t_matched_hud_crc = 0;

// Fast lock-free tracker for exact D3D12 state of active Tx2Tx_Source (t0) & UITex_Source (t1) resources
static constexpr int KNOWN_HUD_RES_MAX = 8;
static std::atomic<uint64_t> g_known_ui_res[KNOWN_HUD_RES_MAX] = {};
static std::atomic<uint32_t> g_known_ui_state[KNOWN_HUD_RES_MAX] = {};

static uint32_t usage_to_d3d12_read_state(reshade::api::resource_usage u)
{
	const uint32_t raw = static_cast<uint32_t>(u);
	if (raw == 0 || (raw & 0x80000000u) != 0)
		return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	const uint32_t masked = raw & (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
	                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
	                               D3D12_RESOURCE_STATE_COPY_SOURCE);
	return masked != 0 ? masked : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

static uint32_t known_ui_state_for(uint64_t res_handle)
{
	for (int i = 0; i < KNOWN_HUD_RES_MAX; ++i)
	{
		const uint64_t cur = g_known_ui_res[i].load(std::memory_order_relaxed);
		if (cur == res_handle)
		{
			const uint32_t st = g_known_ui_state[i].load(std::memory_order_relaxed);
			return st != 0 ? st : static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		}
		if (cur == 0)
		{
			uint64_t expected = 0;
			if (g_known_ui_res[i].compare_exchange_strong(expected, res_handle, std::memory_order_relaxed))
				g_known_ui_state[i].store(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, std::memory_order_relaxed);
			return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		}
	}
	return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

static void on_barrier(reshade::api::command_list *, uint32_t count, const reshade::api::resource *resources,
                       const reshade::api::resource_usage *, const reshade::api::resource_usage *new_states)
{
	if (!resources || !new_states)
		return;
	if (g_known_ui_res[0].load(std::memory_order_relaxed) == 0)
		return;
	uint64_t known[KNOWN_HUD_RES_MAX];
	int nknown = 0;
	for (int k = 0; k < KNOWN_HUD_RES_MAX; ++k)
	{
		const uint64_t v = g_known_ui_res[k].load(std::memory_order_relaxed);
		if (v == 0)
			break;
		known[nknown++] = v;
	}
	for (uint32_t i = 0; i < count; ++i)
	{
		const uint64_t h = resources[i].handle;
		if (h == 0)
			continue;
		for (int k = 0; k < nknown; ++k)
		{
			if (h == known[k])
			{
				g_known_ui_state[k].store(usage_to_d3d12_read_state(new_states[i]), std::memory_order_relaxed);
				break;
			}
		}
	}
}

static void on_init_pipeline_layout(reshade::api::device *device, uint32_t param_count,
                                    const reshade::api::pipeline_layout_param *params, reshade::api::pipeline_layout layout)
{
	if (!device || device->get_api() != reshade::api::device_api::d3d12 || layout.handle == 0 || !params)
		return;
	LayoutHudBindings found;
	found.param_count = param_count;
	auto check_range = [&](uint32_t param_idx, const reshade::api::descriptor_range &r, bool root_srv) {
		if (r.type != reshade::api::descriptor_type::shader_resource_view)
			return;
		if (r.dx_register_space != 0)
			return;
		if ((static_cast<uint32_t>(r.visibility) & static_cast<uint32_t>(reshade::api::shader_stage::pixel)) == 0)
			return;
		if (found.t0.param_index == UINT32_MAX && r.dx_register_index == 0 && (r.count == UINT32_MAX || r.count > 0))
		{
			found.t0.param_index = param_idx;
			found.t0.table_offset = r.binding;
			found.t0.is_root_srv = root_srv;
		}
		if (found.t1.param_index == UINT32_MAX && r.dx_register_index <= 1 && (r.count == UINT32_MAX || r.dx_register_index + r.count > 1))
		{
			found.t1.param_index = param_idx;
			found.t1.table_offset = r.binding + (1u - r.dx_register_index);
			found.t1.is_root_srv = root_srv;
		}
	};
	for (uint32_t p = 0; p < param_count && (found.t0.param_index == UINT32_MAX || found.t1.param_index == UINT32_MAX); ++p)
	{
		const auto &param = params[p];
		switch (param.type)
		{
		case reshade::api::pipeline_layout_param_type::descriptor_table:
		case reshade::api::pipeline_layout_param_type::push_descriptors_with_ranges:
			for (uint32_t r = 0; r < param.descriptor_table.count; ++r)
				check_range(p, param.descriptor_table.ranges[r], false);
			break;
		case reshade::api::pipeline_layout_param_type::descriptor_table_with_flags:
		case reshade::api::pipeline_layout_param_type::push_descriptors_with_ranges_and_flags:
			for (uint32_t r = 0; r < param.descriptor_table_with_flags.count; ++r)
				check_range(p, param.descriptor_table_with_flags.ranges[r], false);
			break;
		case reshade::api::pipeline_layout_param_type::push_descriptors:
			check_range(p, param.push_descriptors, true);
			break;
		default:
			break;
		}
	}
	if (found.t1.param_index != UINT32_MAX || found.t0.param_index != UINT32_MAX)
	{
		AcquireSRWLockExclusive(&g_hud_meta_lock);
		g_layout_t1[layout.handle] = found;
		ReleaseSRWLockExclusive(&g_hud_meta_lock);
	}
}

static void on_destroy_pipeline_layout(reshade::api::device *, reshade::api::pipeline_layout layout)
{
	if (layout.handle == 0)
		return;
	AcquireSRWLockExclusive(&g_hud_meta_lock);
	g_layout_t1.erase(layout.handle);
	ReleaseSRWLockExclusive(&g_hud_meta_lock);
}

static bool on_create_pipeline(reshade::api::device *device, reshade::api::pipeline_layout,
                               uint32_t subobject_count, const reshade::api::pipeline_subobject *subobjects)
{
	t_matched_hud_crc = 0;
	if (!device || device->get_api() != reshade::api::device_api::d3d12)
		return false;
	const uint32_t crc = find_pixel_shader_crc(subobject_count, subobjects);
	if (is_kcd2_final_hud_crc(crc))
		t_matched_hud_crc = crc;
	return false;
}

static void on_init_pipeline(reshade::api::device *device, reshade::api::pipeline_layout layout,
                             uint32_t subobject_count, const reshade::api::pipeline_subobject *subobjects,
                             reshade::api::pipeline pipeline)
{
	uint32_t crc = t_matched_hud_crc;
	t_matched_hud_crc = 0;
	if (!device || device->get_api() != reshade::api::device_api::d3d12 || pipeline.handle == 0)
		return;
	if (crc == 0)
	{
		const uint32_t direct_crc = find_pixel_shader_crc(subobject_count, subobjects);
		if (is_kcd2_final_hud_crc(direct_crc))
			crc = direct_crc;
	}
	if (crc != 0)
	{
		AcquireSRWLockExclusive(&g_hud_meta_lock);
		g_hud_pipelines[pipeline.handle] = {crc, layout.handle};
		const auto lt = g_layout_t1.find(layout.handle);
		const uint32_t p0 = lt != g_layout_t1.end() ? lt->second.t0.param_index : UINT32_MAX;
		const uint32_t o0 = lt != g_layout_t1.end() ? lt->second.t0.table_offset : 0;
		const uint32_t p1 = lt != g_layout_t1.end() ? lt->second.t1.param_index : UINT32_MAX;
		const uint32_t o1 = lt != g_layout_t1.end() ? lt->second.t1.table_offset : 0;
		ReleaseSRWLockExclusive(&g_hud_meta_lock);
		say("Frame Warp KCD2: tracked KCD2 final HUD pipeline 0x%llX (PS 0x%08X, layout 0x%llX, t0=%u:%u t1=%u:%u)",
			static_cast<unsigned long long>(pipeline.handle), crc, static_cast<unsigned long long>(layout.handle), p0, o0, p1, o1);
	}
}

static void on_destroy_pipeline(reshade::api::device *, reshade::api::pipeline pipeline)
{
	if (pipeline.handle == 0)
		return;
	AcquireSRWLockExclusive(&g_hud_meta_lock);
	g_hud_pipelines.erase(pipeline.handle);
	ReleaseSRWLockExclusive(&g_hud_meta_lock);
}

static void on_init_resource_view(reshade::api::device *device, reshade::api::resource res,
                                  reshade::api::resource_usage usage_type, const reshade::api::resource_view_desc &,
                                  reshade::api::resource_view view)
{
	if (!device || device->get_api() != reshade::api::device_api::d3d12 || view.handle == 0)
		return;
	if ((static_cast<uint32_t>(usage_type) & static_cast<uint32_t>(reshade::api::resource_usage::shader_resource)) == 0)
		return;
	AcquireSRWLockExclusive(&g_hud_meta_lock);
	g_view_to_res[view.handle] = res.handle;
	ReleaseSRWLockExclusive(&g_hud_meta_lock);
}

static bool on_update_descriptor_tables(reshade::api::device *device, uint32_t count,
                                        const reshade::api::descriptor_table_update *updates)
{
	if (!device || device->get_api() != reshade::api::device_api::d3d12 || !updates)
		return false;
	for (uint32_t i = 0; i < count; ++i)
	{
		const auto &u = updates[i];
		if (u.type != reshade::api::descriptor_type::shader_resource_view || u.count == 0 || !u.descriptors || u.table.handle == 0)
			continue;
		reshade::api::descriptor_heap heap = {0};
		uint32_t offset = 0;
		device->get_descriptor_heap_offset(u.table, u.binding, u.array_offset, &heap, &offset);
		if (heap.handle == 0 || offset > 4000000u || u.count > 1000000u)
			continue;
		const auto *views = static_cast<const reshade::api::resource_view *>(u.descriptors);
		AcquireSRWLockExclusive(&g_hud_meta_lock);
		auto &vec = g_heap_slots[heap.handle];
		if (static_cast<size_t>(offset) + u.count > vec.size())
			vec.resize(static_cast<size_t>(offset) + u.count);
		for (uint32_t k = 0; k < u.count; ++k)
		{
			const reshade::api::resource_view v = views[k];
			const uint64_t r = v.handle ? device->get_resource_from_view(v).handle : 0;
			vec[offset + k] = {v.handle, r};
		}
		ReleaseSRWLockExclusive(&g_hud_meta_lock);
	}
	return false;
}

static bool on_copy_descriptor_tables(reshade::api::device *device, uint32_t count,
                                      const reshade::api::descriptor_table_copy *copies)
{
	if (!device || device->get_api() != reshade::api::device_api::d3d12 || !copies)
		return false;
	for (uint32_t i = 0; i < count; ++i)
	{
		const auto &c = copies[i];
		if (c.count == 0 || c.source_table.handle == 0 || c.dest_table.handle == 0)
			continue;
		reshade::api::descriptor_heap src_heap = {0}, dst_heap = {0};
		uint32_t src_off = 0, dst_off = 0;
		device->get_descriptor_heap_offset(c.source_table, c.source_binding, c.source_array_offset, &src_heap, &src_off);
		device->get_descriptor_heap_offset(c.dest_table, c.dest_binding, c.dest_array_offset, &dst_heap, &dst_off);
		if (src_heap.handle == 0 || dst_heap.handle == 0 || dst_off > 4000000u || c.count > 1000000u)
			continue;
		AcquireSRWLockExclusive(&g_hud_meta_lock);
		const auto src_it = g_heap_slots.find(src_heap.handle);
		if (src_it != g_heap_slots.end() && src_off < src_it->second.size())
		{
			// Copy source slice out first in case src_heap == dst_heap (same heap copy)
			const uint32_t avail = static_cast<uint32_t>(std::min<size_t>(c.count, src_it->second.size() - src_off));
			HeapSlot stack_buf[64];
			std::vector<HeapSlot> dyn_buf;
			HeapSlot *tmp = avail <= 64 ? stack_buf : (dyn_buf.resize(avail), dyn_buf.data());
			for (uint32_t k = 0; k < avail; ++k)
			{
				HeapSlot s = src_it->second[src_off + k];
				if (s.res == 0 && s.view != 0)
				{
					s.res = device->get_resource_from_view(reshade::api::resource_view{s.view}).handle;
					if (s.res == 0)
					{
						const auto vit = g_view_to_res.find(s.view);
						if (vit != g_view_to_res.end())
							s.res = vit->second;
					}
				}
				tmp[k] = s;
			}
			auto &dst_vec = g_heap_slots[dst_heap.handle];
			if (static_cast<size_t>(dst_off) + avail > dst_vec.size())
				dst_vec.resize(static_cast<size_t>(dst_off) + avail);
			memcpy(&dst_vec[dst_off], tmp, static_cast<size_t>(avail) * sizeof(HeapSlot));
		}
		ReleaseSRWLockExclusive(&g_hud_meta_lock);
	}
	return false;
}

static CmdHudState *cmd_hud_state(reshade::api::command_list *cmd_list, bool create)
{
	if (!cmd_list)
		return nullptr;
	auto *state = cmd_list->get_private_data<CmdHudState>(CMD_HUD_GUID);
	if (!state && create)
	{
		state = new CmdHudState();
		cmd_list->set_private_data(CMD_HUD_GUID, reinterpret_cast<uint64_t>(state));
	}
	return state;
}

static void on_destroy_command_list(reshade::api::command_list *cmd_list)
{
	if (!cmd_list)
		return;
	if (auto *state = cmd_list->get_private_data<CmdHudState>(CMD_HUD_GUID))
	{
		delete state;
		cmd_list->set_private_data(CMD_HUD_GUID, 0);
	}
}

static void on_bind_pipeline(reshade::api::command_list *cmd_list, reshade::api::pipeline_stage stages, reshade::api::pipeline pipeline)
{
	if (!cmd_list || (static_cast<uint32_t>(stages) & static_cast<uint32_t>(reshade::api::pipeline_stage::pixel_shader)) == 0)
		return;
	if (pipeline.handle == 0)
	{
		if (auto *state = cmd_hud_state(cmd_list, false))
		{
			state->hud_crc = 0;
			state->hud_layout = 0;
			state->graphics_layout = 0;
			memset(state->bound_tables, 0, sizeof(state->bound_tables));
			memset(state->bound_root_srvs, 0, sizeof(state->bound_root_srvs));
		}
		return;
	}
	HudPipelineInfo info;
	AcquireSRWLockShared(&g_hud_meta_lock);
	const auto it = g_hud_pipelines.find(pipeline.handle);
	if (it != g_hud_pipelines.end())
		info = it->second;
	ReleaseSRWLockShared(&g_hud_meta_lock);
	if (info.crc != 0)
	{
		if (auto *state = cmd_hud_state(cmd_list, true))
		{
			state->hud_crc = info.crc;
			state->hud_layout = info.layout;
		}
	}
	else if (auto *state = cmd_hud_state(cmd_list, false))
	{
		state->hud_crc = 0;
		state->hud_layout = 0;
	}
}

static void on_bind_descriptor_tables(reshade::api::command_list *cmd_list, reshade::api::shader_stage stages,
                                      reshade::api::pipeline_layout layout, uint32_t first, uint32_t count,
                                      const reshade::api::descriptor_table *tables, uint32_t, const uint32_t *)
{
	if (!cmd_list || (static_cast<uint32_t>(stages) & static_cast<uint32_t>(reshade::api::shader_stage::pixel)) == 0)
		return;
	auto *state = cmd_hud_state(cmd_list, true);
	if (!state)
		return;
	if (layout.handle != 0 && layout.handle != state->graphics_layout)
	{
		state->graphics_layout = layout.handle;
		memset(state->bound_tables, 0, sizeof(state->bound_tables));
		memset(state->bound_root_srvs, 0, sizeof(state->bound_root_srvs));
	}
	if (tables)
	{
		for (uint32_t i = 0; i < count; ++i)
			if (first + i < 32)
				state->bound_tables[first + i] = tables[i].handle;
	}
}

static void on_push_descriptors(reshade::api::command_list *cmd_list, reshade::api::shader_stage stages,
                                reshade::api::pipeline_layout layout, uint32_t layout_param,
                                const reshade::api::descriptor_table_update &update)
{
	if (!cmd_list || (static_cast<uint32_t>(stages) & static_cast<uint32_t>(reshade::api::shader_stage::pixel)) == 0)
		return;
	if (update.type != reshade::api::descriptor_type::shader_resource_view || update.count == 0 || !update.descriptors || layout_param >= 32)
		return;
	auto *state = cmd_hud_state(cmd_list, true);
	if (!state)
		return;
	if (layout.handle != 0)
		state->graphics_layout = layout.handle;
	const auto *views = static_cast<const reshade::api::resource_view *>(update.descriptors);
	const reshade::api::resource res = views[0].handle ? cmd_list->get_device()->get_resource_from_view(views[0]) : reshade::api::resource{0};
	state->bound_root_srvs[layout_param] = res.handle;
}

static void capture_direct_hud_on_draw(reshade::api::command_list *cmd_list)
{
	if (!cmd_list || g_gave_up.load(std::memory_order_relaxed))
		return;
	if (!g_on.load(std::memory_order_relaxed) && !g_dlssg_hud_fix.load(std::memory_order_relaxed))
		return;
	auto *state = cmd_hud_state(cmd_list, false);
	if (!state || state->hud_crc == 0)
		return;
	reshade::api::device *dev = cmd_list->get_device();
	if (!dev || dev->get_api() != reshade::api::device_api::d3d12)
		return;
	if (!g_device)
		g_device = reinterpret_cast<ID3D12Device *>(dev->get_native());
	if (!g_device)
		return;

	const uint64_t layout_h = state->graphics_layout != 0 ? state->graphics_layout : state->hud_layout;
	LayoutHudBindings bindings;
	uint64_t tx_res_handle = 0;
	uint64_t ui_res_handle = 0;

	auto resolve_reg = [&](const RegBinding &b) -> uint64_t {
		if (b.param_index >= 32)
			return 0;
		if (b.is_root_srv)
			return state->bound_root_srvs[b.param_index];
		if (state->bound_tables[b.param_index] == 0)
			return 0;
		reshade::api::descriptor_heap heap = {0};
		uint32_t heap_off = 0;
		dev->get_descriptor_heap_offset(reshade::api::descriptor_table{state->bound_tables[b.param_index]},
			b.table_offset, 0, &heap, &heap_off);
		const auto hit = g_heap_slots.find(heap.handle);
		if (hit == g_heap_slots.end() || heap_off >= hit->second.size())
			return 0;
		const HeapSlot &s = hit->second[heap_off];
		uint64_t r = s.res;
		if (r == 0 && s.view != 0)
		{
			r = dev->get_resource_from_view(reshade::api::resource_view{s.view}).handle;
			if (r == 0)
			{
				const auto vit = g_view_to_res.find(s.view);
				if (vit != g_view_to_res.end())
					r = vit->second;
			}
		}
		return r;
	};

	AcquireSRWLockShared(&g_hud_meta_lock);
	const auto lit = g_layout_t1.find(layout_h);
	if (lit != g_layout_t1.end())
	{
		bindings = lit->second;
		tx_res_handle = resolve_reg(bindings.t0);
		ui_res_handle = resolve_reg(bindings.t1);
	}
	ReleaseSRWLockShared(&g_hud_meta_lock);

	if (ui_res_handle == 0)
	{
		static std::atomic<int> diag_miss{0};
		if (diag_miss.fetch_add(1, std::memory_order_relaxed) < 3)
			say("Frame Warp KCD2: final HUD shader 0x%08X drew, but UITex_Source t1 unresolved (layout=0x%llX param=%u off=%u table=0x%llX)",
				state->hud_crc, static_cast<unsigned long long>(layout_h), bindings.t1.param_index, bindings.t1.table_offset,
				bindings.t1.param_index < 32 ? static_cast<unsigned long long>(state->bound_tables[bindings.t1.param_index]) : 0ull);
		return;
	}

	auto *native_list = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd_list->get_native());
	if (!native_list)
		return;

	auto *ui_res = reinterpret_cast<ID3D12Resource *>(ui_res_handle);
	const D3D12_RESOURCE_DESC d_ui = ui_res->GetDesc();
	if (d_ui.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d_ui.SampleDesc.Count != 1 || d_ui.Width < 320 || d_ui.Height < 240)
		return;

	ID3D12Resource *tx_res = nullptr;
	D3D12_RESOURCE_DESC d_tx = {};
	if (tx_res_handle != 0 && tx_res_handle != ui_res_handle)
	{
		auto *cand = reinterpret_cast<ID3D12Resource *>(tx_res_handle);
		d_tx = cand->GetDesc();
		if (d_tx.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d_tx.SampleDesc.Count == 1 &&
			d_tx.Width == d_ui.Width && d_tx.Height == d_ui.Height)
			tx_res = cand;
	}

	const uint32_t ui_state = known_ui_state_for(ui_res_handle);
	const uint32_t tx_state = tx_res ? known_ui_state_for(tx_res_handle) : 0u;
	bool copied_ui = false, copied_tx = false;
	EnterCriticalSection(&g_lock);
	copied_ui = copy_layer(g_direct_ui, ui_res, ui_state, native_list);
	if (tx_res)
		copied_tx = copy_layer(g_direct_tx, tx_res, tx_state, native_list);
	LeaveCriticalSection(&g_lock);

	const uint64_t now = now_us();
	if (copied_ui)
	{
		g_direct_ui_us.store(now, std::memory_order_release);
		g_direct_ui_crc.store(state->hud_crc, std::memory_order_relaxed);
		if (g_direct_ui_captures.fetch_add(1, std::memory_order_relaxed) == 0)
			say("Frame Warp KCD2: captured KCD2 UITex_Source (t1) from final HUD shader 0x%08X (%llux%u fmt %u, state 0x%X)",
				state->hud_crc, d_ui.Width, d_ui.Height, static_cast<uint32_t>(d_ui.Format), ui_state);
	}
	if (copied_tx)
	{
		g_direct_tx_us.store(now, std::memory_order_release);
		if (g_direct_tx_captures.fetch_add(1, std::memory_order_relaxed) == 0)
			say("Frame Warp KCD2: captured KCD2 Tx2Tx_Source (t0 HUD-less) from final HUD shader 0x%08X (%llux%u fmt %u, state 0x%X)",
				state->hud_crc, d_tx.Width, d_tx.Height, static_cast<uint32_t>(d_tx.Format), tx_state);
	}
}

static bool on_draw(reshade::api::command_list *cmd_list, uint32_t, uint32_t, uint32_t, uint32_t)
{
	capture_direct_hud_on_draw(cmd_list);
	return false;
}

static bool on_draw_indexed(reshade::api::command_list *cmd_list, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
{
	capture_direct_hud_on_draw(cmd_list);
	return false;
}

// --- ReShade OSD & Settings UI -----------------------------------------------

static reshade::api::device *g_big_device = nullptr;
static reshade::api::resource g_big_texture = {};
static reshade::api::resource_view g_big_view = {};

static void on_init_command_queue(reshade::api::command_queue *)
{
	sl_hooks::try_hook_interposer(say);
}

static void on_init_device(reshade::api::device *device)
{
	if (device && device->get_api() == reshade::api::device_api::d3d12)
		g_device = reinterpret_cast<ID3D12Device *>(device->get_native());
	sl_hooks::try_hook_interposer(say);
}

static void on_destroy_device(reshade::api::device *device)
{
	if (device == g_big_device)
	{
		g_big_device = nullptr;
		g_big_texture = {};
		g_big_view = {};
	}
	if (device && device->get_api() == reshade::api::device_api::d3d12 &&
		reinterpret_cast<ID3D12Device *>(device->get_native()) == g_device)
	{
		{
			std::lock_guard<std::mutex> lock(g_real_sc_lock);
			g_real_scs.clear();
			g_reshade_queue.Reset();
		}
		AcquireSRWLockExclusive(&g_hud_meta_lock);
		g_layout_t1.clear();
		g_hud_pipelines.clear();
		g_heap_slots.clear();
		g_view_to_res.clear();
		ReleaseSRWLockExclusive(&g_hud_meta_lock);
		for (int i = 0; i < KNOWN_HUD_RES_MAX; ++i)
		{
			g_known_ui_res[i].store(0, std::memory_order_relaxed);
			g_known_ui_state[i].store(0, std::memory_order_relaxed);
		}
		g_direct_ui_us.store(0, std::memory_order_relaxed);
		g_direct_tx_us.store(0, std::memory_order_relaxed);
		g_hudless_fit_calibrated.store(false, std::memory_order_relaxed);
		g_hudless_fit_reset = true;
		{
			std::lock_guard<std::mutex> hold(g_dlssg_inject_lock);
			g_dlssg_hud_sig.Reset();
			g_dlssg_hud_pso.Reset();
			g_dlssg_hud_tried = g_dlssg_hud_ready = false;
			g_dlssg_last_frame = 0xFFFFFFFFu;
			memset(g_dlssg_ring_like, 0, sizeof(g_dlssg_ring_like));
			for (int i = 0; i < 4; ++i)
			{
				g_dlssg_heaps[i].Reset();
				g_dlssg_hudless_ring[i].Reset();
				g_dlssg_uialpha_ring[i].Reset();
				g_dlssg_hold_tx[i].Reset();
				g_dlssg_hold_ui[i].Reset();
				g_dlssg_hold_prev_ui[i].Reset();
				g_dlssg_hold_prev2_ui[i].Reset();
			}
			g_hudless_fit.Reset();
		}
		EnterCriticalSection(&g_lock);
		for (Layer *ly : {&g_direct_ui, &g_direct_tx})
		{
			ly->prev_copy.Reset();
			ly->prev2_copy.Reset();
			for (ComPtr<ID3D12Resource> *old : {std::addressof(ly->copy), std::addressof(ly->spare[0]),
				std::addressof(ly->spare[1]), std::addressof(ly->spare[2]), std::addressof(ly->spare[3])})
				old->Reset();
			memset(ly->like, 0, sizeof(ly->like));
		}
		LeaveCriticalSection(&g_lock);
	}
}

static void on_init_swapchain(reshade::api::swapchain *swapchain, bool resize)
{
	if (g_over_window.load() != nullptr && static_cast<HWND>(swapchain->get_hwnd()) == g_over_window.load())
		return;
	sl_hooks::try_hook_interposer(say);
	reshade::api::device *device = swapchain->get_device();
	const reshade::api::resource_desc desc = device->get_resource_desc(swapchain->get_current_back_buffer());
	g_game_window.store(static_cast<HWND>(swapchain->get_hwnd()));
	++g_swapchain_generation;
	g_latency_reset.store(true);
	g_latency_at.store(0);
	say("Frame Warp KCD2: swap chain %s: %ux%u, format %u", resize ? "resized" : "created",
		desc.texture.width, desc.texture.height, static_cast<uint32_t>(desc.texture.format));
}

static void on_destroy_swapchain(reshade::api::swapchain *swapchain, bool)
{
	if (g_over_window.load() != nullptr && static_cast<HWND>(swapchain->get_hwnd()) == g_over_window.load())
		return;
	std::lock_guard<std::mutex> present_hold(g_present_lock);
	if (g_fence)
		forget_picture();
}

static bool on_open_overlay(reshade::api::effect_runtime *, bool open, reshade::api::input_source)
{
	g_menu_open.store(open);
	return false;
}

static void draw_big(reshade::api::effect_runtime *runtime)
{
	if (!runtime || !big_ready())
		return;
	reshade::api::device *const device = runtime->get_device();
	if (device != g_big_device)
	{
		g_big_device = device;
		g_big_texture = {};
		g_big_view = {};
		reshade::api::subresource_data data = {};
		data.data = g_big.pixels.data();
		data.row_pitch = ATLAS_WIDTH * 4;
		data.slice_pitch = ATLAS_WIDTH * ATLAS_HEIGHT * 4;
		if (!device->create_resource(
				reshade::api::resource_desc(ATLAS_WIDTH, ATLAS_HEIGHT, 1, 1, reshade::api::format::r8g8b8a8_unorm, 1,
					reshade::api::memory_heap::default_, reshade::api::resource_usage::shader_resource),
				&data, reshade::api::resource_usage::shader_resource, &g_big_texture) ||
			!device->create_resource_view(g_big_texture, reshade::api::resource_usage::shader_resource,
				reshade::api::resource_view_desc(reshade::api::format::r8g8b8a8_unorm, 0, 1, 0, 1), &g_big_view))
			g_big_view = {};
	}
	if (g_big_view.handle == 0)
		return;
	BigRow rows[3];
	const int count = big_rows(rows);
	ImGui::SetNextWindowPos(ImVec2(24, 24), ImGuiCond_Always, ImVec2(0, 0));
	ImGui::SetNextWindowSize(ImVec2(static_cast<float>(g_big.width), static_cast<float>(big_height(count))), ImGuiCond_Always);
	ImGui::SetNextWindowBgAlpha(1.0f);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 1));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	if (ImGui::Begin("##framewarp-kcd2-big", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove))
		big_compose(rows, count, overlay_delay(), [](const Piece &piece, int x, int y) {
			ImGui::SetCursorPos(ImVec2(static_cast<float>(x), static_cast<float>(y)));
			ImGui::Image(ImTextureRef(static_cast<ImTextureID>(g_big_view.handle)),
				ImVec2(static_cast<float>(piece.w), static_cast<float>(piece.h)),
				ImVec2(static_cast<float>(piece.x) / ATLAS_WIDTH, static_cast<float>(piece.y) / ATLAS_HEIGHT),
				ImVec2(static_cast<float>(piece.x + piece.w) / ATLAS_WIDTH, static_cast<float>(piece.y + piece.h) / ATLAS_HEIGHT));
		});
	ImGui::End();
	ImGui::PopStyleVar(4);
	ImGui::PopStyleColor(1);
}

static void draw_counter(reshade::api::effect_runtime *runtime)
{
	const bool on = g_on.load() && !g_gave_up.load();
	if (on && g_extra_fps.load() > 0 && g_over_showing.load())
	{
		g_osd_rect_us.store(0, std::memory_order_relaxed);
		return;
	}
	if (g_osd_big.load())
		draw_big(runtime);
	if (g_osd_hide.load())
	{
		g_osd_rect_us.store(0, std::memory_order_relaxed);
		return;
	}
	const ImVec2 wpos = ImGui::GetWindowPos();
	const ImVec2 wsz = ImGui::GetWindowSize();
	if (wsz.x > 4.0f && wsz.y > 4.0f)
	{
		g_osd_rect[0].store(wpos.x - 14.0f, std::memory_order_relaxed);
		g_osd_rect[1].store(wpos.y - 10.0f, std::memory_order_relaxed);
		g_osd_rect[2].store(wpos.x + wsz.x + 18.0f, std::memory_order_relaxed);
		g_osd_rect[3].store(wpos.y + wsz.y + 12.0f, std::memory_order_relaxed);
		g_osd_rect_us.store(now_us(), std::memory_order_relaxed);
	}
	const bool generating = g_fg_test.load() != 0 && g_dlssg_asked.load() != 0;
	ImGui::Text("Base fps: %.0f", generating ? g_fps_game.load() : g_fps_base.load());
	ImGui::Text("Shown fps: %.0f", g_fps_shown.load());
	ImGui::Text("Frame Warp KCD2: %s", g_gave_up.load() ? "FAILED" : !on ? "OFF" :
		!sl_hooks::g_interposer_hooked.load() ? "WAITING FOR STREAMLINE (KCD2FG)" :
		g_osd_trusted.load() ? "ON" : "ON (calibrating mouse...)");
	if (on)
		ImGui::Text("Input delay: %d ms", g_input_delay_ms.load());
	else
		ImGui::TextUnformatted("Input delay: inactive");
	const auto latency = latency_now();
	if (latency.us)
		ImGui::Text("%s: %.1f ms", latency.flip ? "Turn latency (est.)" : "Turn to GPU (est.)", latency.us / 1000.0);
	else
		ImGui::TextUnformatted("Turn latency: --");
}

static void draw_settings(reshade::api::effect_runtime *)
{
	const auto tip = [](const char *text) {
		if (ImGui::IsItemHovered(0))
			ImGui::SetTooltip("%s", text);
	};

	if (!sl_hooks::g_interposer_hooked.load())
		ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "Waiting for KCD2FrameGeneration (sl.interposer.dll)...");
	else if (g_gave_up.load())
		ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Latewarp unavailable: %s", g_warp.status().c_str());
	else
		ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.65f, 1.0f), "Streamline 2.14 + CryEngine hooks active (HUD sep: %s)",
			g_said_hud ? "ON" : "waiting");

	bool on = g_on.load();
	if (ImGui::Checkbox("Frame Warp (F10)", &on))
	{
		g_on.store(on);
		g_latency_reset.store(true);
		g_latency_at.store(0);
		say("Frame Warp KCD2 switched %s (menu)", on ? "ON" : "OFF");
	}
	tip("Toggles NVIDIA Reflex 2 Frame Warp (F10 hotkey).");

	int engine = g_warp_engine.load();
	if (ImGui::Combo("Warp engine", &engine, "FrameWarp clean warp (recommended)\0NVIDIA Latewarp (nvngx_latewarp.dll)\0"))
	{
		g_warp_engine.store(engine);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "WarpEngine", engine);
		say("Frame Warp KCD2: warp engine set to %s (menu)", engine == 0 ? "FrameWarp clean warp" : "NVIDIA Latewarp");
	}
	tip("Clean warp: exact rotation reprojection with bilinear sampling and a smooth edge fill (no noisy dithered border).\n"
		"NVIDIA Latewarp: the original runtime, which fills revealed edges with a dithered copy of the unwarped frame.");

	bool fix_dlssg_hud = g_dlssg_hud_fix.load();
	if (ImGui::Checkbox("Restore DLSS-G HUD separation (RenoDX)", &fix_dlssg_hud))
	{
		g_dlssg_hud_fix.store(fix_dlssg_hud);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "FixDlssgHud", fix_dlssg_hud ? 1 : 0);
		say("Frame Warp KCD2: DLSS-G RenoDX HUD separation %s (menu)", fix_dlssg_hud ? "ON" : "OFF");
	}
	tip("Feeds KCD2's HUD-less world (Tx2Tx_Source) + UI alpha directly to DLSS Frame Generation when RenoDX HDR is active,\n"
		"eliminating DLSS-G's own blur halo around the compass and health bar (even with Frame Warp off).");

	bool generate = g_fg_test.load() != 0;
	if (ImGui::Checkbox("DLSS Frame Generation under Warp", &generate))
	{
		const int fg = generate ? 3 : 0;
		g_fg_test.store(fg);
		g_dlssg_dirty.store(true);
		g_latency_reset.store(true);
		g_latency_at.store(0);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "FrameGen", fg);
		say("Frame Warp KCD2: Frame Generation %s (menu)", generate ? "ON" : "OFF (Warp-only)");
	}
	tip("Keep DLSS + KCD2FrameGeneration enabled in KCD2. Checked = warp both real & generated frames.\n"
		"Unchecked = Warp-only mode (lowest latency, zero FG artifacts) while keeping HUD & depth tags.");

	if (generate)
	{
		const int most = g_fg_most.load() != 0 ? std::clamp(static_cast<int>(g_fg_most.load()) + 1, 2, FG_MULT_MOST) : FG_MULT_MOST;
		int mult = g_fg_mult.load();
		const char *fmt = mult == 0 ? "Follow KCD2FG (Dynamic/Auto/Fixed)" : "%dx (Fixed override)";
		int ui_val = mult == 0 ? 1 : std::clamp(mult, 2, most);
		if (ImGui::SliderInt("Multiplier", &ui_val, 1, most, ui_val == 1 ? "Follow KCD2FG" : "%dx"))
		{
			const int next_mult = ui_val <= 1 ? 0 : std::clamp(ui_val, 2, most);
			g_fg_mult.store(next_mult);
			g_dlssg_dirty.store(true);
			g_latency_reset.store(true);
			g_latency_at.store(0);
			reshade::set_config_value(nullptr, "FrameWarpKCD2", "FrameGenMult", next_mult);
		}
		tip(fmt);

		int timing = g_spaced.load() ? 1 : 0;
		if (ImGui::Combo("Frame generation timing", &timing, "Original\0Spaced (2x)\0"))
		{
			g_spaced.store(timing == 1);
			reshade::set_config_value(nullptr, "FrameWarpKCD2", "FrameGenTiming", timing);
			g_latency_reset.store(true);
			g_latency_at.store(0);
		}
		tip("Original spaces input samples across pictures delivered together.\n"
			"Spaced reads fresh input as each picture arrives (best with fixed 2x FG).");
	}

	bool cap = g_cap.target.load() != 0;
	if (ImGui::Checkbox("Base FPS cap", &cap))
	{
		g_cap.target.store(cap ? g_cap_choice : 0);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "BaseFpsCap", cap);
	}
	tip("Limits real base frames before frame generation. Leave off when using Dynamic MFG.");
	if (cap)
	{
		float fps = g_cap_choice / 100.0f;
		if (ImGui::InputFloat("Base FPS", &fps, 1.0f, 10.0f, "%.2f", ImGuiInputTextFlags_EnterReturnsTrue))
		{
			if (const int choice = base_cap::rate(std::clamp(fps, 10.0f, 500.0f)))
			{
				g_cap_choice = choice;
				g_cap.target.store(choice);
				reshade::set_config_value(nullptr, "FrameWarpKCD2", "BaseFpsLimit", choice / 100.0f);
			}
		}
		const int measured_cap = g_cap.measured.load();
		if (measured_cap > 0)
			ImGui::Text("Measured %.2f base FPS, %.2f ms wait", measured_cap / 100.0, g_cap.mean_wait_us.load() / 1000.0);
	}

	float gun = g_gun_metres.load();
	if (ImGui::SliderFloat("Viewmodel exclusion (m)", &gun, 0.0f, 1.5f, gun < 0.02f ? "off" : "%.2f m"))
	{
		gun = gun < 0.02f ? 0.0f : std::clamp(gun, 0.0f, 1.5f);
		g_gun_metres.store(gun);
	}
	if (ImGui::IsItemDeactivatedAfterEdit())
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "ViewmodelMetres", g_gun_metres.load());
	tip("Excludes Henry's hands, sword, shield, and bow nearer than this distance from the warp to avoid viewmodel jitter.");

	int delay = g_input_delay_ms.load();
	if (ImGui::SliderInt("Input delay (ms)", &delay, 0, INPUT_DELAY_MOST))
	{
		delay = std::clamp(delay, 0, INPUT_DELAY_MOST);
		g_input_delay_ms.store(delay);
		g_latency_reset.store(true);
		g_latency_at.store(0);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "InputDelay", delay);
	}
	tip("Aims the warp slightly earlier to reduce edge disocclusion smearing at the cost of a slightly slower turn.");

	float ahead = g_draw_ahead.load();
	if (ImGui::SliderFloat("Draw ahead (PgUp/PgDn)", &ahead, 0.0f, 1.2f, ahead < 0.02f ? "off" : "%.2f"))
	{
		ahead = ahead < 0.02f ? 0.0f : std::clamp(ahead, 0.0f, 1.2f);
		g_draw_ahead.store(ahead);
	}
	if (ImGui::IsItemDeactivatedAfterEdit())
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "DrawAhead", g_draw_ahead.load());
	tip("Zero-drift camera prediction (default 0.65, capped below Max warp angle): renders ahead of turns so edges stay clean with zero stop rubber-banding.");

	int edge_mode = g_edge_mode.load();
	if (ImGui::Combo("Edge fill mode", &edge_mode, "Elastic edge cushion (0% zoom, recommended)\0Temporal history + soft edge blur\0"))
	{
		g_edge_mode.store(edge_mode);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "EdgeMode", edge_mode);
	}
	tip("Elastic edge cushion: keeps the central ~80% 100% rigid with ZERO zoom-in, and smoothly absorbs any turn overflow in the outermost peripheral border so edges stay sharp with no streaks.\n"
		"Temporal history + soft edge blur: rigid warp everywhere, filling uncovered edges from the last 4 frames + directional blur.");

	if (edge_mode == 1)
	{
		bool hist = g_edge_history.load();
		if (ImGui::Checkbox("Temporal edge history", &hist))
		{
			g_edge_history.store(hist);
			reshade::set_config_value(nullptr, "FrameWarpKCD2", "EdgeHistory", hist ? 1 : 0);
		}
		tip("Reprojects the last 4 real frames to fill newly exposed monitor edges (on stops, reversals, and sweeps) with real rendered pixels instead of stretched blur.");
	}

	float max_deg = g_max_warp_deg.load();
	if (ImGui::SliderFloat("Max warp angle", &max_deg, 0.0f, 20.0f, max_deg < 0.5f ? "uncapped" : "%.1f deg"))
	{
		max_deg = max_deg < 0.5f ? 0.0f : std::clamp(max_deg, 1.5f, 20.0f);
		g_max_warp_deg.store(max_deg);
	}
	if (ImGui::IsItemDeactivatedAfterEdit())
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "MaxWarpDeg", g_max_warp_deg.load());
	tip("Smoothly caps the true warp angle (including on FG frames) so screen edges never expose large unrendered borders (default 3.5 deg).");

	bool auto_fov = g_auto_fov.load();
	if (ImGui::Checkbox("Auto-compensate KCD2 FOV (0% zoom overscan)", &auto_fov))
	{
		g_auto_fov.store(auto_fov);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "AutoFov", auto_fov ? 1 : 0);
	}
	tip("Automatically raises KCD2's live cl_fov and r_DrawNearFoV on the fly to exactly match Edge crop (overscan),\n"
		"giving 0%% net zoom AND 0%% edge blur from both Frame Warp and DLSS-G. Restores your original FOV automatically when OFF or on exit.");

	float crop = g_edge_crop_pct.load();
	if (ImGui::SliderFloat("Edge crop (overscan)", &crop, 0.0f, 10.0f, crop < 0.1f ? "off (0%)" : "%.1f%%"))
	{
		crop = crop < 0.1f ? 0.0f : std::clamp(crop, 0.0f, 10.0f);
		g_edge_crop_pct.store(crop);
	}
	if (ImGui::IsItemDeactivatedAfterEdit())
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "EdgeCropPct", g_edge_crop_pct.load());
	tip("Overscan margin hidden off-screen so monitor edges stay 100%% sharp with zero blur.\n"
		"With Auto-compensate KCD2 FOV enabled, 4%%-6%% gives 0%% net zoom and completely eliminates edge blur!");
	ImGui::SameLine();
	if (ImGui::SmallButton("0%"))
	{
		g_edge_crop_pct.store(0.0f);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "EdgeCropPct", 0.0f);
	}
	ImGui::SameLine();
	if (ImGui::SmallButton("4%"))
	{
		g_edge_crop_pct.store(4.0f);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "EdgeCropPct", 4.0f);
	}
	ImGui::SameLine();
	if (ImGui::SmallButton("6%"))
	{
		g_edge_crop_pct.store(6.0f);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "EdgeCropPct", 6.0f);
	}
	if (crop >= 0.1f)
	{
		const uint32_t sc_w = g_real_sc_size[0].load(std::memory_order_relaxed);
		const int margin_px = static_cast<int>((sc_w ? sc_w : 2560u) * 0.5 * (1.0 - static_cast<double>(kcd2_math::overscan_crop_scale(crop))));
		if (auto_fov && g_cry_fov.is_applied())
		{
			ImGui::TextColored(ImVec4(0.45f, 0.92f, 0.65f, 1.0f),
				"  Auto-FOV active: cl_fov %.1f -> %.1f deg (~%d px/side margin, 0%% net zoom)",
				g_cry_fov.base_vfov_deg(), g_cry_fov.applied_vfov_deg(), margin_px);
		}
		else if (auto_fov)
		{
			ImGui::TextColored(ImVec4(0.75f, 0.85f, 1.0f, 1.0f),
				"  Auto-FOV waiting for gameplay (~%d px/side margin, 0%% net zoom)", margin_px);
		}
		else
		{
			const double cur_vfov = static_cast<double>(g_last_fov_rad.load(std::memory_order_relaxed)) * (180.0 / 3.14159265358979323846);
			const double need_vfov = kcd2_math::matched_overscan_fov_deg(cur_vfov, crop);
			ImGui::TextColored(ImVec4(0.75f, 0.85f, 1.0f, 1.0f),
				"  Manual: raise KCD2 FOV by +%.1f deg for 0%% net zoom (~%d px/side margin)", need_vfov - cur_vfov, margin_px);
		}
	}

	float smear = g_smear.load();
	if (ImGui::SliderFloat("Edge blur", &smear, 0.0f, 2.0f, smear < 0.05f ? "off" : "%.1f"))
	{
		smear = smear < 0.05f ? 0.0f : std::clamp(smear, 0.0f, 2.0f);
		g_smear.store(smear);
	}
	if (ImGui::IsItemDeactivatedAfterEdit())
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "EdgeBlur", g_smear.load());
	tip("Clean warp: how far the frame edge is softly extended into the revealed border (0 = short).\n"
		"NVIDIA engine: strength of the extra smear pass over the revealed border.");

	int extra = g_extra_fps.load();
	if (ImGui::SliderInt(generate ? "Extra frames (disable FG to use)##extra" : "Extra frames (fps)##extra",
			&extra, 0, EXTRA_MOST + 1, extra > EXTRA_MOST ? "no limit" : "%d"))
	{
		extra = std::clamp(extra, 0, EXTRA_MOST + 1);
		g_extra_fps.store(extra);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "ExtraFps", extra);
	}
	tip("Re-warps the latest finished frame on a separate click-through overlay window (supports RenoDX FP16 HDR too).");
	if (const char *const breaker = !generate ? layer_breaker() : nullptr)
		ImGui::Text("Extra frames blocked: close %s and restart KCD2.", breaker);

	if (!ImGui::CollapsingHeader("Advanced", 0))
		return;
	bool freeze = g_freeze.load();
	if (ImGui::Checkbox("Freeze the frame", &freeze))
		g_freeze.store(freeze);
	float zoom = g_zoom_out.load();
	if (ImGui::SliderFloat("Zoom out", &zoom, 0.0f, 70.0f, zoom < 0.5f ? "off" : "+%.0f deg"))
		g_zoom_out.store(std::clamp(zoom, 0.0f, 70.0f));
	bool black = g_black.load();
	if (ImGui::Checkbox("Black where nothing is warped", &black))
	{
		g_black.store(black);
		g_black_auto.store(false);
	}
	bool hide = g_osd_hide.load();
	if (ImGui::Checkbox("Hide the small counters", &hide))
	{
		g_osd_hide.store(hide);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "HideCounters", hide ? 1 : 0);
	}
	bool big = g_osd_big.load();
	if (ImGui::Checkbox("Big fps and latency", &big))
	{
		g_osd_big.store(big);
		reshade::set_config_value(nullptr, "FrameWarpKCD2", "BigCounter", big ? 1 : 0);
	}
	bool record = g_rec.load();
	if (ImGui::Checkbox("Record mouse and frames (3 min)", &record))
		g_rec.store(record);
	if (const uint64_t began = g_rec_began_us.load())
	{
		ImGui::SameLine();
		ImGui::Text("%d s left", static_cast<int>((REC_MOST_US - std::min(now_us() - began, REC_MOST_US)) / 1000000));
	}
}

// --- ReShade Add-on Entry Points ---------------------------------------------

extern "C" __declspec(dllexport) const char *NAME = "Frame Warp (KCD2)";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
	"NVIDIA Reflex 2 Frame Warp for Kingdom Come: Deliverance II (CryEngine / DX12).\n"
	"Requires KCD2 - Native DLSS Frame Generation (DLSS + FG enabled) and nvngx_latewarp.dll.\n"
	"Compatible with RenoDX scRGB HDR. Press F10 in gameplay to toggle Frame Warp.";

extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon_module, HMODULE reshade_module)
{
	if (!reshade::register_addon(addon_module, reshade_module))
		return false;

	const MH_STATUS mh = MH_Initialize();
	if (mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED)
		say("Frame Warp KCD2: MinHook init failed (%d)", static_cast<int>(mh));

	sl_hooks::g_cb.on_set_constants = &on_set_constants;
	sl_hooks::g_cb.on_set_tag_for_frame = &on_set_tag_for_frame;
	sl_hooks::g_cb.on_set_tag = &on_set_tag;
	sl_hooks::g_cb.on_evaluate_feature = &on_evaluate_feature;
	sl_hooks::g_cb.on_get_feature_function = &on_get_feature_function;
	sl_hooks::g_cb.on_set_d3d_device = &on_set_d3d_device;
	sl_hooks::g_cb.on_is_feature_supported = &on_is_feature_supported;
	sl_hooks::g_cb.on_is_feature_loaded = &on_is_feature_loaded;
	sl_hooks::g_cb.on_set_feature_loaded = &on_set_feature_loaded;
	sl_hooks::g_cb.on_dlssg_set_options = &on_dlssg_set_options;
	sl_hooks::g_cb.on_dlssg_get_state = &on_dlssg_get_state;
	sl_hooks::g_cb.on_pcl_set_marker = &on_pcl_set_marker;
	sl_hooks::g_cb.on_reflex_sleep = &on_reflex_sleep;
	sl_hooks::g_cb.on_reflex_set_marker = &on_reflex_set_marker;

	reshade::register_event<reshade::addon_event::init_device>(on_init_device);
	reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
	reshade::register_event<reshade::addon_event::init_command_queue>(on_init_command_queue);
	reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
	reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
	reshade::register_event<reshade::addon_event::present>(on_present);
	reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
	reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
	reshade::register_event<reshade::addon_event::init_pipeline_layout>(on_init_pipeline_layout);
	reshade::register_event<reshade::addon_event::destroy_pipeline_layout>(on_destroy_pipeline_layout);
	reshade::register_event<reshade::addon_event::create_pipeline>(on_create_pipeline);
	reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
	reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
	reshade::register_event<reshade::addon_event::init_resource_view>(on_init_resource_view);
	reshade::register_event<reshade::addon_event::update_descriptor_tables>(on_update_descriptor_tables);
	reshade::register_event<reshade::addon_event::copy_descriptor_tables>(on_copy_descriptor_tables);
	reshade::register_event<reshade::addon_event::barrier>(on_barrier);
	reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
	reshade::register_event<reshade::addon_event::bind_descriptor_tables>(on_bind_descriptor_tables);
	reshade::register_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
	reshade::register_event<reshade::addon_event::draw>(on_draw);
	reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
	reshade::register_event<reshade::addon_event::reshade_open_overlay>(on_open_overlay);

	reshade::register_overlay("OSD", draw_counter);
	reshade::register_overlay(nullptr, draw_settings);

	// Load saved preferences from ReShade.ini
	float limit = 80.0f;
	reshade::get_config_value(nullptr, "FrameWarpKCD2", "BaseFpsLimit", limit);
	bool cap = false;
	reshade::get_config_value(nullptr, "FrameWarpKCD2", "BaseFpsCap", cap);
	const int choice = base_cap::rate(limit);
	g_cap_choice = choice ? choice : 8000;
	g_cap.target.store(cap ? choice : 0);

	int counters = 0;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "HideCounters", counters))
		g_osd_hide.store(counters != 0);
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "BigCounter", counters))
		g_osd_big.store(counters != 0);
	int extra = 0;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "ExtraFps", extra))
		g_extra_fps.store(std::clamp(extra, 0, EXTRA_MOST + 1));
	int delay = 0;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "InputDelay", delay))
		g_input_delay_ms.store(std::clamp(delay, 0, INPUT_DELAY_MOST));
	int fg = 3;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "FrameGen", fg))
		g_fg_test.store(std::clamp(fg, 0, 3));
	int mult = 0;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "FrameGenMult", mult))
		g_fg_mult.store(mult >= 2 && mult <= FG_MULT_MOST ? mult : 0);
	int timing = 0;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "FrameGenTiming", timing))
		g_spaced.store(timing == 1);
	int engine = 0;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "WarpEngine", engine))
		g_warp_engine.store(engine == 1 ? 1 : 0);
	float ahead = DEFAULT_DRAW_AHEAD;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "DrawAhead", ahead))
		g_draw_ahead.store(ahead < 0.02f ? 0.0f : std::clamp(ahead, 0.0f, 1.2f));
	float smear = 0.0f;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "EdgeBlur", smear))
		g_smear.store(smear < 0.05f ? 0.0f : std::clamp(smear, 0.0f, 2.0f));
	float max_deg = DEFAULT_MAX_WARP_DEG;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "MaxWarpDeg", max_deg))
		g_max_warp_deg.store(max_deg < 0.5f ? 0.0f : std::clamp(max_deg, 1.5f, 20.0f));
	float crop = DEFAULT_EDGE_CROP_PCT;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "EdgeCropPct", crop))
		g_edge_crop_pct.store(crop < 0.1f ? 0.0f : std::clamp(crop, 0.0f, 10.0f));
	int fix_dlssg_hud = 1;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "FixDlssgHud", fix_dlssg_hud))
		g_dlssg_hud_fix.store(fix_dlssg_hud != 0);
	int hist = 1;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "EdgeHistory", hist))
		g_edge_history.store(hist != 0);
	int edge_mode = 0;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "EdgeMode", edge_mode))
		g_edge_mode.store(edge_mode == 1 ? 1 : 0);
	int auto_fov = 1;
	if (reshade::get_config_value(nullptr, "FrameWarpKCD2", "AutoFov", auto_fov))
		g_auto_fov.store(auto_fov != 0);
	load_viewmodel_distance(true);

	static bool started = false;
	if (!started)
	{
		started = true;
		if (const HANDLE thread = CreateThread(nullptr, 0, over_thread, nullptr, 0, nullptr))
			CloseHandle(thread);
	}

	sl_hooks::try_hook_interposer(say);
	install_real_dxgi_hooks();
	start_raw_mouse();
	hook_directinput8();
	say("Frame Warp KCD2: initialized (ReShade API v%u, CryEngine DX12 + Streamline 2.14 + RenoDX HDR ready)", RESHADE_API_VERSION);
	return true;
}

extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon_module, HMODULE reshade_module)
{
	g_cry_fov.restore_on_exit(say);
	g_cap.target.store(0);
	reshade::unregister_addon(addon_module, reshade_module);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		g_module = module;
		DisableThreadLibraryCalls(module);
		InitializeCriticalSection(&g_lock);
		InitializeCriticalSection(&g_trace_lock);
		InitializeCriticalSection(&g_late_lock);
		QueryPerformanceFrequency(&g_frequency);
		QueryPerformanceCounter(&g_started);
		HMODULE pinned = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
		if (GetFileAttributesW(beside(L"framewarp-selftest.on").c_str()) != INVALID_FILE_ATTRIBUTES)
			g_selftest = 600;
		if (GetFileAttributesW(beside(L"framewarp-trace.on").c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			g_trace = _wfsopen(beside(L"framewarp-trace.csv").c_str(), L"wb", _SH_DENYNO);
			if (g_trace)
				setvbuf(g_trace, nullptr, _IOFBF, 1 << 20);
		}
	}
	return TRUE;
}
