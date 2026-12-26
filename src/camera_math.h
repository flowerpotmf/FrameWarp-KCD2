#pragma once
// Camera and projection math for CryEngine (KCD2) and NVIDIA Streamline / Latewarp.
//
// Key CryEngine convention verified from KCD2FrameGeneration.dll:
//   - World space: Right-handed Z-up (+Z = up).
//   - View space:  Right-handed (+X = right, +Y = up, -Z = forward), so
//                  cameraViewToClip[11] == -1.0f (clip.w = -view.z = +distance).
//   - Depth:       Reversed-Z (depthInverted == true; near -> 1.0, far -> 0.0).
//
// All helpers auto-adapt to view_to_clip[11] (+1 or -1) so both right-handed
// (CryEngine) and left-handed (D3D) projection matrices work identically.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace kcd2_math
{
struct Vec3
{
	double x = 0.0, y = 0.0, z = 0.0;
};

struct Axes
{
	Vec3 right, up, fwd;
};

inline Vec3 vec(const float *v)
{
	return {static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2])};
}

inline double dot(const Vec3 &a, const Vec3 &b)
{
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline Vec3 sub(const Vec3 &a, const Vec3 &b)
{
	return {a.x - b.x, a.y - b.y, a.z - b.z};
}

inline double norm(const Vec3 &v)
{
	return std::sqrt(dot(v, v));
}

// View-space Z sign derived directly from the Streamline row-major projection matrix:
//   clip.w = view.z * P[11] + P[15].
//   Right-handed (CryEngine): P[11] < 0 -> z_sign = -1 (view.z = -dot(p, fwd), clip.w = +d).
//   Left-handed (D3D):        P[11] > 0 -> z_sign = +1 (view.z = +dot(p, fwd), clip.w = +d).
inline float z_sign_of(const float view_to_clip[16])
{
	return view_to_clip[11] < 0.0f ? -1.0f : 1.0f;
}

inline bool valid_perspective(const float view_to_clip[16])
{
	return std::fabs(std::fabs(view_to_clip[11]) - 1.0f) < 0.05f &&
	       std::fabs(view_to_clip[15]) < 0.05f &&
	       std::isfinite(view_to_clip[0]) && std::isfinite(view_to_clip[5]) &&
	       std::fabs(view_to_clip[5]) > 1e-4f;
}

// Device depth (NDC Z) for a point at forward distance `dist` (> 0) along camera forward:
//   view = (0, 0, z_sign * dist, 1)
//   clip.z = z_sign * dist * P[10] + P[14]
//   clip.w = z_sign * dist * P[11] = dist * |P[11]|
//   ndc.z  = (z_sign * P[10] + P[14] / dist) / |P[11]|
inline float depth_at_distance(const float view_to_clip[16], float dist)
{
	const float z_sign = z_sign_of(view_to_clip);
	const float abs_w = std::fabs(view_to_clip[11]);
	const float denom = abs_w > 1e-4f ? abs_w : 1.0f;
	return (z_sign * view_to_clip[10] + view_to_clip[14] / dist) / denom;
}

inline Axes partway(const Axes &a, const Axes &b, double part)
{
	const double rest = 1.0 - part;
	const auto unit = [](const Vec3 &v) {
		const double length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
		return length > 1e-12 ? Vec3{v.x / length, v.y / length, v.z / length} : Vec3{0.0, 1.0, 0.0};
	};
	const auto less = [](const Vec3 &v, const Vec3 &along) {
		const double by = dot(v, along);
		return Vec3{v.x - along.x * by, v.y - along.y * by, v.z - along.z * by};
	};
	const auto mix = [&](const Vec3 &u, const Vec3 &v) {
		return Vec3{u.x * rest + v.x * part, u.y * rest + v.y * part, u.z * rest + v.z * part};
	};
	Axes mid;
	mid.fwd = unit(mix(a.fwd, b.fwd));
	mid.right = unit(less(mix(a.right, b.right), mid.fwd));
	mid.up = unit(less(less(mix(a.up, b.up), mid.fwd), mid.right));
	return mid;
}

// Rotate camera by `heading` around world up (+Z in CryEngine) and `pitch` around camera right.
inline Axes turned(const Axes &a, double heading, double pitch)
{
	const double c = std::cos(heading), s = std::sin(heading);
	const auto about_up = [&](const Vec3 &v) { return Vec3{v.x * c - v.y * s, v.x * s + v.y * c, v.z}; };
	const Vec3 right = about_up(a.right), up = about_up(a.up), fwd = about_up(a.fwd);
	const double cp = std::cos(pitch), sp = std::sin(pitch);
	return {
		right,
		{up.x * cp - fwd.x * sp, up.y * cp - fwd.y * sp, up.z * cp - fwd.z * sp},
		{fwd.x * cp + up.x * sp, fwd.y * cp + up.y * sp, fwd.z * cp + up.z * sp}
	};
}

inline double heading_of(const Vec3 &fwd)
{
	return std::atan2(fwd.y, fwd.x);
}

inline double pitch_of(const Vec3 &fwd)
{
	return std::asin(std::clamp(fwd.z, -1.0, 1.0));
}

inline double wrapped(double angle)
{
	constexpr double pi = 3.14159265358979323846;
	while (angle > pi)
		angle -= 2.0 * pi;
	while (angle < -pi)
		angle += 2.0 * pi;
	return angle;
}

inline double between(const Vec3 &a, const Vec3 &b)
{
	return std::acos(std::clamp(dot(a, b), -1.0, 1.0));
}

// Row-major, row-vector WorldToView matrix for a camera at the origin:
//   view = world * W2V = (dot(world, right), dot(world, up), z_sign * dot(world, fwd), 1)
inline void world_to_view(const Axes &a, float z_sign, float out[16])
{
	const float m[16] = {
		static_cast<float>(a.right.x), static_cast<float>(a.up.x), static_cast<float>(a.fwd.x * z_sign), 0.0f,
		static_cast<float>(a.right.y), static_cast<float>(a.up.y), static_cast<float>(a.fwd.y * z_sign), 0.0f,
		static_cast<float>(a.right.z), static_cast<float>(a.up.z), static_cast<float>(a.fwd.z * z_sign), 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f
	};
	std::memcpy(out, m, sizeof(m));
}

// Same for a camera positioned at `at` relative to the world origin.
inline void world_to_view_at(const Axes &a, float z_sign, const double at[3], float out[16])
{
	world_to_view(a, z_sign, out);
	out[12] = static_cast<float>(-(at[0] * a.right.x + at[1] * a.right.y + at[2] * a.right.z));
	out[13] = static_cast<float>(-(at[0] * a.up.x    + at[1] * a.up.y    + at[2] * a.up.z));
	out[14] = static_cast<float>(-(at[0] * a.fwd.x   + at[1] * a.fwd.y   + at[2] * a.fwd.z) * z_sign);
}

inline bool stepped(const double from[3], const double to[3], double out[3])
{
	const double step[3] = {to[0] - from[0], to[1] - from[1], to[2] - from[2]};
	const double far_off = std::sqrt(step[0] * step[0] + step[1] * step[1] + step[2] * step[2]);
	const bool is = far_off > 1e-4 && far_off < 1.0;
	for (int i = 0; i < 3; i++)
		out[i] = is ? step[i] : 0.0;
	return is;
}

// Smoothly soft-clamp a (yaw, pitch) rotation vector so fast flicks never expose
// huge un-inpaintable screen borders or trigger a jarring cut-to-zero snap.
inline void soft_clamp_turn(double &yaw, double &pitch, double max_rad)
{
	if (max_rad <= 0.0)
		return;
	const double mag = std::hypot(yaw, pitch);
	if (mag <= 1e-7)
		return;
	const double clamped = max_rad * std::tanh(mag / max_rad);
	const double scale = clamped / mag;
	yaw *= scale;
	pitch *= scale;
}

// Smoothly soft-clamp the ACTUAL spherical warp angle between `from` (rendered/interpolated
// camera on screen) and `target` (desired aimed camera) via geodesic SLERP.
// Guarantees `between(from.fwd, result.fwd) == max_rad * tanh(theta / max_rad) <= max_rad`
// on both real frames and 2x/3x/4x generated frames, with zero gimbal lock.
inline Axes clamp_warp_target(const Axes &from, const Axes &target, double max_rad)
{
	if (max_rad <= 0.0)
		return target;
	const double theta = between(from.fwd, target.fwd);
	if (theta <= 1e-7)
		return target;
	const double clamped = max_rad * std::tanh(theta / max_rad);
	const double frac = clamped / theta;
	const double sin_t = std::sin(theta);
	const auto unit = [](const Vec3 &v) {
		const double len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
		return len > 1e-12 ? Vec3{v.x / len, v.y / len, v.z / len} : Vec3{0.0, 1.0, 0.0};
	};
	const auto less = [](const Vec3 &v, const Vec3 &along) {
		const double by = dot(v, along);
		return Vec3{v.x - along.x * by, v.y - along.y * by, v.z - along.z * by};
	};
	const double wa = sin_t > 1e-6 ? std::sin((1.0 - frac) * theta) / sin_t : (1.0 - frac);
	const double wb = sin_t > 1e-6 ? std::sin(frac * theta) / sin_t : frac;
	const auto mix = [&](const Vec3 &u, const Vec3 &v) {
		return Vec3{u.x * wa + v.x * wb, u.y * wa + v.y * wb, u.z * wa + v.z * wb};
	};
	Axes out;
	out.fwd = unit(mix(from.fwd, target.fwd));
	out.right = unit(less(mix(from.right, target.right), out.fwd));
	out.up = unit(less(less(mix(from.up, target.up), out.fwd), out.right));
	return out;
}

// Losslessly normalize a right-handed (CryEngine, P[11] < 0) WorldToView + ViewToClip pair
// into standard D3D12 left-handed form (P[11] > 0) via S = diag(1, 1, -1, 1):
//   (W2V * S) * (S * P) == W2V * P (bit-identical clip space and MatrixBuffer),
// while ensuring nvngx_latewarp.dll sees standard LH projection parameters (P[11] = +1).
inline void to_left_handed_matrices(float w2v[16], float proj[16])
{
	if (proj[11] >= 0.0f)
		return;
	w2v[2] = -w2v[2];
	w2v[6] = -w2v[6];
	w2v[10] = -w2v[10];
	w2v[14] = -w2v[14];
	proj[8] = -proj[8];
	proj[9] = -proj[9];
	proj[10] = -proj[10];
	proj[11] = -proj[11];
}

// Exact BT.709 linear scRGB (1.0 = 80 nits) <-> BT.2020 ST.2084 PQ [0, 1] (1.0 = 10,000 nits)
// reference helpers (mirrored in HLSL compute passes for RenoDX FP16 HDR <-> Latewarp R10G10B10A2).
inline void scrgb_to_pq2020(const float in709[3], float out_pq[3])
{
	const float r2020 = 0.6274039f * in709[0] + 0.3292830f * in709[1] + 0.0433131f * in709[2];
	const float g2020 = 0.0690973f * in709[0] + 0.9195404f * in709[1] + 0.0113623f * in709[2];
	const float b2020 = 0.0163914f * in709[0] + 0.0880133f * in709[1] + 0.8955953f * in709[2];
	const float c2020[3] = {r2020, g2020, b2020};
	constexpr double m1 = 2610.0 / 16384.0;
	constexpr double m2 = 2523.0 / 4096.0 * 128.0;
	constexpr double c1 = 3424.0 / 4096.0;
	constexpr double c2 = 2413.0 / 4096.0 * 32.0;
	constexpr double c3 = 2392.0 / 4096.0 * 32.0;
	for (int i = 0; i < 3; ++i)
	{
		const double y = std::clamp(static_cast<double>(c2020[i]) * (80.0 / 10000.0), 0.0, 1.0);
		const double ym1 = std::pow(y, m1);
		out_pq[i] = static_cast<float>(std::pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2));
	}
}

