// Unit tests for CryEngine (KCD2) camera projection math, Latewarp matrix construction,
// DirectInput8 <-> Raw Input report matching, and frame pacing helpers.

#include "camera_math.h"
#include "cryengine_input.h"
#include "latewarp.h"
#include "base_cap.h"
#include "pc_latency.h"
#include "spaced_2x.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Latewarp.cpp calls logf(); provide a simple stderr logger for standalone tests.
void logf(const char *fmt, ...)
{
	(void)fmt;
}

static int g_failures = 0;

#define CHECK(cond, msg)                                                                  \
	do                                                                                    \
	{                                                                                     \
		if (!(cond))                                                                      \
		{                                                                                 \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));       \
			++g_failures;                                                                 \
		}                                                                                 \
	} while (0)

#define CHECK_NEAR(a, b, eps, msg)                                                        \
	do                                                                                    \
	{                                                                                     \
		const double _da = static_cast<double>(a);                                        \
		const double _db = static_cast<double>(b);                                        \
		if (std::fabs(_da - _db) > (eps))                                                 \
		{                                                                                 \
			std::fprintf(stderr, "FAIL [%s:%d]: %s (got %.6f, expected %.6f, diff %.6f)\n", \
			             __FILE__, __LINE__, (msg), _da, _db, std::fabs(_da - _db));      \
			++g_failures;                                                                 \
		}                                                                                 \
	} while (0)

static void mul_row_vec4(const float v[4], const float m[16], float out[4])
{
	for (int c = 0; c < 4; ++c)
		out[c] = v[0] * m[0 * 4 + c] + v[1] * m[1 * 4 + c] + v[2] * m[2 * 4 + c] + v[3] * m[3 * 4 + c];
}

static void mul_mat4(const float a[16], const float b[16], float out[16])
{
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c)
		{
			float s = 0.0f;
			for (int k = 0; k < 4; ++k)
				s += a[r * 4 + k] * b[k * 4 + c];
			out[r * 4 + c] = s;
		}
}

static void make_reversed_z_proj(float fov_y_rad, float aspect, float z_near, float z_far, bool right_handed, float out[16])
{
	std::memset(out, 0, sizeof(float) * 16);
	const float f = 1.0f / std::tan(fov_y_rad * 0.5f);
	out[0] = f / aspect;
	out[5] = f;
	if (right_handed)
	{
		// CryEngine: view.z = -dist, clip.w = -view.z = +dist
		out[11] = -1.0f;
		if (z_far <= 0.0f)
		{
			out[10] = 0.0f;
			out[14] = z_near;
		}
		else
		{
			out[10] = z_near / (z_far - z_near);
			out[14] = (z_near * z_far) / (z_far - z_near);
		}
	}
	else
	{
		// D3D LH: view.z = +dist, clip.w = +view.z = +dist
		out[11] = +1.0f;
		if (z_far <= 0.0f)
		{
			out[10] = 0.0f;
			out[14] = z_near;
		}
		else
		{
			out[10] = -z_near / (z_far - z_near);
			out[14] = (z_near * z_far) / (z_far - z_near);
		}
	}
}

