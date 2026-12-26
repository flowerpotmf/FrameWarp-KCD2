#pragma once

#include "camera_math.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

// Patch-resilient CryEngine FOV CVar bridge for Kingdom Come: Deliverance II (WHGame.dll).
// Dynamically locates gEnv->pConsole and IConsole::GetCVar via in-memory PE XREF scan of
// "cl_fov" in WHGame.dll (no hardcoded RVAs), then live-compensates `cl_fov` and
// `r_DrawNearFoV` on the main game simulation thread whenever overscan crop is active so
// the visible framing stays at 0.0% net zoom with 0% edge blur. Automatically restores
// the user's original FOV whenever FrameWarp is toggled OFF, overscan is set to 0%, or
// the game exits.
namespace cry_fov
{
using LogFn = void (*)(const char *fmt, ...);

class Controller
{
public:
	// Call on the main game simulation thread (e.g. eSimulationStart).
	void update(bool want_active, float crop_pct, LogFn log_fn)
	{
		const bool need = want_active && crop_pct >= 0.1f;
		if (!m_tried)
		{
			if (!need)
				return;
			m_tried = true;
			m_resolved = resolve(log_fn);
			m_available.store(m_resolved, std::memory_order_release);
		}
		if (!m_resolved || !m_pconsole_slot)
			return;

		void *console = nullptr;
		if (!safe_read_ptr(m_pconsole_slot, console) || !console)
			return;

		void *cvar_fov = safe_get_cvar(console, m_get_cvar_voff, "cl_fov");
		if (!cvar_fov)
			return;
		float cur_fov = 0.0f;
		if (!safe_get_float(cvar_fov, cur_fov) || !std::isfinite(cur_fov) || cur_fov < 35.0f || cur_fov > 130.0f)
			return;

		void *cvar_near = safe_get_cvar(console, m_get_cvar_voff, "r_DrawNearFoV");
		float cur_near = 0.0f;
		const bool has_near = cvar_near != nullptr && safe_get_float(cvar_near, cur_near) &&
			std::isfinite(cur_near) && cur_near >= 30.0f && cur_near <= 130.0f;

		if (need)
		{
			if (!m_applied)
			{
				m_base_fov = cur_fov;
				m_base_near = has_near ? cur_near : 0.0f;
				m_has_base_near = has_near;
			}
			else
			{
				// Detect if the user changed KCD2's in-game FOV slider externally.
				if (std::fabs(cur_fov - m_applied_fov) > 0.15f && cur_fov >= 45.0f && cur_fov <= 110.0f)
					m_base_fov = cur_fov;
				if (has_near && m_has_base_near && std::fabs(cur_near - m_applied_near) > 0.15f &&
					cur_near >= 35.0f && cur_near <= 110.0f)
					m_base_near = cur_near;
			}

			const float target_fov = static_cast<float>(std::clamp(
				kcd2_math::matched_overscan_fov_deg(static_cast<double>(m_base_fov), crop_pct), 45.0, 120.0));
			if (!m_applied || std::fabs(target_fov - m_applied_fov) > 0.02f || std::fabs(cur_fov - target_fov) > 0.15f)
			{
				if (safe_set_float(cvar_fov, target_fov))
					m_applied_fov = target_fov;
			}

			if (has_near && m_has_base_near)
			{
				const float target_near = static_cast<float>(std::clamp(
					kcd2_math::matched_overscan_fov_deg(static_cast<double>(m_base_near), crop_pct), 40.0, 115.0));
				if (!m_applied || std::fabs(target_near - m_applied_near) > 0.02f || std::fabs(cur_near - target_near) > 0.15f)
				{
					if (safe_set_float(cvar_near, target_near))
						m_applied_near = target_near;
				}
			}

			if (!m_applied && log_fn)
				log_fn("Frame Warp KCD2: Auto-FOV overscan active (cl_fov %.2f -> %.2f deg, near %.2f -> %.2f deg for %.1f%% crop)",
					m_base_fov, m_applied_fov, m_base_near, m_applied_near, crop_pct);
			m_applied = true;
			m_base_fov_atomic.store(m_base_fov, std::memory_order_relaxed);
			m_applied_fov_atomic.store(m_applied_fov, std::memory_order_relaxed);
			m_applied_atomic.store(true, std::memory_order_release);
		}
		else if (m_applied)
		{
			restore_now(console, log_fn);
		}
	}