inline void pq2020_to_scrgb(const float in_pq[3], float out709[3])
{
	constexpr double m1 = 2610.0 / 16384.0;
	constexpr double m2 = 2523.0 / 4096.0 * 128.0;
	constexpr double c1 = 3424.0 / 4096.0;
	constexpr double c2 = 2413.0 / 4096.0 * 32.0;
	constexpr double c3 = 2392.0 / 4096.0 * 32.0;
	double c2020[3] = {};
	for (int i = 0; i < 3; ++i)
	{
		const double p = std::pow(std::clamp(static_cast<double>(in_pq[i]), 0.0, 1.0), 1.0 / m2);
		const double num = std::max(p - c1, 0.0);
		const double den = std::max(c2 - c3 * p, 1e-6);
		c2020[i] = std::pow(num / den, 1.0 / m1) * (10000.0 / 80.0);
	}
	out709[0] = static_cast<float>( 1.6604910 * c2020[0] - 0.5876411 * c2020[1] - 0.0728499 * c2020[2]);
	out709[1] = static_cast<float>(-0.1245505 * c2020[0] + 1.1328999 * c2020[1] - 0.0083494 * c2020[2]);
	out709[2] = static_cast<float>(-0.0181508 * c2020[0] - 0.1005789 * c2020[1] + 1.1187297 * c2020[2]);
}