static void test_reprojection(bool right_handed, float z_far, const char *label)
{
	float proj[16] = {};
	const float z_near = 0.25f;
	make_reversed_z_proj(1.22173f /* 70 deg */, 16.0f / 9.0f, z_near, z_far, right_handed, proj);

	CHECK(kcd2_math::valid_perspective(proj), label);
	CHECK_NEAR(kcd2_math::z_sign_of(proj), right_handed ? -1.0f : +1.0f, 1e-6, label);
	CHECK_NEAR(kcd2_math::depth_at_distance(proj, z_near), 1.0f, 1e-5, label);
	if (z_far > 0.0f)
		CHECK_NEAR(kcd2_math::depth_at_distance(proj, z_far), 0.0f, 1e-5, label);
	else
		CHECK_NEAR(kcd2_math::depth_at_distance(proj, 0.75f), z_near / 0.75f, 1e-5, label);

	// CryEngine Z-up camera base pose (facing NE, +Z up)
	kcd2_math::Axes rendered;
	rendered.fwd = {0.6, 0.8, 0.0};
	rendered.right = {0.8, -0.6, 0.0};
	rendered.up = {0.0, 0.0, 1.0};

	// Target pose rotated +5 deg yaw, -3 deg pitch, and stepped slightly in world space
	const kcd2_math::Axes target = kcd2_math::turned(rendered, 0.087266, -0.052360);
	const double step[3] = {0.07, -0.03, 0.015};

	const float z_sign = kcd2_math::z_sign_of(proj);
	float r_w2v[16] = {}, t_w2v[16] = {};
	kcd2_math::world_to_view(rendered, z_sign, r_w2v);
	kcd2_math::world_to_view_at(target, z_sign, step, t_w2v);

	float mbuf[32] = {};
	Latewarp::buildMatrixBuffer(mbuf, t_w2v, proj, r_w2v, proj);

	// Verify M * M^-1 == Identity
	float prod[16] = {};
	mul_mat4(mbuf, mbuf + 16, prod);
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c)
			CHECK_NEAR(prod[r * 4 + c], (r == c) ? 1.0f : 0.0f, 1e-4, "M * M^-1 identity");

	// Reproject world points at several depths and screen offsets from target NDC -> rendered NDC
	const double dists[] = {0.75, 2.5, 12.0, 150.0};
	const double lat_x[] = {-0.25, 0.0, 0.30};
	const double lat_y[] = {-0.15, 0.20};

	float r_w2c[16] = {}, t_w2c[16] = {};
	mul_mat4(r_w2v, proj, r_w2c);
	mul_mat4(t_w2v, proj, t_w2c);

	for (double d : dists)
	{
		for (double lx : lat_x)
		{
			for (double ly : lat_y)
			{
				const float world[4] = {
					static_cast<float>(rendered.fwd.x * d + rendered.right.x * (lx * d) + rendered.up.x * (ly * d)),
					static_cast<float>(rendered.fwd.y * d + rendered.right.y * (lx * d) + rendered.up.y * (ly * d)),
					static_cast<float>(rendered.fwd.z * d + rendered.right.z * (lx * d) + rendered.up.z * (ly * d)),
					1.0f,
				};
				float clip_r[4] = {}, clip_t[4] = {};
				mul_row_vec4(world, r_w2c, clip_r);
				mul_row_vec4(world, t_w2c, clip_t);
				CHECK(clip_r[3] > 0.0f, "rendered clip.w must be positive");
				CHECK(clip_t[3] > 0.0f, "target clip.w must be positive");

				const float ndc_r[3] = {clip_r[0] / clip_r[3], clip_r[1] / clip_r[3], clip_r[2] / clip_r[3]};
				const float ndc_t[4] = {clip_t[0] / clip_t[3], clip_t[1] / clip_t[3], clip_t[2] / clip_t[3], 1.0f};

				// Also verify center-axis depth matches depth_at_distance
				if (lx == 0.0 && ly == 0.0)
					CHECK_NEAR(ndc_r[2], kcd2_math::depth_at_distance(proj, static_cast<float>(d)), 1e-5,
					           "center depth_at_distance");

				// Apply M (target NDC -> rendered clip)
				float warped[4] = {};
				mul_row_vec4(ndc_t, mbuf, warped);
				CHECK(warped[3] > 0.0f, "warped clip.w positive");
				CHECK_NEAR(warped[0] / warped[3], ndc_r[0], 1e-4, "reprojected NDC x");
				CHECK_NEAR(warped[1] / warped[3], ndc_r[1], 1e-4, "reprojected NDC y");
				CHECK_NEAR(warped[2] / warped[3], ndc_r[2], 1e-4, "reprojected NDC z");
			}
		}
	}
}

