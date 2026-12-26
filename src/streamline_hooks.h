#pragma once
// MinHook-based dynamic interception for NVIDIA Streamline 2.14.x loaded at runtime
// by KCD2 - Native DLSS Frame Generation (KCD2FrameGeneration\runtime\sl.interposer.dll).
//
// Unlike Cyberpunk 2077 (where Cyberpunk2077.exe statically imports sl.interposer.dll),
// KCD2FrameGeneration.dll dynamically LoadLibraryExW + GetProcAddress'es sl.interposer.dll
// and caches function pointers internally. Inline hooking via MinHook ensures every call
// passes through FrameWarp regardless of DLL load order, including:
//   - slSetConstants
//   - slSetTagForFrame (primary in KCD2FrameGeneration) & slSetTag (fallback)
//   - slEvaluateFeature
//   - slSetD3DDevice
//   - slGetFeatureFunction + direct inline hooks on slDLSSGSetOptions, slDLSSGGetState,
//     slPCLSetMarker, slReflexSetMarker, slReflexSleep (even if cached before AddonInit).

#include <windows.h>
#include <MinHook.h>
#include <sl_consts.h>
#include <sl_core_types.h>
#include <sl_core_api.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <atomic>
#include <mutex>
#include <unordered_set>

namespace sl_hooks
{
struct Callbacks
{
	PFun_slSetConstants *on_set_constants = nullptr;
	PFun_slSetTagForFrame *on_set_tag_for_frame = nullptr;
	PFun_slSetTag *on_set_tag = nullptr;
	PFun_slEvaluateFeature *on_evaluate_feature = nullptr;
	PFun_slGetFeatureFunction *on_get_feature_function = nullptr;
	PFun_slSetD3DDevice *on_set_d3d_device = nullptr;
	PFun_slIsFeatureSupported *on_is_feature_supported = nullptr;
	PFun_slIsFeatureLoaded *on_is_feature_loaded = nullptr;
	PFun_slSetFeatureLoaded *on_set_feature_loaded = nullptr;

	PFun_slDLSSGSetOptions *on_dlssg_set_options = nullptr;
	PFun_slDLSSGGetState *on_dlssg_get_state = nullptr;
	PFun_slPCLSetMarker *on_pcl_set_marker = nullptr;
	PFun_slReflexSleep *on_reflex_sleep = nullptr;
	using SetReflexMarkerFn = sl::Result(uint32_t, const sl::FrameToken &);
	SetReflexMarkerFn *on_reflex_set_marker = nullptr;
};

struct Originals
{
	PFun_slSetConstants *set_constants = nullptr;
	PFun_slSetTagForFrame *set_tag_for_frame = nullptr;
	PFun_slSetTag *set_tag = nullptr;
	PFun_slEvaluateFeature *evaluate_feature = nullptr;
	PFun_slGetFeatureFunction *get_feature_function = nullptr;
	PFun_slSetD3DDevice *set_d3d_device = nullptr;
	PFun_slIsFeatureSupported *is_feature_supported = nullptr;
	PFun_slIsFeatureLoaded *is_feature_loaded = nullptr;
	PFun_slSetFeatureLoaded *set_feature_loaded = nullptr;
	PFun_slGetNativeInterface *get_native_interface = nullptr;