// Standard IEEE 802.3 CRC32 matching RenoDX's shader bytecode hash (compute_crc32).
inline uint32_t crc32(const void *data, size_t size)
{
	const auto *bytes = static_cast<const uint8_t *>(data);
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < size; ++i)
	{
		crc ^= static_cast<uint32_t>(bytes[i]);
		for (int bit = 0; bit < 8; ++bit)
			crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
	}
	return ~crc;
}

// Constant overscan zoom scale for optional edge crop (0% -> 1.0, 2.5% -> ~0.9756).
inline float overscan_crop_scale(float crop_pct)
{
	const float pct = std::clamp(crop_pct, 0.0f, 15.0f);
	return 1.0f / (1.0f + pct * 0.01f);
}

// Vertical FOV (degrees) to set in KCD2 so that `crop_pct` overscan crop produces
// 0.0% net zoom (exact same framing as `desired_vfov_deg` with no crop).
inline double matched_overscan_fov_deg(double desired_vfov_deg, float crop_pct)
{
	constexpr double deg2rad = 3.14159265358979323846 / 180.0;
	const double s = 1.0 + static_cast<double>(std::clamp(crop_pct, 0.0f, 15.0f)) * 0.01;
	return 2.0 * std::atan(std::tan(desired_vfov_deg * 0.5 * deg2rad) * s) / deg2rad;
}