static void test_input_matching()
{
	static cry_input::Arrived ring[cry_input::RING_SIZE] = {};
	// Populate 10 synthetic Raw Input mouse packets (1ms apart)
	const int64_t dx_seq[10] = {2, 3, 5, 4, 1, 0, -3, -4, 6, 2};
	const int64_t dy_seq[10] = {-1, 0, -2, -1, 1, 2, 1, 0, -3, -1};
	int64_t sx = 0, sy = 0;
	for (uint64_t i = 1; i <= 10; ++i)
	{
		sx += dx_seq[i - 1];
		sy += dy_seq[i - 1];
		ring[i] = {sx, sy, 10000 + i * 1000};
	}

	// 1. Multi-packet exact match: game drained packets 1..4 (sum dx=14, dy=-4) while 1..6 had arrived
	const uint64_t m1 = cry_input::match_raw_report(ring, 0, 5, 6, 14, -4, 17000);
	CHECK(m1 == 4, "exact multi-packet match should return index 4");

	// 2. Subsequent exact match: game drained packets 5..8 (sum dx=-6, dy=4) while 1..10 had arrived
	const uint64_t m2 = cry_input::match_raw_report(ring, m1, 9, 10, -6, 4, 21000);
	CHECK(m2 == 8, "subsequent match should return index 8");

	// 3. Zero delta while recent report (<2ms) is in flight should hold prev_took
	const uint64_t m3 = cry_input::match_raw_report(ring, m2, 9, 10, 0, 0, 19500);
	CHECK(m3 == 8, "zero delta within 2ms should hold prev_took");

	// 4. Zero delta after >2ms quiet should catch up to newest_at_entry
	const uint64_t m4 = cry_input::match_raw_report(ring, m2, 9, 10, 0, 0, 25000);
	CHECK(m4 == 9, "zero delta after >2ms quiet should catch up to newest_at_entry");

	// 5. Small 1-count tolerance should still match closest report
	const uint64_t m5 = cry_input::match_raw_report(ring, 0, 5, 6, 15, -4, 17000);
	CHECK(m5 == 4, "1-count jitter should match index 4");

	// 6. Large discrepancy re-anchors cleanly to newest_at_entry
	const uint64_t m6 = cry_input::match_raw_report(ring, 0, 5, 6, 999, -999, 17000);
	CHECK(m6 == 5, "large discrepancy should re-anchor to newest_at_entry");

	// 7. Ring wraparound across RING_SIZE boundary
	const uint64_t base = cry_input::RING_SIZE - 2;
	ring[base % cry_input::RING_SIZE] = {1000, -500, 100000};
	ring[(base + 1) % cry_input::RING_SIZE] = {1005, -497, 101000};
	ring[(base + 2) % cry_input::RING_SIZE] = {1012, -490, 102000};
	ring[(base + 3) % cry_input::RING_SIZE] = {1012, -490, 103000};
	const uint64_t m7 = cry_input::match_raw_report(ring, base, base + 2, base + 3, 12, 10, 104000);
	CHECK(m7 == base + 2, "ring wraparound should match across RING_SIZE boundary");
	static_assert(cry_input::DI8_DEVTYPE_MOUSE == 0x12, "DI8DEVTYPE_MOUSE must be 0x12");
}

static void test_pacing_helpers()
{
	// base_cap::Schedule: target 60.00 fps (rate = 6000) at 10 MHz QPC frequency
	const int64_t hz = 10000000;
	const int target = base_cap::rate(60.0f);
	CHECK(target == 6000, "base_cap::rate(60.0f) should be 6000");

	base_cap::Schedule cap;
	CHECK(cap.begin(1, true, target, 1000000, hz), "first reflex frame should begin");
	CHECK(cap.due == 1000000, "first frame due should equal now");
	cap.finish(1000000, hz);
	// Next frame due ~166666 ticks (16.667 ms) later
	CHECK_NEAR(cap.due - 1000000, hz / 60.0, 2.0, "second frame due should be +1/60s");
	// Duplicate frame token should be ignored
	CHECK(!cap.begin(1, true, target, 1050000, hz), "duplicate token should not re-begin");
	// Non-reflex call within 250ms of reflex should be suppressed
	CHECK(!cap.begin(2, false, target, 1100000, hz), "non-reflex fallback suppressed when reflex active");
	// Next reflex frame should begin
	CHECK(cap.begin(2, true, target, 1100000, hz), "next reflex token should begin");

	// spaced_2x::Tracker: alternating 2x cadence (two presents per frame index, 8ms apart)
	spaced_2x::Tracker tr;
	spaced_2x::Picture last_gen{}, last_real{};
	for (uint32_t i = 1; i <= 8; ++i)
	{
		const uint64_t t = 100000 + static_cast<uint64_t>(i) * 16000;
		last_gen = tr.observe(i, t);
		last_real = tr.observe(i, t + 8000);
	}
	CHECK(last_gen.active && last_gen.step == 0, "spaced_2x first present of pair should be midpoint (step 0)");
	CHECK(last_real.active && last_real.step == 1, "spaced_2x second present of pair should be real (step 1)");

	// pc_latency::Tracker: verify GPU completion & display flip latency measurement
	pc_latency::Tracker pcl;
	pcl.reset(0, 10000);
	const uint64_t arrivals[5] = {0, 11000, 21000, 31000, 41000};
	auto motion = [&](uint64_t r) -> uint64_t { return r < 5 ? arrivals[r] : 0; };

	// Present 3 frames; Tracker queues pending items starting from the 2nd present (signals 11 & 12)
	pcl.present(true, 1, 10, 100, 15000);
	pcl.present(true, 2, 11, 101, 25000);
	pcl.present(true, 3, 12, 102, 35000);
	pcl.observe(101, 23000, 40000,
		[](uint64_t sig) -> uint64_t { return sig == 11 ? 1 : (sig == 12 ? 2 : 0); },
		[](uint64_t sig) -> uint64_t { return sig == 11 ? 23000 : (sig == 12 ? 33000 : 0); },
		motion);
	const auto reading = pcl.sample(45000);
	CHECK(reading.us > 0, "pc_latency sample should produce positive latency");
	CHECK_NEAR(reading.us, 12000.0, 10.0, "pc_latency should measure ~12000 us");
}

