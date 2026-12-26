#pragma once
// CryEngine (KCD2) mouse & input synchronization:
//   - KCD2 (WHGame.dll -> CryEngine CDXInput / CMouse) reads relative mouse motion
//     exclusively through DirectInput8 (IDirectInputDevice8::GetDeviceData / GetDeviceState),
//     NOT USER32 GetRawInputData.
//   - Windows dinput8.dll does NOT register a process Raw Input mouse sink, so our
//     high-priority hidden HWND_MESSAGE thread registers RIDEV_INPUTSINK for the mouse
//     with zero interference to KCD2, receiving every hardware mouse report in <0.1 ms.
//   - Meanwhile, MinHook detours on IDirectInputDevice8::{GetDeviceData, GetDeviceState}
//     observe the exact (dx, dy) Mickey counts KCD2 actually reads each frame, and match
//     them against our Raw Input ring buffer so we know:
//       1) exact cumulative counts consumed by the game for frame N (for sensitivity calibration),
//       2) exact Raw Input report index `game_took` consumed by frame N (for sub-ms late warp!).

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace cry_input
{
struct Arrived
{
	int64_t sum_x = 0;
	int64_t sum_y = 0;
	uint64_t us = 0;
};

static constexpr uint64_t RING_SIZE = 16384;

// Estimate instantaneous hardware mouse velocity (counts per microsecond) from the
// Raw Input ring buffer using the reports' own timestamps (works smoothly for both
// 125 Hz and 1000+ Hz mice). Returns (0, 0) immediately once the mouse stops moving.
inline void estimate_raw_velocity(const Arrived *ring, uint64_t newest, uint64_t now_us,
                                  double &vx_per_us, double &vy_per_us, uint64_t window_us = 8000)
{
	vx_per_us = 0.0;
	vy_per_us = 0.0;
	if (!ring || newest < 2)
		return;
	const Arrived &last = ring[newest % RING_SIZE];
	if (now_us < last.us)
		return;

	// Find the most recent distinct timestamp before `newest` to gauge mouse polling cadence.
	uint64_t prev_gap = 1000;
	for (uint64_t back = 1; back <= 8 && newest > back; ++back)
	{
		const uint64_t t = ring[(newest - back) % RING_SIZE].us;
		if (t < last.us)
		{
			prev_gap = std::min<uint64_t>(last.us - t, 20000);
			break;
		}
	}
	const uint64_t stale_limit = std::max<uint64_t>(window_us, prev_gap + prev_gap / 2 + 1000);
	if (now_us - last.us > stale_limit)
		return;

	uint64_t oldest = newest;
	const uint64_t max_step_gap = std::max<uint64_t>(window_us * 2, 16000);
	for (uint64_t steps = 1; steps < 64 && newest > steps; ++steps)
	{
		const uint64_t cand = newest - steps;
		const uint64_t t_cand = ring[cand % RING_SIZE].us;
		const uint64_t t_prev = ring[(cand + 1) % RING_SIZE].us;
		if (t_prev > t_cand && (t_prev - t_cand) > max_step_gap)
			break;
		oldest = cand;
		if (last.us > t_cand && (last.us - t_cand) >= window_us)
			break;
	}
	if (oldest == newest)
		return;
	const Arrived &first = ring[oldest % RING_SIZE];
	if (last.us <= first.us || (last.us - first.us) < 500)
		return;
	const double dt = static_cast<double>(last.us - first.us);
	vx_per_us = static_cast<double>(last.sum_x - first.sum_x) / dt;
	vy_per_us = static_cast<double>(last.sum_y - first.sum_y) / dt;
}

// Zero-drift predictive lead injector for CryEngine DirectInput8 mouse reads ("Draw ahead").
// Maintains exact integer `injected_{x,y}` offset currently baked into KCD2's camera so
// when the mouse slows or stops, KCD2's camera drains cleanly back to exact hardware position
// with 0.0000 deg cumulative drift, while Frame Warp subtracts `frame.injected` when warping.
struct DrawAheadTracker
{
	int64_t injected_x = 0;
	int64_t injected_y = 0;

	void step(int64_t dx_raw, int64_t dy_raw, double want_lead_x, double want_lead_y,
	          bool allowed, bool hard_reset, int64_t &out_dx, int64_t &out_dy)
	{
		if (hard_reset)
		{
			// Never kick a menu/UI cursor backward when leaving 3D camera control.
			injected_x = 0;
			injected_y = 0;
			out_dx = dx_raw;
			out_dy = dy_raw;
			return;
		}
		const int64_t target_x = allowed ? static_cast<int64_t>(std::llround(want_lead_x)) : 0;
		const int64_t target_y = allowed ? static_cast<int64_t>(std::llround(want_lead_y)) : 0;
		out_dx = dx_raw + (target_x - injected_x);
		out_dy = dy_raw + (target_y - injected_y);
		injected_x = target_x;
		injected_y = target_y;
	}
};

// Pure, unit-testable report matcher: given previous matched report `prev_took`, the latest
// available report `newest` (and `newest_at_entry` captured right before DirectInput read),
// and the relative mouse counts `(dx, dy)` just returned by DirectInput8, find the exact
// Raw Input report index that DirectInput8 drained up to.
inline uint64_t match_raw_report(const Arrived *ring, uint64_t prev_took, uint64_t newest_at_entry, uint64_t newest_now,
                                 int64_t dx, int64_t dy, uint64_t now_time_us)
{
	if (newest_now == 0)
		return 0;
	if (prev_took > newest_now || newest_now - prev_took >= RING_SIZE - 4)
		return newest_at_entry <= newest_now ? newest_at_entry : newest_now;

	const int64_t base_x = ring[prev_took % RING_SIZE].sum_x;
	const int64_t base_y = ring[prev_took % RING_SIZE].sum_y;

	if (dx == 0 && dy == 0)
	{
		// If no new hardware reports arrived in the last 2 ms, DirectInput definitely drained
		// everything up to newest_at_entry (e.g. after alt-tab or menu resume).
		if (newest_at_entry > prev_took && now_time_us >= ring[newest_at_entry % RING_SIZE].us + 2000)
			return newest_at_entry;
		return prev_took;
	}

	const uint64_t limit = std::min(newest_now, prev_took + 512);
	uint64_t best = 0;
	int64_t best_err = INT64_MAX;
	for (uint64_t r = prev_took + 1; r <= limit; ++r)
	{
		const int64_t rx = ring[r % RING_SIZE].sum_x - base_x;
		const int64_t ry = ring[r % RING_SIZE].sum_y - base_y;
		if (rx == dx && ry == dy)
			return r;  // Exact match!
		const int64_t err = std::llabs(rx - dx) + std::llabs(ry - dy);
		if (err < best_err)
		{
			best_err = err;
			best = r;
		}
	}

	// Allow tiny 1-2 count discrepancy (e.g. concurrent packet split), else re-anchor cleanly.
	if (best != 0 && best_err <= 2)
		return best;
	return newest_at_entry <= newest_now ? newest_at_entry : newest_now;
}

// Minimal COM/DirectInput8 definitions so we don't depend on legacy dinput.h SDK quirks.
static constexpr DWORD DI8_VERSION = 0x0800;
static constexpr DWORD DI8_DEVTYPE_MOUSE = 0x12;  // DI8DEVTYPE_MOUSE in DirectInput 8
static constexpr DWORD DI7_DEVTYPE_MOUSE = 2;     // legacy DIDEVTYPE_MOUSE
static constexpr DWORD DI8_OFS_X = 0;
static constexpr DWORD DI8_OFS_Y = 4;
static constexpr DWORD DI8_GDD_PEEK = 0x00000001;

// IID_IDirectInput8A: {BF798030-483A-4DA2-AA99-5D64ED369700}
static const GUID kIID_IDirectInput8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
// IID_IDirectInput8W: {BF798031-483A-4DA2-AA99-5D64ED369700}
static const GUID kIID_IDirectInput8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
// GUID_SysMouse: {6F1D2B60-D5A0-11CF-BFC7-444553540000}
static const GUID kGUID_SysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

struct DIDeviceObjectData
{
	DWORD dwOfs;
	DWORD dwData;
	DWORD dwTimeStamp;
	DWORD dwSequence;
	UINT_PTR uAppData;
};

struct DIMouseState
{
	LONG lX;
	LONG lY;
	LONG lZ;
	BYTE rgbButtons[4];
};

struct DIMouseState2
{
	LONG lX;
	LONG lY;
	LONG lZ;
	BYTE rgbButtons[8];
};

struct DIDevCaps
{
	DWORD dwSize;
	DWORD dwFlags;
	DWORD dwDevType;
	DWORD dwAxes;
	DWORD dwButtons;
	DWORD dwPOVs;
	DWORD dwFFSamplePeriod;
	DWORD dwFFMinTimeResolution;
	DWORD dwFirmwareRevision;
	DWORD dwHardwareRevision;
	DWORD dwFFDriverVersion;
};
static_assert(sizeof(DIDevCaps) == 44, "DIDEVCAPS size");

using DirectInput8CreateFn = HRESULT(WINAPI *)(HINSTANCE, DWORD, REFIID, LPVOID *, IUnknown *);
using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE *)(void *, REFGUID, void **, IUnknown *);
using ReleaseFn = ULONG(STDMETHODCALLTYPE *)(void *);
using GetCapabilitiesFn = HRESULT(STDMETHODCALLTYPE *)(void *, DIDevCaps *);
using GetDeviceStateFn = HRESULT(STDMETHODCALLTYPE *)(void *, DWORD, LPVOID);
using GetDeviceDataFn = HRESULT(STDMETHODCALLTYPE *)(void *, DWORD, DIDeviceObjectData *, LPDWORD, DWORD);

inline bool is_mouse_device(void *device)
{
	if (!device)
		return false;
	void **vtbl = *reinterpret_cast<void ***>(device);
	if (!vtbl || !vtbl[3])
		return false;
	DIDevCaps caps = {};
	caps.dwSize = sizeof(caps);
	const auto get_caps = reinterpret_cast<GetCapabilitiesFn>(vtbl[3]);
	if (FAILED(get_caps(device, &caps)))
		return false;
	const DWORD dev_type = caps.dwDevType & 0xFFu;
	return dev_type == DI8_DEVTYPE_MOUSE || dev_type == DI7_DEVTYPE_MOUSE;
}

}  // namespace cry_input