	// Safe restore on AddonUninit / shutdown.
	void restore_on_exit(LogFn log_fn = nullptr)
	{
		if (!m_applied || !m_resolved || !m_pconsole_slot)
			return;
		void *console = nullptr;
		if (!safe_read_ptr(m_pconsole_slot, console) || !console)
			return;
		restore_now(console, log_fn);
	}

	bool available() const { return m_available.load(std::memory_order_acquire); }
	bool is_applied() const { return m_applied_atomic.load(std::memory_order_acquire); }
	float base_vfov_deg() const { return m_base_fov_atomic.load(std::memory_order_relaxed); }
	float applied_vfov_deg() const { return m_applied_fov_atomic.load(std::memory_order_relaxed); }

private:
	static bool safe_read_ptr(void *const *addr, void *&out)
	{
		__try
		{
			out = *addr;
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			out = nullptr;
			return false;
		}
	}

	static void *safe_get_cvar(void *console, uint32_t voff, const char *name)
	{
		__try
		{
			auto *vtbl = *reinterpret_cast<uint8_t **>(console);
			if (!vtbl)
				return nullptr;
			using GetCVarFn = void *(*)(void *, const char *);
			auto fn = *reinterpret_cast<GetCVarFn *>(vtbl + voff);
			return fn ? fn(console, name) : nullptr;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return nullptr;
		}
	}