static void test_hdr_pq_and_soft_clamp()
{
	// Test scRGB (BT.709 linear, 1.0 = 80 nits) <-> BT.2020 ST.2084 PQ round-trip
	const float samples[][3] = {
		{0.01f, 0.01f, 0.01f},    // 0.8 nits darks
		{1.0f, 1.0f, 1.0f},       // 80 nits SDR white
		{2.5375f, 2.5375f, 2.5375f}, // 203 nits RenoDX UI white
		{17.5625f, 17.5625f, 17.5625f}, // 1405 nits peak HDR
		{4.0f, 0.5f, 0.1f},       // saturated HDR orange/red
		{0.2f, 3.0f, 0.4f},       // saturated HDR green
		{0.1f, 0.3f, 5.0f},       // saturated HDR blue
	};
	for (const auto &s : samples)
	{
		float pq[3] = {}, back[3] = {};
		kcd2_math::scrgb_to_pq2020(s, pq);
		for (int c = 0; c < 3; ++c)
			CHECK(pq[c] >= 0.0f && pq[c] <= 1.0f, "PQ output must be in [0, 1]");
		kcd2_math::pq2020_to_scrgb(pq, back);
		for (int c = 0; c < 3; ++c)
			CHECK_NEAR(back[c], s[c], std::max(0.005f, s[c] * 0.002f), "scRGB <-> PQ round-trip");
	}

	// Test soft_clamp_turn: small angles nearly untouched, large angles bounded by max_rad
	const double max_rad = 6.0 * (3.14159265358979323846 / 180.0);
	double y1 = 1.0 * (3.14159265358979323846 / 180.0), p1 = 0.0;
	kcd2_math::soft_clamp_turn(y1, p1, max_rad);
	CHECK_NEAR(y1 * (180.0 / 3.14159265358979323846), 0.991, 0.02, "small turn nearly 1:1");

	double y2 = 30.0 * (3.14159265358979323846 / 180.0), p2 = -10.0 * (3.14159265358979323846 / 180.0);
	kcd2_math::soft_clamp_turn(y2, p2, max_rad);
	const double mag_deg = std::hypot(y2, p2) * (180.0 / 3.14159265358979323846);
	CHECK(mag_deg > 5.9 && mag_deg <= 6.0001, "large flick smoothly bounded to max_deg");

	// Test clamp_warp_target on 4x FG generated frame: before->frame = 10 deg, frame->target = 8 deg (18 deg total)
	const double deg2rad = 3.14159265358979323846 / 180.0;
	kcd2_math::Axes base_ax = {{0.8, -0.6, 0.0}, {0.0, 0.0, 1.0}, {0.6, 0.8, 0.0}};
	const kcd2_math::Axes frame_ax = kcd2_math::turned(base_ax, 10.0 * deg2rad, 2.0 * deg2rad);
	const kcd2_math::Axes drawn_fg = kcd2_math::partway(base_ax, frame_ax, 0.25);
	const kcd2_math::Axes raw_target = kcd2_math::turned(frame_ax, 8.0 * deg2rad, 1.5 * deg2rad);
	const kcd2_math::Axes clamped_fg = kcd2_math::clamp_warp_target(drawn_fg, raw_target, 3.5 * deg2rad);
	const double fg_angle_deg = kcd2_math::between(drawn_fg.fwd, clamped_fg.fwd) / deg2rad;
	CHECK(fg_angle_deg > 3.4 && fg_angle_deg <= 3.5001, "FG true warp angle bounded to 3.5 deg");
	CHECK_NEAR(kcd2_math::dot(clamped_fg.fwd, clamped_fg.right), 0.0, 1e-6, "clamped axes orthogonal fwd/right");
	CHECK_NEAR(kcd2_math::dot(clamped_fg.fwd, clamped_fg.up), 0.0, 1e-6, "clamped axes orthogonal fwd/up");

	// Test RH -> LH matrix normalization invariance
	float proj_rh[16] = {}, proj_lh[16] = {};
	make_reversed_z_proj(1.101f, 16.0f / 9.0f, 0.05f, 5000.0f, true, proj_rh);
	float w2v_r_rh[16] = {}, w2v_t_rh[16] = {}, w2v_r_lh[16] = {}, w2v_t_lh[16] = {};
	kcd2_math::world_to_view(base_ax, -1.0f, w2v_r_rh);
	kcd2_math::world_to_view(frame_ax, -1.0f, w2v_t_rh);
	std::memcpy(w2v_r_lh, w2v_r_rh, sizeof(w2v_r_lh));
	std::memcpy(w2v_t_lh, w2v_t_rh, sizeof(w2v_t_lh));
	std::memcpy(proj_lh, proj_rh, sizeof(proj_lh));
	float proj_lh_t[16] = {};
	std::memcpy(proj_lh_t, proj_rh, sizeof(proj_lh_t));
	kcd2_math::to_left_handed_matrices(w2v_r_lh, proj_lh);
	kcd2_math::to_left_handed_matrices(w2v_t_lh, proj_lh_t);
	CHECK_NEAR(proj_lh[11], 1.0f, 1e-6, "normalized LH P[11] must be +1");
	CHECK_NEAR(proj_lh[10], -proj_rh[10], 1e-6, "normalized LH P[10] flipped");
	float mb_rh[32] = {}, mb_lh[32] = {};
	Latewarp::buildMatrixBuffer(mb_rh, w2v_t_rh, proj_rh, w2v_r_rh, proj_rh);
	Latewarp::buildMatrixBuffer(mb_lh, w2v_t_lh, proj_lh_t, w2v_r_lh, proj_lh);
	for (int i = 0; i < 32; ++i)
		CHECK_NEAR(mb_rh[i], mb_lh[i], 1e-5, "RH vs LH normalized MatrixBuffer identical");
}