	PFun_slDLSSGSetOptions *dlssg_set_options = nullptr;
	PFun_slDLSSGGetState *dlssg_get_state = nullptr;
	PFun_slPCLSetMarker *pcl_set_marker = nullptr;
	PFun_slReflexSleep *reflex_sleep = nullptr;
	Callbacks::SetReflexMarkerFn *reflex_set_marker = nullptr;
};

inline std::mutex g_hook_mutex;
inline std::unordered_set<void *> g_hooked_addrs;
inline std::atomic<bool> g_interposer_hooked{false};
inline std::atomic<bool> g_features_probed{false};
inline Callbacks g_cb;
inline Originals g_orig;

inline bool install_inline_hook(void *target, void *detour, void **original)
{
	if (!target || !detour || !original)
		return false;
	std::lock_guard<std::mutex> lock(g_hook_mutex);
	if (g_hooked_addrs.count(target) != 0)
		return true;
	void *trampoline = nullptr;
	const MH_STATUS st = MH_CreateHook(target, detour, &trampoline);
	if (st != MH_OK && st != MH_ERROR_ALREADY_CREATED)
		return false;
	if (trampoline != nullptr)
		*original = trampoline;
	if (MH_EnableHook(target) != MH_OK)
		return false;
	g_hooked_addrs.insert(target);
	return true;
}

inline void hook_feature_ptr(sl::Feature feature, const char *name, void *fn)
{
	if (!name || !fn)
		return;
	if (feature == sl::kFeatureDLSS_G && strcmp(name, "slDLSSGSetOptions") == 0 && g_cb.on_dlssg_set_options)
		install_inline_hook(fn, reinterpret_cast<void *>(g_cb.on_dlssg_set_options), reinterpret_cast<void **>(&g_orig.dlssg_set_options));
	else if (feature == sl::kFeatureDLSS_G && strcmp(name, "slDLSSGGetState") == 0 && g_cb.on_dlssg_get_state)
		install_inline_hook(fn, reinterpret_cast<void *>(g_cb.on_dlssg_get_state), reinterpret_cast<void **>(&g_orig.dlssg_get_state));
	else if (feature == sl::kFeaturePCL && strcmp(name, "slPCLSetMarker") == 0 && g_cb.on_pcl_set_marker)
		install_inline_hook(fn, reinterpret_cast<void *>(g_cb.on_pcl_set_marker), reinterpret_cast<void **>(&g_orig.pcl_set_marker));
	else if (feature == sl::kFeatureReflex && strcmp(name, "slReflexSleep") == 0 && g_cb.on_reflex_sleep)
		install_inline_hook(fn, reinterpret_cast<void *>(g_cb.on_reflex_sleep), reinterpret_cast<void **>(&g_orig.reflex_sleep));
	else if (feature == sl::kFeatureReflex && strcmp(name, "slReflexSetMarker") == 0 && g_cb.on_reflex_set_marker)
		install_inline_hook(fn, reinterpret_cast<void *>(g_cb.on_reflex_set_marker), reinterpret_cast<void **>(&g_orig.reflex_set_marker));
}

// Query already-loaded Streamline features (for when KCD2FrameGeneration resolved
// feature functions before AddonInit hooked slGetFeatureFunction).
inline void probe_loaded_features()
{
	if (!g_orig.get_feature_function)
		return;
	const struct
	{
		sl::Feature feature;
		const char *name;
	} queries[] = {
		{sl::kFeatureDLSS_G, "slDLSSGSetOptions"},
		{sl::kFeatureDLSS_G, "slDLSSGGetState"},
		{sl::kFeaturePCL, "slPCLSetMarker"},
		{sl::kFeatureReflex, "slReflexSleep"},
		{sl::kFeatureReflex, "slReflexSetMarker"},
	};
	int hooked = 0;
	for (const auto &q : queries)
	{
		void *fn = nullptr;
		if (g_orig.get_feature_function(q.feature, q.name, fn) == sl::Result::eOk && fn != nullptr)
		{
			hook_feature_ptr(q.feature, q.name, fn);
			hooked++;
		}
	}
	if (hooked >= 3)
		g_features_probed.store(true, std::memory_order_release);
}

// Attempt to hook sl.interposer.dll if loaded in the process. Safe to call repeatedly.
// Returns true once sl.interposer.dll exports are hooked.
template <class LogFn>
inline bool try_hook_interposer(LogFn &&log_fn)
{
	if (g_interposer_hooked.load(std::memory_order_acquire))
		return true;
	HMODULE sl_mod = GetModuleHandleW(L"sl.interposer.dll");
	if (!sl_mod)
		return false;

	bool expected = false;
	if (!g_interposer_hooked.compare_exchange_strong(expected, true))
		return true;

	const struct
	{
		const char *name;
		void *detour;
		void **orig;
	} exports[] = {
		{"slSetConstants", reinterpret_cast<void *>(g_cb.on_set_constants), reinterpret_cast<void **>(&g_orig.set_constants)},
		{"slSetTagForFrame", reinterpret_cast<void *>(g_cb.on_set_tag_for_frame), reinterpret_cast<void **>(&g_orig.set_tag_for_frame)},
		{"slSetTag", reinterpret_cast<void *>(g_cb.on_set_tag), reinterpret_cast<void **>(&g_orig.set_tag)},
		{"slEvaluateFeature", reinterpret_cast<void *>(g_cb.on_evaluate_feature), reinterpret_cast<void **>(&g_orig.evaluate_feature)},
		{"slGetFeatureFunction", reinterpret_cast<void *>(g_cb.on_get_feature_function), reinterpret_cast<void **>(&g_orig.get_feature_function)},
		{"slSetD3DDevice", reinterpret_cast<void *>(g_cb.on_set_d3d_device), reinterpret_cast<void **>(&g_orig.set_d3d_device)},
		{"slIsFeatureSupported", reinterpret_cast<void *>(g_cb.on_is_feature_supported), reinterpret_cast<void **>(&g_orig.is_feature_supported)},
		{"slIsFeatureLoaded", reinterpret_cast<void *>(g_cb.on_is_feature_loaded), reinterpret_cast<void **>(&g_orig.is_feature_loaded)},
		{"slSetFeatureLoaded", reinterpret_cast<void *>(g_cb.on_set_feature_loaded), reinterpret_cast<void **>(&g_orig.set_feature_loaded)},
	};
	int count = 0;
	for (const auto &e : exports)
	{
		if (!e.detour)
			continue;
		void *proc = reinterpret_cast<void *>(GetProcAddress(sl_mod, e.name));
		if (proc && install_inline_hook(proc, e.detour, e.orig))
			count++;
	}
	g_orig.get_native_interface = reinterpret_cast<PFun_slGetNativeInterface *>(GetProcAddress(sl_mod, "slGetNativeInterface"));
	log_fn("Frame Warp KCD2: hooked %d Streamline exports in sl.interposer.dll", count);
	probe_loaded_features();
	return count > 0;
}

}  // namespace sl_hooks