// Live crop scale when CryEngine FOV is auto-compensated on the fly:
// Tracks the ratio tan(base_vfov / 2) / tan(actual_vfov / 2) clamped to [overscan_crop_scale(crop_pct), 1.0].
// This guarantees 0.0% net zoom during gameplay, zero zoom jump during KCD2's cl_fovBlendTime ramp,
// zero accidental cropping during narrow cutscenes/bow zoom, and preserves horse-dash FOV widening.
inline float live_overscan_crop_scale(double base_vfov_deg, double actual_vfov_rad, float crop_pct)
{
	const float min_scale = overscan_crop_scale(crop_pct);
	if (min_scale >= 0.9999f || base_vfov_deg < 30.0 || base_vfov_deg > 130.0 ||
		actual_vfov_rad < 0.2 || actual_vfov_rad > 2.8)
		return 1.0f;
	constexpr double deg2rad = 3.14159265358979323846 / 180.0;
	const double t_base = std::tan(base_vfov_deg * 0.5 * deg2rad);
	const double t_act = std::tan(actual_vfov_rad * 0.5);
	if (t_act <= 1e-6)
		return 1.0f;
	return static_cast<float>(std::clamp(t_base / t_act, static_cast<double>(min_scale), 1.0));
}

// C1-continuous monotonic peripheral edge cushion (mirrored in CLEAN_WARP_SOURCE):
// Keeps the central 64-86% of the frame 100% rigid (exact slope = 1.0, 0% zoom),
// and smoothly eases any edge overflow [1 - W, 1 + ov_hi] -> [1 - W, 1.0] (and symmetrically
// on the low edge) with unit slope at the boundary and strictly positive slope to the edge.
inline double elastic_cushion_1d(double u, double ov_lo, double ov_hi)
{
	double res = u;
	const double ohi = std::clamp(ov_hi, 0.0, 0.24);
	const double olo = std::clamp(ov_lo, 0.0, 0.24);
	if (ohi > 1e-5)
	{
		const double w = std::clamp(ohi * 4.5, 0.14, 0.36);
		const double s0 = 1.0 - w;
		if (res > s0)
		{
			const double t = std::clamp((res - s0) / (w + ohi), 0.0, 1.0);
			res = s0 + (w + ohi) * t - ohi * t * t;
		}
	}
	if (olo > 1e-5)
	{
		const double w = std::clamp(olo * 4.5, 0.14, 0.36);
		if (res < w)
		{
			const double t = std::clamp((w - res) / (w + olo), 0.0, 1.0);
			res = w - ((w + olo) * t - olo * t * t);
		}
	}
	return res;
}
}  // namespace kcd2_math