// The clean warp shader relies on a rotation-only reprojection being independent of depth:
// the same output pixel must map to the same source pixel for any depth value.
static void test_rotation_homography_depth_independent()
{
	const double deg2rad = 3.14159265358979323846 / 180.0;
	for (int pass = 0; pass < 2; ++pass)
	{
		float proj[16] = {};
		make_reversed_z_proj(1.101f, 16.0f / 9.0f, 0.05f, pass == 0 ? 0.0f : 5000.0f, true, proj);
		kcd2_math::Axes rendered = {{0.8, -0.6, 0.0}, {0.0, 0.0, 1.0}, {0.6, 0.8, 0.0}};
		const kcd2_math::Axes target = kcd2_math::turned(rendered, 2.5 * deg2rad, -1.2 * deg2rad);
		float w2v_r[16] = {}, w2v_t[16] = {}, mb[32] = {};
		kcd2_math::world_to_view(rendered, -1.0f, w2v_r);
		kcd2_math::world_to_view(target, -1.0f, w2v_t);
		kcd2_math::to_left_handed_matrices(w2v_r, proj);
		float proj_t[16] = {};
		make_reversed_z_proj(1.101f, 16.0f / 9.0f, 0.05f, pass == 0 ? 0.0f : 5000.0f, true, proj_t);
		kcd2_math::to_left_handed_matrices(w2v_t, proj_t);
		Latewarp::buildMatrixBuffer(mb, w2v_t, proj_t, w2v_r, proj);
		const float xs[] = {-0.95f, -0.3f, 0.0f, 0.45f, 0.98f};
		const float ys[] = {-0.9f, 0.0f, 0.7f};
		const float zs[] = {0.001f, 0.0667f, 0.5f, 0.95f};
		for (float x : xs)
			for (float y : ys)
			{
				float ref[4] = {}, v0[4] = {x, y, zs[0], 1.0f};
				mul_row_vec4(v0, mb, ref);
				for (float z : zs)
				{
					float out[4] = {}, v[4] = {x, y, z, 1.0f};
					mul_row_vec4(v, mb, out);
					CHECK(out[3] > 0.0f, "rotation homography w positive");
					CHECK_NEAR(out[0] / out[3], ref[0] / ref[3], 2e-4, "rotation warp x independent of depth");
					CHECK_NEAR(out[1] / out[3], ref[1] / ref[3], 2e-4, "rotation warp y independent of depth");
				}
			}
	}
}

