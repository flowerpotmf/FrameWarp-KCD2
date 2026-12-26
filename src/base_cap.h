#pragma once

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>

// Adapted from chasmlol/reflex2-framewarp-reshade (MIT).
// Rates are in hundredths of a base frame per second. 0 bypasses the limiter.
namespace base_cap
{
inline int rate(float fps)
{
	return std::isfinite(fps) && fps >= 10 && fps <= 500 ? static_cast<int>(std::lround(fps * 100.0)) : 0;
}

struct Schedule
{
	int rate = 0;
	int64_t due = 0, remainder = 0, reflex_at = 0;
	uint32_t token = 0;
	bool started = false, saw_reflex = false;

	bool begin(uint32_t id, bool reflex, int target, int64_t now, int64_t hz)
	{
		if (reflex)
		{
			reflex_at = now;
			saw_reflex = true;
		}
		else if (saw_reflex && now - reflex_at < hz / 4)
			return false;
		if (started && id == token)
			return false;
		if (!started || rate != target)
		{
			due = now;
			remainder = 0;
		}
		started = true;
		token = id;
		rate = target;
		return true;
	}

	void finish(int64_t released, int64_t hz)
	{
		if (released - due > hz / 10000)
			due = released;
		remainder += hz * 100;
		due += remainder / rate;
		remainder %= rate;
	}
};

inline int64_t ticks()
{
	LARGE_INTEGER value;
	QueryPerformanceCounter(&value);
	return value.QuadPart;
}

class Wait
{
	HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, SYNCHRONIZE | TIMER_MODIFY_STATE);
	double guard_us = 500;

public:
	Wait() = default;
	Wait(const Wait &) = delete;
	Wait &operator=(const Wait &) = delete;
	~Wait() { if (timer) CloseHandle(timer); }

	int64_t until(int64_t due, int64_t now, int64_t hz)
	{
		if (now >= due)
			return now;
		const int64_t guard = static_cast<int64_t>(guard_us * hz / 1e6);
		if (due - now > guard)
		{
			const int64_t sleep = due - now - guard;
			LARGE_INTEGER relative;
			relative.QuadPart = -std::max<int64_t>(1, sleep * 10000000 / hz);
			if (timer && SetWaitableTimer(timer, &relative, 0, nullptr, nullptr, FALSE) &&
				WaitForSingleObject(timer, 120) == WAIT_OBJECT_0)
			{
				now = ticks();
				const double late_us = (now - (due - guard)) * 1e6 / hz;
				guard_us = std::clamp(std::max(guard_us * 0.995, late_us + 100), 200.0, 900.0);
			}
			else
			{
				now = ticks();
				if (due - now >= hz / 1000)
					Sleep(static_cast<DWORD>((due - now) * 1000 / hz));
				now = ticks();
			}
		}
		while (now < due)
		{
			YieldProcessor();
			now = ticks();
		}
		return now;
	}
};

class Limiter
{
	std::atomic_flag busy = ATOMIC_FLAG_INIT;
	Schedule schedule;
	std::optional<Wait> timer;
	int64_t since = 0, waited = 0;
	unsigned intervals = 0, overruns = 0;

	void frame(uint32_t id, bool reflex, int fps, int64_t hz)
	{
		if (!timer)
			timer.emplace();
		const int64_t now = ticks();
		const bool reset = schedule.rate != fps;
		if (!schedule.begin(id, reflex, fps, now, hz))
			return;
		const int64_t released = timer->until(schedule.due, now, hz);
		if (reset)
			measured.store(-1);
		else
		{
			waited += released - now;
			++intervals;
			if (now > schedule.due + hz / 10000)
				++overruns;
		}
		schedule.finish(released, hz);
		if (!reset && released - since < hz)
			return;
		if (intervals && !reset)
		{
			via_reflex.store(reflex);
			late.store(overruns);
			mean_wait_us.store(static_cast<int>(waited * 1e6 / hz / intervals));
			measured.store(static_cast<int>(std::lround(intervals * 100.0 * hz / (released - since))));
		}
		since = released;
		waited = intervals = overruns = 0;
	}

public:
	std::atomic<int> target{0};
	std::atomic<int> measured{0}, mean_wait_us{0};
	std::atomic<unsigned> late{0};
	std::atomic<bool> via_reflex{false};

	void pace(uint32_t id, bool reflex, int64_t hz)
	{
		const int fps = target.load(std::memory_order_relaxed);
		if (!fps && !measured.load(std::memory_order_relaxed))
			return;
		if (busy.test_and_set(std::memory_order_acquire))
			return;
		if (fps)
			frame(id, reflex, fps, hz);
		else
		{
			schedule = {};
			measured.store(0);
		}
		busy.clear(std::memory_order_release);
	}
};
}