	static bool safe_get_float(void *cvar, float &out)
	{
		__try
		{
			auto *vtbl = *reinterpret_cast<uint8_t **>(cvar);
			if (!vtbl)
				return false;
			using GetFValFn = float (*)(void *);
			auto fn = *reinterpret_cast<GetFValFn *>(vtbl + 0x20);
			if (!fn)
				return false;
			out = fn(cvar);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	static bool safe_set_float(void *cvar, float val)
	{
		__try
		{
			auto *vtbl = *reinterpret_cast<uint8_t **>(cvar);
			if (!vtbl)
				return false;
			using SetFloatFn = void (*)(void *, float);
			auto fn = *reinterpret_cast<SetFloatFn *>(vtbl + 0x40);
			if (!fn)
				return false;
			fn(cvar, val);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	void restore_now(void *console, LogFn log_fn)
	{
		void *cvar_fov = safe_get_cvar(console, m_get_cvar_voff, "cl_fov");
		if (cvar_fov)
		{
			float cur = 0.0f;
			if (safe_get_float(cvar_fov, cur) && std::fabs(cur - m_applied_fov) <= 0.35f)
				safe_set_float(cvar_fov, m_base_fov);
		}
		if (m_has_base_near)
		{
			void *cvar_near = safe_get_cvar(console, m_get_cvar_voff, "r_DrawNearFoV");
			float cur_n = 0.0f;
			if (cvar_near && safe_get_float(cvar_near, cur_n) && std::fabs(cur_n - m_applied_near) <= 0.35f)
				safe_set_float(cvar_near, m_base_near);
		}
		if (log_fn)
			log_fn("Frame Warp KCD2: Auto-FOV overscan restored cl_fov to %.2f deg", m_base_fov);
		m_applied = false;
		m_applied_atomic.store(false, std::memory_order_release);
	}

	bool resolve(LogFn log_fn)
	{
		HMODULE mod = GetModuleHandleW(L"WHGame.dll");
		if (!mod)
		{
			if (log_fn)
				log_fn("Frame Warp KCD2: Auto-FOV unavailable (WHGame.dll not loaded)");
			return false;
		}

		const auto *base = reinterpret_cast<const uint8_t *>(mod);
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
			return false;
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE)
			return false;

		const auto *sec = IMAGE_FIRST_SECTION(nt);
		const uint8_t *text_ptr = nullptr, *rdata_ptr = nullptr;
		size_t text_sz = 0, rdata_sz = 0;
		for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
		{
			if (std::memcmp(sec[i].Name, ".text", 5) == 0 && sec[i].Name[5] == '\0')
			{
				text_ptr = base + sec[i].VirtualAddress;
				text_sz = sec[i].Misc.VirtualSize;
			}
			else if (std::memcmp(sec[i].Name, ".rdata", 6) == 0 && sec[i].Name[6] == '\0')
			{
				rdata_ptr = base + sec[i].VirtualAddress;
				rdata_sz = sec[i].Misc.VirtualSize;
			}
		}
		if (!text_ptr || !rdata_ptr || text_sz < 64 || rdata_sz < 64)
			return false;

		// Locate exact null-delimited "cl_fov" string in .rdata
		const uint8_t *str_addr = nullptr;
		constexpr const char kNeedle[] = "cl_fov";
		for (size_t i = 1; i + sizeof(kNeedle) < rdata_sz; ++i)
		{
			if (rdata_ptr[i - 1] == 0 && std::memcmp(rdata_ptr + i, kNeedle, sizeof(kNeedle)) == 0)
			{
				str_addr = rdata_ptr + i;
				break;
			}
		}
		if (!str_addr)
		{
			if (log_fn)
				log_fn("Frame Warp KCD2: Auto-FOV unavailable ('cl_fov' string not found in WHGame.dll)");
			return false;
		}

		// Find `lea rdx, [rip + disp32]` -> "cl_fov" paired with `mov rcx, [rip + disp32]` (gEnv->pConsole)
		// and `mov rax, [rcx]; call [rax + voff32]` (IConsole::GetCVar).
		for (size_t i = 0; i + 7 <= text_sz; ++i)
		{
			if (text_ptr[i] != 0x48 || text_ptr[i + 1] != 0x8D || text_ptr[i + 2] != 0x15)
				continue;
			int32_t disp = 0;
			std::memcpy(&disp, text_ptr + i + 3, 4);
			if (text_ptr + i + 7 + disp != str_addr)
				continue;

			const size_t lo = i > 32 ? i - 32 : 0;
			const size_t hi = std::min(text_sz - 16, i + 32);
			for (size_t j = lo; j <= hi; ++j)
			{
				if (text_ptr[j] != 0x48 || text_ptr[j + 1] != 0x8B || text_ptr[j + 2] != 0x0D)
					continue;
				int32_t pdisp = 0;
				std::memcpy(&pdisp, text_ptr + j + 3, 4);
				auto *slot = reinterpret_cast<void *const *>(text_ptr + j + 7 + pdisp);

				// Look within next 24 bytes for `48 8B 01 FF 90 <voff32>`
				const size_t khi = std::min(text_sz - 9, j + 24);
				for (size_t k = j + 7; k <= khi; ++k)
				{
					if (text_ptr[k] == 0x48 && text_ptr[k + 1] == 0x8B && text_ptr[k + 2] == 0x01 &&
						text_ptr[k + 3] == 0xFF && text_ptr[k + 4] == 0x90)
					{
						uint32_t voff = 0;
						std::memcpy(&voff, text_ptr + k + 5, 4);
						if (voff < 0x20 || voff > 0x400 || (voff & 7u) != 0u)
							continue;
						void *console = nullptr;
						if (!safe_read_ptr(slot, console) || !console)
							continue;
						void *cvar = safe_get_cvar(console, voff, "cl_fov");
						float val = 0.0f;
						if (cvar && safe_get_float(cvar, val) && std::isfinite(val) && val >= 35.0f && val <= 130.0f)
						{
							m_pconsole_slot = slot;
							m_get_cvar_voff = voff;
							if (log_fn)
								log_fn("Frame Warp KCD2: CryEngine FOV bridge resolved (GetCVar +0x%X, cl_fov=%.2f deg)", voff, val);
							return true;
						}
					}
				}
			}
		}

		if (log_fn)
			log_fn("Frame Warp KCD2: Auto-FOV unavailable (CryEngine IConsole pattern not matched)");
		return false;
	}

	bool m_tried = false;
	bool m_resolved = false;
	bool m_applied = false;
	bool m_has_base_near = false;
	void *const *m_pconsole_slot = nullptr;
	uint32_t m_get_cvar_voff = 0xB8;
	float m_base_fov = 65.0f;
	float m_applied_fov = 65.0f;
	float m_base_near = 60.0f;
	float m_applied_near = 60.0f;
	std::atomic<bool> m_available{false};
	std::atomic<bool> m_applied_atomic{false};
	std::atomic<float> m_base_fov_atomic{65.0f};
	std::atomic<float> m_applied_fov_atomic{65.0f};
};
}  // namespace cry_fov