static void test_draw_ahead_zero_drift()
{
	// Synthetic 1000 Hz Raw Input stream: 20 ms steady pan at 1000 cnt/s (1 cnt/ms), then sudden stop
	static cry_input::Arrived ring[cry_input::RING_SIZE] = {};
	int64_t sx = 0;
	for (uint64_t ms = 1; ms <= 30; ++ms)
	{
		sx += 1;
		ring[ms] = {sx, 0, ms * 1000};
	}
	double vx = 0.0, vy = 0.0;
	cry_input::estimate_raw_velocity(ring, 30, 30500, vx, vy, 8000);
	CHECK_NEAR(vx * 1e6, 1000.0, 20.0, "steady pan velocity ~1000 cnt/s");
	CHECK_NEAR(vy * 1e6, 0.0, 1.0, "steady pan vy ~0");

	// After 15 ms pause, velocity must drop to 0 immediately
	cry_input::estimate_raw_velocity(ring, 30, 46000, vx, vy, 8000);
	CHECK_NEAR(vx, 0.0, 1e-9, "stopped mouse velocity must be 0");

	// Verify DrawAheadTracker zero-drift invariant across start -> steady pan -> reverse -> stop
	cry_input::DrawAheadTracker tr;
	int64_t total_raw_x = 0, total_delivered_x = 0;
	const int64_t raw_steps[] = {10, 20, 20, 20, -15, -20, 0, 0};
	const double leads[] = {15.0, 35.0, 35.0, 35.0, -25.0, -30.0, 0.0, 0.0};
	for (int i = 0; i < 8; ++i)
	{
		int64_t out_x = 0, out_y = 0;
		tr.step(raw_steps[i], 0, leads[i], 0.0, true, false, out_x, out_y);
		total_raw_x += raw_steps[i];
		total_delivered_x += out_x;
		// Invariant: total_delivered - total_raw == tr.injected_x on EVERY frame!
		CHECK(total_delivered_x - total_raw_x == tr.injected_x, "DrawAhead exact invariant on every frame");
	}
	CHECK(tr.injected_x == 0, "injected returns to 0 when stopped");
	CHECK(total_delivered_x == total_raw_x, "zero cumulative drift after stop");

	// Verify hard_reset (menu open) does NOT kick cursor backward
	int64_t out_x = 0, out_y = 0;
	tr.step(20, 0, 40.0, 0.0, true, false, out_x, out_y);
	CHECK(tr.injected_x == 40, "lead injected before menu");
	tr.step(3, 0, 0.0, 0.0, false, true, out_x, out_y);
	CHECK(out_x == 3 && tr.injected_x == 0, "hard_reset passes raw delta cleanly with zero kick");
}

static void test_crc32_and_overscan_crop()
{
	// Standard IEEE 802.3 CRC32 check vector (matches RenoDX's compute_crc32 for shader bytecode hashing)
	const char *check_vec = "123456789";
	CHECK(kcd2_math::crc32(check_vec, 9) == 0xCBF43926u, "IEEE 802.3 CRC32 check vector");
	CHECK(kcd2_math::crc32("", 0) == 0x00000000u, "empty buffer CRC32 must be 0");

	// Overscan crop scale: 0% -> 1.0, 3.5% -> ~0.9662, 4.0% keeps a 1.0 deg horizontal turn 100% inside [-1, 1] NDC
	CHECK_NEAR(kcd2_math::overscan_crop_scale(0.0f), 1.0f, 1e-6, "0% crop scale is 1.0");
	CHECK_NEAR(kcd2_math::matched_overscan_fov_deg(75.0, 0.0f), 75.0, 1e-6, "0% crop needs +0 deg FOV");
	{
		// Verify matched_overscan_fov_deg cancels overscan_crop_scale to exact 0.0% net zoom!
		constexpr double deg2rad = 3.14159265358979323846 / 180.0;
		const double render_fov = kcd2_math::matched_overscan_fov_deg(75.0, 6.0f);
		const double effective_tan = std::tan(render_fov * 0.5 * deg2rad) * kcd2_math::overscan_crop_scale(6.0f);
		CHECK_NEAR(effective_tan, std::tan(75.0 * 0.5 * deg2rad), 1e-6, "matched overscan FOV gives 0% net zoom");
	}
	const float cs25 = kcd2_math::overscan_crop_scale(2.5f);
	const float cs40 = kcd2_math::overscan_crop_scale(4.0f);
	CHECK_NEAR(cs25, 1.0f / 1.025f, 1e-6, "2.5% crop scale");
	CHECK_NEAR(cs40, 1.0f / 1.040f, 1e-6, "4.0% crop scale");

	const double deg2rad = 3.14159265358979323846 / 180.0;
	float proj[16] = {};
	make_reversed_z_proj(1.101f, 16.0f / 9.0f, 0.05f, 0.0f, true, proj);
	kcd2_math::Axes rendered = {{0.8, -0.6, 0.0}, {0.0, 0.0, 1.0}, {0.6, 0.8, 0.0}};
	const kcd2_math::Axes target = kcd2_math::turned(rendered, 1.0 * deg2rad, 0.0);
	float w2v_r[16] = {}, w2v_t[16] = {}, mb[32] = {};
	kcd2_math::world_to_view(rendered, -1.0f, w2v_r);
	kcd2_math::world_to_view(target, -1.0f, w2v_t);
	kcd2_math::to_left_handed_matrices(w2v_r, proj);
	float proj_t[16] = {};
	make_reversed_z_proj(1.101f, 16.0f / 9.0f, 0.05f, 0.0f, true, proj_t);
	kcd2_math::to_left_handed_matrices(w2v_t, proj_t);
	Latewarp::buildMatrixBuffer(mb, w2v_t, proj_t, w2v_r, proj);

	// At 96 deg HFOV, 4.0% overscan crop keeps a full 1.0 deg turn 100% inside the rendered frame on both edges
	for (float edge_ndc : {-1.0f, 1.0f})
	{
		float v[4] = {edge_ndc * cs40, 0.0f, 0.001f, 1.0f}, out[4] = {};
		mul_row_vec4(v, mb, out);
		const float src_ndc_x = out[0] / out[3];
		CHECK(src_ndc_x >= -1.0f && src_ndc_x <= 1.0f, "4.0% crop keeps 1.0 deg turn completely inside rendered frame");
	}
	// Verify two-step temporal history reprojection:
	//   mul(mul(v_target, to_drawn), drawn_to_hist) == mul(v_target, to_hist)
	// This guarantees CLEAN_WARP_SOURCE's late-aimed `to_drawn` chained with Present-time `drawn_to_hist`
	// hits the exact pixel in history frames when current frame overshoots (stops/reversals).
	{
		const kcd2_math::Axes hist_ax = kcd2_math::turned(rendered, -2.2 * deg2rad, 0.7 * deg2rad);
		const kcd2_math::Axes drawn_ax = rendered;
		const kcd2_math::Axes aim_ax = kcd2_math::turned(rendered, -3.0 * deg2rad, 0.4 * deg2rad);
		float w_h[16], w_d[16], w_a[16], p_h[16], p_d[16], p_a[16];
		kcd2_math::world_to_view(hist_ax, -1.0f, w_h);
		kcd2_math::world_to_view(drawn_ax, -1.0f, w_d);
		kcd2_math::world_to_view(aim_ax, -1.0f, w_a);
		make_reversed_z_proj(1.101f, 16.0f / 9.0f, 0.05f, 0.0f, true, p_h);
		std::memcpy(p_d, p_h, sizeof(p_d));
		std::memcpy(p_a, p_h, sizeof(p_a));
		kcd2_math::to_left_handed_matrices(w_h, p_h);
		kcd2_math::to_left_handed_matrices(w_d, p_d);
		kcd2_math::to_left_handed_matrices(w_a, p_a);

		float to_drawn[32], drawn_to_hist[32], direct_to_hist[32];
		Latewarp::buildMatrixBuffer(to_drawn, w_a, p_a, w_d, p_d);
		Latewarp::buildMatrixBuffer(drawn_to_hist, w_d, p_d, w_h, p_h);
		Latewarp::buildMatrixBuffer(direct_to_hist, w_a, p_a, w_h, p_h);

		for (float x : {-0.98f, -0.5f, 0.0f, 0.8f})
			for (float y : {-0.8f, 0.0f, 0.6f})
			{
				float v[4] = {x, y, 0.001f, 1.0f};
				float c[4] = {}, h_chain[4] = {}, h_dir[4] = {};
				mul_row_vec4(v, to_drawn, c);
				mul_row_vec4(c, drawn_to_hist, h_chain);
				mul_row_vec4(v, direct_to_hist, h_dir);
				CHECK(h_chain[3] > 0.0f && h_dir[3] > 0.0f, "history clip w positive");
				CHECK_NEAR(h_chain[0] / h_chain[3], h_dir[0] / h_dir[3], 1e-4, "chained history x matches direct");
				CHECK_NEAR(h_chain[1] / h_chain[3], h_dir[1] / h_dir[3], 1e-4, "chained history y matches direct");
			}
	}

	// Verify C1 elastic peripheral edge cushion (0% zoom, zero seam, strictly monotonic, exact endpoints)
	{
		// Identity when overflow == 0
		for (double u : {0.0, 0.15, 0.5, 0.85, 1.0})
			CHECK_NEAR(kcd2_math::elastic_cushion_1d(u, 0.0, 0.0), u, 1e-12, "cushion identity at 0 overflow");

		// Right-edge overflow (e.g. 3.5 deg turn -> ov_hi = 0.04)
		const double ov = 0.04;
		const double w = std::clamp(ov * 4.5, 0.14, 0.36);
		const double s0 = 1.0 - w;
		// Inner 82% is 100% rigid (0% zoom, 0% distortion)
		for (double u : {0.0, 0.25, 0.5, 0.75, s0})
			CHECK_NEAR(kcd2_math::elastic_cushion_1d(u, 0.0, ov), u, 1e-12, "cushion rigid in inner region");
		// C1 slope == 1.0 right across the seam s0
		const double eps = 1e-6;
		const double slope_seam = (kcd2_math::elastic_cushion_1d(s0 + eps, 0.0, ov) - s0) / eps;
		CHECK_NEAR(slope_seam, 1.0, 1e-4, "cushion C1 unit slope at seam");
		// Endpoint maps 1 + ov -> 1.0 exactly
		CHECK_NEAR(kcd2_math::elastic_cushion_1d(1.0 + ov, 0.0, ov), 1.0, 1e-12, "cushion maps 1+ov to 1.0");
		// Symmetric left-edge overflow maps -ov -> 0.0 exactly
		CHECK_NEAR(kcd2_math::elastic_cushion_1d(-ov, ov, 0.0), 0.0, 1e-12, "cushion maps -ov to 0.0");
		// Strictly monotonic everywhere (even at large 0.15 overflow)
		double prev = -1.0;
		for (int i = 0; i <= 200; ++i)
		{
			const double u = -0.15 + 1.30 * (i / 200.0);
			const double v = kcd2_math::elastic_cushion_1d(u, 0.15, 0.15);
			CHECK(v > prev, "cushion strictly monotonic");
			CHECK(v >= -1e-12 && v <= 1.0 + 1e-12, "cushion stays inside [0, 1]");
			prev = v;
		}
	}

	// Verify live_overscan_crop_scale (0% net zoom during gameplay, smooth blend, cutscene/bow safe, horse-dash safe)
	{
		const double base_deg = 65.0;
		const float crop_pct = 5.0f;
		const float min_s = kcd2_math::overscan_crop_scale(crop_pct);
		const double target_deg = kcd2_math::matched_overscan_fov_deg(base_deg, crop_pct);
		// Gameplay at compensated FOV: exact min_scale -> 0.0% net zoom!
		const float s_full = kcd2_math::live_overscan_crop_scale(base_deg, target_deg * deg2rad, crop_pct);
		CHECK_NEAR(s_full, min_s, 1e-5, "live crop matches exact overscan at compensated FOV");
		// Halfway through KCD2 cl_fovBlendTime ramp: partial crop -> still 0.0% net zoom!
		const double mid_deg = 0.5 * (base_deg + target_deg);
		const float s_mid = kcd2_math::live_overscan_crop_scale(base_deg, mid_deg * deg2rad, crop_pct);
		CHECK(s_mid > min_s && s_mid < 1.0f, "live crop tracks smoothly mid-blend");
		CHECK_NEAR(std::tan(mid_deg * 0.5 * deg2rad) * s_mid, std::tan(base_deg * 0.5 * deg2rad), 1e-5, "0% net zoom mid-blend");
		// Narrow cutscene / bow zoom (45 deg): clamps to 1.0 (0% crop)
		CHECK_NEAR(kcd2_math::live_overscan_crop_scale(base_deg, 45.0 * deg2rad, crop_pct), 1.0f, 1e-6, "cutscene/bow zoom uncropped");
		// Horse dash widening (78 deg): clamps at min_s (preserves KCD2 dash FOV widening)
		CHECK_NEAR(kcd2_math::live_overscan_crop_scale(base_deg, 78.0 * deg2rad, crop_pct), min_s, 1e-6, "horse dash preserves widening");
	}
}

int main()
{
	test_reprojection(true, 0.0f, "CryEngine RH infinite reversed-Z");
	test_reprojection(true, 4000.0f, "CryEngine RH finite reversed-Z");
	test_reprojection(false, 0.0f, "D3D LH infinite reversed-Z");
	test_reprojection(false, 4000.0f, "D3D LH finite reversed-Z");
	test_input_matching();
	test_pacing_helpers();
	test_hdr_pq_and_soft_clamp();
	test_draw_ahead_zero_drift();
	test_rotation_homography_depth_independent();
	test_crc32_and_overscan_crop();

	if (g_failures == 0)
	{
		std::printf("ALL TESTS PASSED\n");
		return 0;
	}
	std::fprintf(stderr, "%d TEST(S) FAILED\n", g_failures);
	return 1;
}
