// smoothing_unit_test.cpp
// Unit tests of NetSyncSmoothing (estimators, snapshot buffer, PoseChannel, RemotePoseInterpolator).
// Expected values are derived from NetSyncSmoothing.cs / NetSyncTransformApplier.cs (see comments).

#include "NetSyncSmoothing.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace StylyNetSync;
using namespace StylyNetSync::Core;
using Wire::Quat;
using Wire::Vec3;

namespace
{

int GFailures = 0;
int GChecks = 0;

#define CHECK(Cond)                                                                                                   \
	do                                                                                                                \
	{                                                                                                                 \
		++GChecks;                                                                                                    \
		if (!(Cond))                                                                                                  \
		{                                                                                                             \
			++GFailures;                                                                                              \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #Cond);                                               \
		}                                                                                                             \
	} while (0)

#define CHECK_NEAR(A, B, Tol)                                                                                         \
	do                                                                                                                \
	{                                                                                                                 \
		++GChecks;                                                                                                    \
		const double ValA = static_cast<double>(A);                                                                   \
		const double ValB = static_cast<double>(B);                                                                   \
		if (!(std::fabs(ValA - ValB) <= static_cast<double>(Tol)))                                                    \
		{                                                                                                             \
			++GFailures;                                                                                              \
			std::printf("FAIL %s:%d: %s (%.9g) != %s (%.9g) +-%g\n", __FILE__, __LINE__, #A, ValA, #B, ValB,          \
			            static_cast<double>(Tol));                                                                    \
		}                                                                                                             \
	} while (0)

constexpr double Pi = 3.14159265358979323846;
constexpr double ServerToLocalOffset = 100.0;

Quat YawQuat(double Degrees)
{
	const double Half = Degrees * Pi / 360.0;
	return Quat(0.0f, static_cast<float>(std::sin(Half)), 0.0f, static_cast<float>(std::cos(Half)));
}

// Deterministic pseudo random in [-1, 1].
struct Lcg
{
	uint32_t State = 12345u;
	double Next()
	{
		State = State * 1664525u + 1013904223u;
		return static_cast<double>(State >> 8) / 8388608.0 - 1.0;
	}
};

// ---------------------------------------------------------------------------

void TestMath()
{
	using namespace SmoothMath;
	CHECK(Clamp01(-1.0f) == 0.0f && Clamp01(2.0f) == 1.0f && Clamp01(0.25f) == 0.25f);
	CHECK_NEAR(Lerp(10.0f, 20.0f, 0.5f), 15.0f, 1e-6);
	CHECK_NEAR(Lerp(10.0f, 20.0f, 2.0f), 20.0f, 1e-6); // clamped
	const Vec3 A(0, 0, 0);
	const Vec3 B(2, 4, 6);
	CHECK_NEAR(Vec3Lerp(A, B, 0.5f).Y, 2.0, 1e-6);
	CHECK_NEAR(Vec3Lerp(A, B, 3.0f).Z, 6.0, 1e-6);
	CHECK_NEAR(Vec3LerpUnclamped(A, B, 1.5f).X, 3.0, 1e-6);
	CHECK_NEAR(Vec3Distance(A, Vec3(3, 4, 0)), 5.0, 1e-6);

	const Quat Id;
	CHECK_NEAR(QuatAngleDegrees(Id, YawQuat(90.0)), 90.0, 1e-3);
	CHECK_NEAR(QuatAngleDegrees(Id, YawQuat(350.0)), 10.0, 1e-3); // shortest arc
	const Quat Neg(-Id.X, -Id.Y, -Id.Z, -Id.W);
	CHECK_NEAR(QuatAngleDegrees(Id, Neg), 0.0, 1e-6); // q and -q are the same rotation

	// Slerp takes the shortest path: identity -> yaw 350 deg goes through -5 deg at t = 0.5.
	const Quat Long = YawQuat(350.0);
	CHECK(QuatDot(Id, Long) < 0.0f); // the representation with w < 0
	const Quat Mid = QuatSlerpUnclamped(Id, Long, 0.5f);
	CHECK_NEAR(QuatAngleDegrees(Id, Mid), 5.0, 1e-2);
	CHECK(Mid.Y < 0.0f || Mid.W < 0.0f); // direction: negative yaw (or its negated equivalent)
	CHECK_NEAR(QuatAngleDegrees(Mid, YawQuat(-5.0)), 0.0, 1e-2);
	CHECK_NEAR(Mid.X * Mid.X + Mid.Y * Mid.Y + Mid.Z * Mid.Z + Mid.W * Mid.W, 1.0, 1e-5);
	// Generic slerp: 0 -> 90 deg at 1/3 = 30 deg; extrapolation t = 2 -> 180 deg.
	CHECK_NEAR(QuatAngleDegrees(QuatSlerpUnclamped(Id, YawQuat(90.0), 1.0f / 3.0f), YawQuat(30.0)), 0.0, 1e-2);
	CHECK_NEAR(QuatAngleDegrees(QuatSlerpUnclamped(Id, YawQuat(90.0), 1.5f), YawQuat(135.0)), 0.0, 1e-2);
	CHECK_NEAR(QuatAngleDegrees(QuatSlerp(Id, YawQuat(90.0), 3.0f), YawQuat(90.0)), 0.0, 1e-3); // clamped
	CHECK_NEAR(QuatAngleDegrees(QuatSlerp(Id, YawQuat(90.0), -3.0f), Id), 0.0, 1e-3);
	// Nearly parallel (nlerp branch): unit length and monotone.
	const Quat Tiny = YawQuat(2.0);
	const Quat TinyMid = QuatSlerpUnclamped(Id, Tiny, 0.5f);
	CHECK_NEAR(QuatAngleDegrees(TinyMid, YawQuat(1.0)), 0.0, 1e-2);
	CHECK_NEAR(TinyMid.X * TinyMid.X + TinyMid.Y * TinyMid.Y + TinyMid.Z * TinyMid.Z + TinyMid.W * TinyMid.W, 1.0, 1e-5);
	// Normalize guard.
	const Quat Zero(0, 0, 0, 0);
	const Quat N = QuatNormalize(Zero);
	CHECK(N.W == 1.0f && N.X == 0.0f);
	const Quat Scaled = QuatNormalize(Quat(0, 2, 0, 0));
	CHECK_NEAR(Scaled.Y, 1.0, 1e-6);
}

void TestEwma()
{
	EwmaMeanStd E(1.0);
	CHECK(!E.Initialized());
	E.AddSample(1.0, 0.0);
	CHECK(E.Initialized() && E.Mean() == 1.0 && E.StdDev() == 0.0);
	// alpha = 1 - exp(-dt/tau): dt == tau -> 1 - 1/e.
	E.AddSample(2.0, 1.0);
	const double Alpha = 1.0 - std::exp(-1.0);
	CHECK_NEAR(E.Mean(), 1.0 + Alpha * 1.0, 1e-12);
	const double MeanSq = 1.0 + Alpha * (4.0 - 1.0);
	CHECK_NEAR(E.StdDev(), std::sqrt(MeanSq - E.Mean() * E.Mean()), 1e-12);
	// dt = 0 changes nothing.
	const double Before = E.Mean();
	E.AddSample(100.0, 0.0);
	CHECK(E.Mean() == Before);
	E.Reset();
	CHECK(!E.Initialized() && E.Mean() == 0.0);
	// Tiny/negative tau is clamped; negative dt is clamped to zero.
	EwmaMeanStd Tiny(-5.0);
	Tiny.AddSample(3.0, 0.0);
	Tiny.AddSample(7.0, -1.0);
	CHECK(Tiny.Mean() == 3.0);
}

void TestTimeEstimator()
{
	NetSyncTimeEstimator T; // tau = 1 s
	CHECK(!T.IsReady());
	CHECK(T.EstimateServerNow(50.0) == 50.0);
	// Not ready: dynamic buffer falls back to base (clamped to [min, max]).
	CHECK_NEAR(T.ComputeDynamicBufferMultiplier(0.1, 1.3, true, 0.3, 1.25, 2.0), 1.3, 1e-12);
	CHECK_NEAR(T.ComputeDynamicBufferMultiplier(0.1, 0.5, true, 0.3, 1.25, 2.0), 1.25, 1e-12); // base >= 1, then min
	CHECK_NEAR(T.ComputeDynamicBufferMultiplier(0.1, 5.0, true, 0.3, 1.25, 2.0), 2.0, 1e-12);

	// Perfect clock: offset constant 100 s -> jitter 0.
	for (int I = 0; I < 100; ++I)
	{
		const double Server = I * 0.033;
		T.OnRoomBroadcast(Server, Server + 100.0);
	}
	CHECK(T.IsReady());
	CHECK_NEAR(T.EstimateServerNow(200.0), 100.0, 1e-9);
	CHECK(T.OffsetJitterStdSeconds() < 1e-6);
	// No jitter: (interval + 0) / interval + tolerance = 1.3 -> max(base 1.3, 1.3).
	CHECK_NEAR(T.ComputeDynamicBufferMultiplier(0.1, 1.3, true, 0.3, 1.25, 2.0), 1.3, 1e-6);
	CHECK_NEAR(T.ComputeDynamicBufferMultiplier(0.1, 1.3, false, 0.3, 1.25, 2.0), 1.3, 1e-12);

	// Offset noise: the estimator must equal an independent EWMA of (local - server) weighted by the
	// local inter-arrival time (tau = 1 s). Checked for moderate and for huge jitter.
	const double Amplitudes[2] = {0.02, 0.2};
	const double Steps[2] = {0.1, 0.5};
	double Multipliers[2] = {0.0, 0.0};
	for (int Case = 0; Case < 2; ++Case)
	{
		NetSyncTimeEstimator N;
		bool Init = false;
		double Mean = 0.0;
		double MeanSq = 0.0;
		double LastLocal = 0.0;
		for (int I = 0; I < 600; ++I)
		{
			const double Server = I * Steps[Case];
			const double Offset = ServerToLocalOffset + ((I % 2) ? Amplitudes[Case] : -Amplitudes[Case]);
			const double Local = Server + Offset;
			N.OnRoomBroadcast(Server, Local);
			if (!Init)
			{
				Init = true;
				Mean = Offset;
				MeanSq = Offset * Offset;
			}
			else
			{
				const double Dt = (std::max)(0.0, Local - LastLocal);
				const double Alpha = 1.0 - std::exp(-Dt / 1.0);
				Mean += Alpha * (Offset - Mean);
				MeanSq += Alpha * (Offset * Offset - MeanSq);
			}
			LastLocal = Local;
		}
		const double Std = std::sqrt((std::max)(0.0, MeanSq - Mean * Mean));
		CHECK_NEAR(N.OffsetJitterStdSeconds(), Std, 1e-9);
		CHECK_NEAR(N.EstimateServerNow(1000.0), 1000.0 - Mean, 1e-9);
		const double Expected = (std::min)(2.0, (std::max)(1.3, (0.1 + Std) / 0.1 + 0.3));
		Multipliers[Case] = N.ComputeDynamicBufferMultiplier(0.1, 1.3, true, 0.3, 1.25, 2.0);
		CHECK_NEAR(Multipliers[Case], Expected, 1e-9);
		CHECK_NEAR(N.ComputeDynamicBufferMultiplier(0.1, 1.3, false, 0.3, 1.25, 2.0), 1.3, 1e-12);
	}
	CHECK(Multipliers[0] > 1.3 && Multipliers[0] < 2.0); // moderate jitter: dynamic, not saturated
	CHECK(Multipliers[1] == 2.0);                        // huge jitter saturates at the maximum

	NetSyncTimeEstimator J;
	J.OnRoomBroadcast(0.0, 100.0);
	J.Reset();
	CHECK(!J.IsReady() && J.EstimateServerNow(5.0) == 5.0);
}

void TestSendIntervalEstimator()
{
	SendIntervalEstimator S;
	CHECK(S.EstimatedIntervalSeconds(0.25) == 0.25);
	for (int I = 0; I < 50; ++I)
	{
		S.OnPoseTime(10.0 + I * 0.1);
	}
	CHECK_NEAR(S.EstimatedIntervalSeconds(0.25), 0.1, 1e-9);
	S.OnPoseTime(30.0); // gap >= 1 s is ignored
	S.OnPoseTime(30.0); // zero gap ignored
	CHECK_NEAR(S.EstimatedIntervalSeconds(0.25), 0.1, 1e-9);
	S.Reset();
	CHECK(S.EstimatedIntervalSeconds(0.25) == 0.25);
}

void TestSequenceUtil()
{
	CHECK(SequenceUtil::IsNewer(1, 0));
	CHECK(SequenceUtil::IsNewer(0, 65535)); // wrap
	CHECK(SequenceUtil::IsNewer(100, 65500));
	CHECK(!SequenceUtil::IsNewer(65535, 0));
	CHECK(!SequenceUtil::IsNewer(5, 5));
	CHECK(!SequenceUtil::IsNewer(0, 1));
	CHECK(SequenceUtil::IsNewer(0x7FFF, 0));
	CHECK(!SequenceUtil::IsNewer(0x8000, 0)); // exactly half the range is not "newer"
	CHECK(SequenceUtil::IsNewer(0x8000, 1));
}

void TestRelayAgeEnvelope()
{
	RelayAgeEnvelope R;
	CHECK(R.Current(5.0) == 0.0);
	R.AddSample(0.1, 10.0);
	CHECK_NEAR(R.Current(10.0), 0.1, 1e-12);
	CHECK_NEAR(R.Current(11.0), 0.05, 1e-12); // -50 ms per second
	CHECK_NEAR(R.Current(12.5), 0.0, 1e-12);
	R.AddSample(0.02, 12.5); // smaller samples do not lower the (decayed) envelope below themselves
	CHECK_NEAR(R.Current(12.5), 0.02, 1e-12);
	R.AddSample(0.3, 12.5);
	CHECK_NEAR(R.Current(12.5), 0.3, 1e-12); // rises are instant
	R.AddSample(0.05, 13.0); // decayed envelope 0.275 wins
	CHECK_NEAR(R.Current(13.0), 0.275, 1e-12);
	R.AddSample(9.0, 13.0); // capped at 0.5
	CHECK_NEAR(R.Current(13.0), 0.5, 1e-12);
	R.AddSample(-1.0, 100.0); // negative -> 0 (envelope fully decayed)
	CHECK_NEAR(R.Current(100.0), 0.0, 1e-12);
	R.AddSample(0.1, 100.0);
	R.AddSample(std::nan(""), 100.0); // NaN ignored
	CHECK_NEAR(R.Current(100.0), 0.1, 1e-12);
	CHECK_NEAR(R.Current(99.0), 0.1, 1e-12); // time going backwards: no decay
	R.Reset();
	CHECK(R.Current(100.0) == 0.0);
}

PoseSnapshot Snap(double T, uint16_t Seq, float X)
{
	return PoseSnapshot(T, Seq, PoseSampleData(Vec3(X, 0, 0), Quat()));
}

void TestSnapshotBuffer()
{
	PoseSnapshotBuffer B(4);
	CHECK(B.Count() == 0);
	int From = 0;
	int To = 0;
	double T = 0.0;
	CHECK(!B.TryGetBracket(1.0, From, To, T));
	CHECK(B.Add(Snap(1.0, 1, 1)));
	CHECK(B.TryGetBracket(5.0, From, To, T) && From == 0 && To == 0 && T == 0.0); // single entry
	CHECK(B.Add(Snap(2.0, 2, 2)));
	CHECK(!B.Add(Snap(2.0, 2, 9))); // duplicate seq
	CHECK(!B.Add(Snap(1.5, 1, 9))); // older seq
	CHECK(B.Add(Snap(3.0, 3, 3)));
	CHECK(B.Count() == 3);
	// Brackets.
	CHECK(B.TryGetBracket(0.5, From, To, T) && From == 0 && To == 0 && T == 0.0); // before the oldest
	CHECK(B.TryGetBracket(1.5, From, To, T) && From == 0 && To == 1);
	CHECK_NEAR(T, 0.5, 1e-12);
	CHECK(B.TryGetBracket(2.75, From, To, T) && From == 1 && To == 2);
	CHECK_NEAR(T, 0.75, 1e-12);
	CHECK(B.TryGetBracket(10.0, From, To, T) && From == 1 && To == 2 && T == 1.0); // after the newest
	// Capacity 4: fifth snapshot drops the oldest.
	CHECK(B.Add(Snap(4.0, 4, 4)));
	CHECK(B.Add(Snap(5.0, 5, 5)));
	CHECK(B.Count() == 4 && B.At(0).Seq == 2 && B.Newest().Seq == 5);

	// Sequence wrap 65534 -> 65535 -> 1 -> 2 is accepted in order; going back across the wrap is not.
	PoseSnapshotBuffer W(8);
	CHECK(W.Add(Snap(1.0, 65534, 0)));
	CHECK(W.Add(Snap(1.1, 65535, 0)));
	CHECK(W.Add(Snap(1.2, 1, 0)));
	CHECK(W.Add(Snap(1.3, 2, 0)));
	CHECK(!W.Add(Snap(1.35, 65535, 0))); // stale, arrives after the wrap
	CHECK(!W.Add(Snap(1.36, 1, 0)));     // duplicate
	CHECK(W.Count() == 4);
	// Seq 0 means "unsequenced": ordered by time instead (this is also what happens at the wrap value 0).
	PoseSnapshotBuffer Z(8);
	CHECK(Z.Add(Snap(1.0, 65535, 0)));
	CHECK(Z.Add(Snap(1.1, 0, 0)));   // time increases -> accepted
	CHECK(!Z.Add(Snap(1.05, 0, 0))); // time goes back -> dropped
	CHECK(Z.Add(Snap(1.2, 1, 0)));
	// Capacity below 2 is raised to 2.
	PoseSnapshotBuffer Tiny(0);
	CHECK(Tiny.Add(Snap(1, 1, 0)) && Tiny.Add(Snap(2, 2, 0)) && Tiny.Add(Snap(3, 3, 0)) && Tiny.Count() == 2);
}

PoseChannelSettings NoSecondPhase()
{
	PoseChannelSettings S;
	S.EnableSecondPhaseSmoothing = false;
	return S;
}

void TestPoseChannel()
{
	// Constant velocity 1 m/s along +X, snapshots every 0.1 s. Without the second phase the output
	// is the exact interpolation / extrapolation.
	{
		PoseChannel C(NoSecondPhase());
		for (int I = 0; I < 10; ++I)
		{
			C.AddSnapshot(1.0 + I * 0.1, static_cast<uint16_t>(I + 1), PoseSampleData(Vec3(static_cast<float>(I) * 0.1f, 0, 0), Quat()));
		}
		CHECK(C.HasCurrent() && C.BufferedCount() == 10);
		// Interpolating.
		PoseSample S = C.Sample(1.45);
		CHECK(S.State == SampleState::Interpolating);
		CHECK_NEAR(S.Target.Position.X, 0.45, 1e-5);
		CHECK_NEAR(S.LinearSpeed, 1.0, 1e-3);
		// Extrapolating within 0.05 s (default max extrapolation) past the newest (t = 1.9).
		S = C.Sample(1.94);
		CHECK(S.State == SampleState::Extrapolating);
		CHECK_NEAR(S.Target.Position.X, 0.94, 1e-5);
		// Beyond the limit: hold the newest.
		S = C.Sample(1.96);
		CHECK(S.State == SampleState::HoldSingle);
		CHECK_NEAR(S.Target.Position.X, 0.9, 1e-6);
		// Exactly at the limit still extrapolates.
		S = C.Sample(1.9 + 0.05);
		CHECK(S.State == SampleState::Extrapolating || S.State == SampleState::HoldSingle);
		// Before the oldest snapshot: hold the oldest.
		S = C.Sample(0.5);
		CHECK_NEAR(S.Target.Position.X, 0.0, 1e-6);
		// Tick returns the sample directly.
		CHECK_NEAR(C.Tick(1.25, 1.0f / 60.0f).Position.X, 0.25, 1e-5);
	}
	// Duplicate / out-of-order snapshots are dropped and do not disturb the buffer.
	{
		PoseChannel C(NoSecondPhase());
		C.AddSnapshot(1.0, 1, PoseSampleData(Vec3(0, 0, 0), Quat()));
		C.AddSnapshot(1.1, 2, PoseSampleData(Vec3(0.1f, 0, 0), Quat()));
		C.AddSnapshot(1.1, 2, PoseSampleData(Vec3(9, 9, 9), Quat()));   // duplicate
		C.AddSnapshot(1.05, 1, PoseSampleData(Vec3(9, 9, 9), Quat()));  // reordered (older)
		CHECK(C.BufferedCount() == 2);
		CHECK_NEAR(C.Sample(1.05).Target.Position.X, 0.05, 1e-6);
	}
	// Sequence wrap 65535 -> 0 -> 1 keeps interpolating smoothly across the wrap.
	{
		PoseChannel C(NoSecondPhase());
		const uint16_t Seqs[] = {65534, 65535, 0, 1, 2};
		for (int I = 0; I < 5; ++I)
		{
			C.AddSnapshot(1.0 + I * 0.1, Seqs[I], PoseSampleData(Vec3(static_cast<float>(I) * 0.1f, 0, 0), Quat()));
		}
		CHECK(C.BufferedCount() == 5);
		CHECK_NEAR(C.Sample(1.25).Target.Position.X, 0.25, 1e-5);
		CHECK_NEAR(C.Sample(1.35).Target.Position.X, 0.35, 1e-5);
	}
	// Zero quaternion becomes identity; non-unit quaternion is normalized.
	{
		PoseChannel C(NoSecondPhase());
		C.AddSnapshot(1.0, 1, PoseSampleData(Vec3(), Quat(0, 0, 0, 0)));
		CHECK(C.Current().Rotation.W == 1.0f);
		C.AddSnapshot(1.1, 2, PoseSampleData(Vec3(), Quat(0, 3, 0, 0)));
		CHECK_NEAR(C.Sample(1.1).Target.Rotation.Y, 1.0, 1e-6);
	}
	// Teleport (distance, angle, speed) flushes the buffer and snaps the pose.
	{
		PoseChannel C(NoSecondPhase());
		C.AddSnapshot(1.0, 1, PoseSampleData(Vec3(0, 0, 0), Quat()));
		C.AddSnapshot(1.1, 2, PoseSampleData(Vec3(0.1f, 0, 0), Quat()));
		C.AddSnapshot(1.2, 3, PoseSampleData(Vec3(10.1f, 0, 0), Quat())); // 10 m in 0.1 s
		CHECK(C.BufferedCount() == 1);
		CHECK_NEAR(C.Current().Position.X, 10.1, 1e-5);
		C.AddSnapshot(1.3, 4, PoseSampleData(Vec3(10.2f, 0, 0), YawQuat(170.0))); // 170 deg > 140
		CHECK(C.BufferedCount() == 1);
		C.AddSnapshot(1.4, 5, PoseSampleData(Vec3(10.2f, 0, 0), YawQuat(170.0)));
		CHECK(C.BufferedCount() == 2);
		// 1.9 m in 0.1 s: under the 2 m teleport distance but over MaxReasonableSpeed 15 m/s? 19 m/s -> teleport.
		C.AddSnapshot(1.5, 6, PoseSampleData(Vec3(12.1f, 0, 0), YawQuat(170.0)));
		CHECK(C.BufferedCount() == 1);
		// 1.4 m in 0.1 s = 14 m/s: not a teleport.
		C.AddSnapshot(1.6, 7, PoseSampleData(Vec3(13.5f, 0, 0), YawQuat(170.0)));
		CHECK(C.BufferedCount() == 2);
	}
	// Clear while empty does not adopt the origin: first snapshot after the clear snaps cleanly.
	{
		PoseChannel C((PoseChannelSettings()));
		C.AddSnapshot(1.0, 1, PoseSampleData(Vec3(5, 5, 5), Quat()));
		C.Clear();
		CHECK(!C.HasCurrent());
		const PoseSampleData Held = C.Tick(2.0, 0.016f);
		CHECK(!C.HasCurrent());
		CHECK_NEAR(Held.Position.X, 5.0, 1e-6); // untouched previous value, not (0,0,0)
		C.AddSnapshot(3.0, 2, PoseSampleData(Vec3(7, 7, 7), Quat()));
		CHECK(C.HasCurrent());
		CHECK_NEAR(C.Current().Position.X, 7.0, 1e-6);
	}
	// Second phase: adaptive tau. Stationary target far from the current pose converges with
	// tau = TauMax (0.08 s default): after one tau the remaining error is 1/e.
	{
		PoseChannelSettings S;
		PoseChannel C(S);
		C.AddSnapshot(1.0, 1, PoseSampleData(Vec3(0, 0, 0), Quat()));
		C.AddSnapshot(1.1, 2, PoseSampleData(Vec3(0, 0, 0), Quat()));
		(void)C.Tick(1.0, 0.016f); // establishes the current pose
		C.AddSnapshot(1.2, 3, PoseSampleData(Vec3(0.2f, 0, 0), Quat()));
		float X = 0.0f;
		for (int I = 0; I < 5; ++I)
		{
			X = C.Tick(5.0, 0.016f).Position.X; // render time beyond everything: HoldSingle at 0.2, speed from last pair
		}
		// Target is the newest pose (0.2). Speed of last pair (0.2 m / 0.1 s = 2 m/s) -> tau = TauMin 0.02.
		const double Alpha = 1.0 - std::exp(-0.016 / 0.02);
		double Expected = 0.0;
		for (int I = 0; I < 5; ++I)
		{
			Expected = Expected + Alpha * (0.2 - Expected);
		}
		CHECK_NEAR(X, Expected, 2e-4);
	}
}

// ---------------------------------------------------------------------------
// Whole-pipeline simulation
// ---------------------------------------------------------------------------

constexpr double ServerToLocal = 100.0; // local clock = server clock + 100 s

struct Arrival
{
	double LocalTime;
	double PoseTime;
	uint16_t Seq;
	double BroadcastTime;
};

struct SimResult
{
	std::vector<double> OutX;      // smoothed X per frame
	std::vector<double> LocalTimes; // frame local times
	std::vector<double> RenderDelay;
};

// Poses every SendInterval (server time), pose x = Speed * poseTime. Each is relayed after RelayWait
// (+ jitter) and the estimator sees a broadcast at the same arrival time.
SimResult RunSingleSim(double Jitter, double SendInterval, double RelayWait, double Seconds, uint16_t FirstSeq,
                       RemotePoseInterpolator& Interp, NetSyncTimeEstimator& Estimator, double Speed)
{
	Lcg Rng;
	std::vector<Arrival> Arrivals;
	uint16_t Seq = FirstSeq;
	for (double Tp = 1.0; Tp < 1.0 + Seconds; Tp += SendInterval)
	{
		const double J = Jitter * Rng.Next();
		Arrival A;
		A.PoseTime = Tp;
		A.BroadcastTime = Tp + RelayWait + J;
		A.LocalTime = A.BroadcastTime + ServerToLocal;
		A.Seq = Seq;
		Seq = static_cast<uint16_t>(Seq + 1);
		Arrivals.push_back(A);
	}
	std::sort(Arrivals.begin(), Arrivals.end(), [](const Arrival& L, const Arrival& R) { return L.LocalTime < R.LocalTime; });

	SimResult Result;
	size_t Next = 0;
	for (double Local = 1.0 + ServerToLocal; Local < 1.0 + ServerToLocal + Seconds; Local += 1.0 / 60.0)
	{
		while (Next < Arrivals.size() && Arrivals[Next].LocalTime <= Local)
		{
			const Arrival& A = Arrivals[Next++];
			Estimator.OnRoomBroadcast(A.BroadcastTime, A.LocalTime);
			Interp.AddSingleSnapshot(A.PoseTime, A.Seq, Vec3(static_cast<float>(Speed * (A.PoseTime - 1.0)), 0, 0), Quat(),
			                         A.BroadcastTime, A.LocalTime);
		}
		if (Interp.Tick(1.0f / 60.0f, Local))
		{
			Result.OutX.push_back(static_cast<double>(Interp.Output().Single.Pose.Position.X));
			Result.LocalTimes.push_back(Local);
			Result.RenderDelay.push_back(Interp.LastRenderDelaySeconds());
		}
	}
	return Result;
}

void TestSingleObjectPipeline()
{
	const NetSyncSmoothingSettings Settings;
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(&Est, Settings, 10.0f);
		CHECK(!Interp.HasAnySnapshot());
		CHECK(!Interp.Tick(0.016f, 5.0)); // nothing ingested yet: must not output the origin
		CHECK(!Interp.Output().Applied);
		// Ignored in the wrong mode.
		Wire::ClientTransformData D;
		D.Flags = Wire::PoseFlags::HeadValid;
		Interp.AddSnapshot(D, 5.0);
		CHECK(!Interp.HasAnySnapshot());
		Interp.AddSingleSnapshot(1.0, 1, Vec3(1, 2, 3), Quat(), 0.0, 101.0);
		CHECK(Interp.HasAnySnapshot());
		CHECK(Interp.Tick(0.016f, 101.0) && Interp.Output().Applied);
		CHECK(Interp.Output().Single.HasPose && Interp.Output().Single.Valid);
		CHECK_NEAR(Interp.Output().Single.Pose.Position.Y, 2.0, 1e-6); // single snapshot: hold
		Interp.Clear();
		CHECK(!Interp.HasAnySnapshot() && !Interp.Tick(0.016f, 102.0));
	}
	{
		// Without an estimator everything is a no-op (as in C#).
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(nullptr, Settings, 10.0f);
		Interp.AddSingleSnapshot(1.0, 1, Vec3(), Quat(), 0.0, 1.0);
		CHECK(!Interp.Tick(0.016f, 1.0));
	}

	// 10 Hz at 1 m/s without jitter: smooth, delayed by ~ (1.3 * 0.1 + relay wait).
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(&Est, Settings, 10.0f);
		const SimResult R = RunSingleSim(0.0, 0.1, 0.02, 6.0, 1, Interp, Est, 1.0);
		CHECK(R.OutX.size() > 300);
		// Steady-state delay = 1.3 * 0.1 + 0.02 = 0.15 s.
		CHECK_NEAR(R.RenderDelay.back(), 0.15, 0.005);
		double MaxErr = 0.0;
		double MaxStep = 0.0;
		double MinStep = 1e9;
		for (size_t I = 120; I < R.OutX.size(); ++I)
		{
			const double ServerNow = R.LocalTimes[I] - ServerToLocal;
			const double Ideal = (ServerNow - R.RenderDelay[I]) - 1.0; // where the render point is on the x = t path
			// Output follows the render point with the second-phase lag (tau 0.04 at 1 m/s -> 0.04 m).
			MaxErr = (std::max)(MaxErr, std::fabs(R.OutX[I] - Ideal));
			const double Step = R.OutX[I] - R.OutX[I - 1];
			MaxStep = (std::max)(MaxStep, Step);
			MinStep = (std::min)(MinStep, Step);
		}
		CHECK(MaxErr < 0.06);
		// Smooth: every frame moves forward by ~ 1/60 m (within 20 %).
		CHECK(MinStep > 0.0 && MinStep > (1.0 / 60.0) * 0.8 && MaxStep < (1.0 / 60.0) * 1.2);
		// Latency of the rendered pose relative to the latest received pose is within the expected window.
		const double ServerNow = R.LocalTimes.back() - ServerToLocal;
		const double Latency = (ServerNow - 1.0) - R.OutX.back();
		CHECK(Latency > 0.125 && Latency < 0.25);
	}

	// Buffer multiplier reacts to jitter: more jitter -> larger render delay, capped at 2.0 intervals + relay.
	{
		double Delays[3];
		const double Jitters[3] = {0.0, 0.03, 0.2};
		for (int K = 0; K < 3; ++K)
		{
			NetSyncTimeEstimator Est;
			RemotePoseInterpolator Interp;
			Interp.InitializeForSingle(&Est, Settings, 10.0f);
			const SimResult R = RunSingleSim(Jitters[K], 0.1, 0.0, 12.0, 1, Interp, Est, 1.0);
			Delays[K] = R.RenderDelay.back();
		}
		CHECK(Delays[0] < Delays[1] && Delays[1] < Delays[2]);
		CHECK_NEAR(Delays[0], 0.13, 0.01);            // base 1.3 intervals
		CHECK(Delays[2] <= 2.0 * 0.1 + 0.5 + 1e-9);   // max multiplier 2.0 (+ relay envelope, capped at 0.5 s)
		CHECK(Delays[2] >= 0.2 - 0.01);               // saturated multiplier
	}

	// Send interval is learned from pose times (not from the configured rate): 20 Hz sender, 10 Hz configured.
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(&Est, Settings, 10.0f);
		const SimResult R = RunSingleSim(0.0, 0.05, 0.0, 6.0, 1, Interp, Est, 1.0);
		CHECK_NEAR(R.RenderDelay.back(), 1.3 * 0.05, 0.005);
	}

	// Sequence numbers wrapping 65535 -> 0 mid-stream do not break the output.
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(&Est, Settings, 10.0f);
		const SimResult R = RunSingleSim(0.0, 0.1, 0.0, 6.0, 65520, Interp, Est, 1.0); // wraps after 16 snapshots
		double MaxStep = 0.0;
		double MinStep = 1e9;
		for (size_t I = 120; I < R.OutX.size(); ++I)
		{
			const double Step = R.OutX[I] - R.OutX[I - 1];
			MaxStep = (std::max)(MaxStep, Step);
			MinStep = (std::min)(MinStep, Step);
		}
		CHECK(MinStep > 0.0 && MaxStep < (1.0 / 60.0) * 1.3);
	}

	// Extrapolation is bounded: after the stream stops the pose stops advancing (<= 80 ms of extrapolation).
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(&Est, Settings, 10.0f);
		const SimResult R = RunSingleSim(0.0, 0.1, 0.0, 3.0, 1, Interp, Est, 1.0);
		double Local = R.LocalTimes.back();
		double Last = R.OutX.back();
		for (int I = 0; I < 120; ++I)
		{
			Local += 1.0 / 60.0;
			Interp.Tick(1.0f / 60.0f, Local);
			Last = static_cast<double>(Interp.Output().Single.Pose.Position.X);
		}
		// Newest pose is at x = 2.9 (pose time 3.9). The output may extrapolate at most 0.08 s * 1 m/s beyond it.
		CHECK(Last <= 2.9 + 0.08 + 1e-3);
		CHECK(Last >= 2.9 - 1e-3);
		const double Settled = Last;
		Local += 1.0;
		Interp.Tick(1.0f / 60.0f, Local);
		CHECK_NEAR(Interp.Output().Single.Pose.Position.X, Settled, 2e-3);
	}

	// Relay age: a pose that waited 50 ms on the server increases the render delay by that amount;
	// rebroadcasts of an unchanged pose (same seq) are not sampled.
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator A;
		RemotePoseInterpolator B;
		A.InitializeForSingle(&Est, Settings, 10.0f);
		B.InitializeForSingle(&Est, Settings, 10.0f);
		const SimResult RA = RunSingleSim(0.0, 0.1, 0.0, 4.0, 1, A, Est, 1.0);
		NetSyncTimeEstimator Est2;
		const SimResult RB = RunSingleSim(0.0, 0.1, 0.05, 4.0, 1, B, Est2, 1.0);
		CHECK_NEAR(RB.RenderDelay.back() - RA.RenderDelay.back(), 0.05, 0.005);

		// Rebroadcast of the same sequence with a huge age: ignored.
		NetSyncTimeEstimator Est3;
		RemotePoseInterpolator C;
		C.InitializeForSingle(&Est3, Settings, 10.0f);
		C.AddSingleSnapshot(1.0, 1, Vec3(), Quat(), 1.01, 101.01);
		C.AddSingleSnapshot(1.1, 2, Vec3(0.1f, 0, 0), Quat(), 1.11, 101.11);
		C.Tick(0.016f, 101.2);
		const double Base = C.LastRenderDelaySeconds();
		C.AddSingleSnapshot(1.1, 2, Vec3(0.1f, 0, 0), Quat(), 1.4, 101.4); // same seq, age 0.3 s
		C.Tick(0.016f, 101.2);
		CHECK_NEAR(C.LastRenderDelaySeconds(), Base, 1e-9);
		C.AddSingleSnapshot(1.2, 3, Vec3(0.2f, 0, 0), Quat(), 1.5, 101.5); // new seq, age 0.3 s
		C.Tick(0.016f, 101.5);
		CHECK(C.LastRenderDelaySeconds() > Base + 0.25);
	}
}

// ---------------------------------------------------------------------------
// Avatar mode
// ---------------------------------------------------------------------------

Wire::ClientTransformData MakePose(double PoseTime, uint16_t Seq, uint8_t Flags, float X)
{
	Wire::ClientTransformData D;
	D.PoseTime = PoseTime;
	D.RelayBroadcastTime = PoseTime + 0.01;
	D.PoseSeq = Seq;
	D.Flags = Flags;
	D.Head.Position = Vec3(X, 1.6f, 0);
	D.Head.Rotation = YawQuat(static_cast<double>(X) * 90.0);
	D.RightHand.Position = Vec3(X + 0.3f, 1.2f, 0.2f);
	D.LeftHand.Position = Vec3(X - 0.3f, 1.2f, 0.2f);
	D.Physical.Position = Vec3(X, 0, 0);
	for (int I = 0; I < 2; ++I)
	{
		Wire::TransformData V;
		V.Position = Vec3(X, static_cast<float>(I), 0);
		D.Virtuals.push_back(V);
	}
	return D;
}

void TestAvatar()
{
	const NetSyncSmoothingSettings Settings;
	const uint8_t All = Wire::PoseFlags::PhysicalValid | Wire::PoseFlags::HeadValid | Wire::PoseFlags::RightValid |
	                    Wire::PoseFlags::LeftValid | Wire::PoseFlags::VirtualsValid;
	NetSyncTimeEstimator Est;
	RemotePoseInterpolator Interp;
	Interp.InitializeForAvatar(&Est, Settings, 10.0f, 3); // 3 virtual slots, packets carry 2

	double Local = 101.0;
	auto Feed = [&](int Index, uint8_t Flags) {
		const double Tp = 1.0 + Index * 0.1;
		const Wire::ClientTransformData D = MakePose(Tp, static_cast<uint16_t>(Index + 1), Flags, static_cast<float>(Index) * 0.1f);
		Est.OnRoomBroadcast(Tp + 0.01, Tp + 0.01 + ServerToLocal);
		Interp.AddSnapshot(D, Tp + 0.01 + ServerToLocal);
		Local = Tp + 0.01 + ServerToLocal;
	};

	CHECK(!Interp.Tick(0.016f, Local));
	auto RunFrames = [&](int Frames) {
		for (int F = 0; F < Frames; ++F)
		{
			Local += 1.0 / 60.0;
			Interp.Tick(1.0f / 60.0f, Local);
		}
	};
	for (int I = 0; I < 12; ++I)
	{
		Feed(I, All);
		RunFrames(6);
	}
	CHECK(Interp.HasAnySnapshot() && !Interp.IsMovingFloorLocal());
	CHECK(Interp.Tick(0.016f, Local + 0.05));
	{
		const RemotePoseOutput& O = Interp.Output();
		CHECK(O.Applied && !O.MovingFloorLocal);
		CHECK(O.Physical.Valid && O.Head.Valid && O.RightHand.Valid && O.LeftHand.Valid);
		CHECK(O.Physical.HasPose && O.Head.HasPose && O.RightHand.HasPose && O.LeftHand.HasPose);
		CHECK(O.Virtuals.size() == 3 && O.Virtuals[0].Valid && O.Virtuals[1].Valid && !O.Virtuals[2].Valid);
		CHECK(O.Virtuals[0].HasPose && O.Virtuals[1].HasPose && !O.Virtuals[2].HasPose);
		// Hands keep their offset from the head (all channels share one render time).
		CHECK_NEAR(O.RightHand.Pose.Position.X - O.Head.Pose.Position.X, 0.3, 0.05);
		CHECK_NEAR(O.LeftHand.Pose.Position.X - O.Head.Pose.Position.X, -0.3, 0.05);
		CHECK_NEAR(O.Head.Pose.Position.Y, 1.6, 1e-4);
		CHECK_NEAR(O.Virtuals[1].Pose.Position.Y, 1.0, 1e-4);
		// Head rotation follows yaw = 90 deg per metre.
		const float Yaw = SmoothMath::QuatAngleDegrees(Quat(), O.Head.Pose.Rotation);
		CHECK_NEAR(Yaw, static_cast<double>(O.Head.Pose.Position.X) * 90.0, 6.0);
	}

	// Hand tracking lost: Right/Left not valid -> channels cleared, other parts continue.
	Feed(12, Wire::PoseFlags::PhysicalValid | Wire::PoseFlags::HeadValid);
	CHECK(Interp.Tick(0.016f, Local + 0.05));
	{
		const RemotePoseOutput& O = Interp.Output();
		CHECK(O.Head.Valid && !O.RightHand.Valid && !O.LeftHand.Valid);
		CHECK(!O.RightHand.HasPose && !O.LeftHand.HasPose);
		CHECK(!O.Virtuals[0].Valid && !O.Virtuals[0].HasPose);
	}
	// Recovery: the first hand snapshot snaps (no glide from the origin).
	Feed(13, All);
	Interp.Tick(0.016f, Local + 0.05);
	{
		const RemotePoseOutput& O = Interp.Output();
		CHECK(O.RightHand.Valid && O.RightHand.HasPose);
		CHECK_NEAR(O.RightHand.Pose.Position.X, 1.3 + 0.3, 1e-4);
		CHECK_NEAR(O.RightHand.Pose.Position.Y, 1.2, 1e-4);
	}

	// Moving floor flag: reported, and a change flushes the buffers (pose spaces differ).
	Feed(14, static_cast<uint8_t>(All | Wire::PoseFlags::MovingFloorLocal));
	CHECK(Interp.IsMovingFloorLocal());
	Interp.Tick(0.016f, Local + 0.05);
	CHECK(Interp.Output().MovingFloorLocal);
	CHECK(Interp.Output().Head.Valid);
	Feed(15, static_cast<uint8_t>(All | Wire::PoseFlags::MovingFloorLocal));
	Feed(16, All); // leaving the floor
	CHECK(!Interp.IsMovingFloorLocal());
	Interp.Tick(0.016f, Local + 0.001);
	CHECK(!Interp.Output().MovingFloorLocal);
	CHECK_NEAR(Interp.Output().Head.Pose.Position.X, 1.6, 1e-4); // snapped to the only snapshot

	// Stealth clears everything and Tick stops producing output.
	Feed(17, static_cast<uint8_t>(All | Wire::PoseFlags::IsStealth));
	CHECK(!Interp.HasAnySnapshot());
	CHECK(!Interp.Tick(0.016f, Local + 0.05));
	CHECK(!Interp.Output().Applied);
	// ...and it resumes with the next normal pose.
	Feed(18, All);
	CHECK(Interp.HasAnySnapshot() && Interp.Tick(0.016f, Local + 0.001));
}


// ---------------------------------------------------------------------------
// Moving floor (phase 2): floor projection, hold while unresolved, ReapplyLatestMovingFloor.
// Expected values come from NetSyncTransformApplier.ApplyBinding:
//   position = floor.TransformPoint(local) = floor.Position + floor.Rotation * (Scale * local)
//   rotation = floor.rotation * local rotation
// ---------------------------------------------------------------------------

void TestMovingFloorAvatar()
{
	const NetSyncSmoothingSettings Settings;
	const uint8_t All = Wire::PoseFlags::PhysicalValid | Wire::PoseFlags::HeadValid | Wire::PoseFlags::RightValid |
	                    Wire::PoseFlags::LeftValid | Wire::PoseFlags::VirtualsValid;
	const uint8_t OnFloor = static_cast<uint8_t>(All | Wire::PoseFlags::MovingFloorLocal);
	NetSyncTimeEstimator Est;
	RemotePoseInterpolator Interp;
	Interp.InitializeForAvatar(&Est, Settings, 10.0f, 2);

	// A steady floor-local pose: head (1, 1.6, 0) yaw 30 deg, right hand (1.3, 1.2, 0.2), physical (2, 0, 3) yaw 40.
	double Local = 101.0;
	auto Feed = [&](int Index, uint8_t Flags) {
		const double Tp = 1.0 + Index * 0.1;
		Wire::ClientTransformData D;
		D.PoseTime = Tp;
		D.RelayBroadcastTime = Tp + 0.01;
		D.PoseSeq = static_cast<uint16_t>(Index + 1);
		D.Flags = Flags;
		D.Head.Position = Vec3(1.0f, 1.6f, 0.0f);
		D.Head.Rotation = YawQuat(30.0);
		D.RightHand.Position = Vec3(1.3f, 1.2f, 0.2f);
		D.RightHand.Rotation = YawQuat(30.0);
		D.LeftHand.Position = Vec3(0.7f, 1.2f, 0.2f);
		D.LeftHand.Rotation = YawQuat(30.0);
		D.Physical.Position = Vec3(2.0f, 0.0f, 3.0f);
		D.Physical.Rotation = YawQuat(40.0);
		for (int I = 0; I < 2; ++I)
		{
			Wire::TransformData V;
			V.Position = Vec3(0.0f, static_cast<float>(I) + 0.5f, 1.0f);
			V.Rotation = YawQuat(10.0);
			D.Virtuals.push_back(V);
		}
		Est.OnRoomBroadcast(Tp + 0.01, Tp + 0.01 + ServerToLocal);
		Interp.AddSnapshot(D, Tp + 0.01 + ServerToLocal);
		Local = Tp + 0.01 + ServerToLocal;
	};

	// Floor A: position (10, 0, 5), yaw 90 deg. Unity Quaternion * Vector3 rotates +90 deg about Y: x -> -z, z -> +x.
	MovingFloorPose FloorA(Vec3(10.0f, 0.0f, 5.0f), YawQuat(90.0));
	for (int I = 0; I < 14; ++I)
	{
		Feed(I, OnFloor);
		Local += 0.05;
		Interp.Tick(1.0f / 60.0f, Local, &FloorA);
	}
	CHECK(Interp.IsMovingFloorLocal() && Interp.Output().MovingFloorLocal);
	CHECK(Interp.Output().Applied && Interp.LastTickApplied() && !Interp.Output().bFloorHeld);
	{
		const RemotePoseOutput& O = Interp.Output();
		// head local (1, 1.6, 0) -> world (10, 1.6, 5) + R90 * (1, 1.6, 0) = (10, 1.6, 4)
		CHECK_NEAR(O.Head.Pose.Position.X, 10.0, 1e-4);
		CHECK_NEAR(O.Head.Pose.Position.Y, 1.6, 1e-4);
		CHECK_NEAR(O.Head.Pose.Position.Z, 4.0, 1e-4);
		// rotation = yaw 90 * yaw 30 = yaw 120
		CHECK_NEAR(SmoothMath::QuatAngleDegrees(O.Head.Pose.Rotation, YawQuat(120.0)), 0.0, 0.01);
		// the local (pre projection) values are exposed too
		CHECK_NEAR(O.Head.LocalPose.Position.X, 1.0, 1e-4);
		CHECK_NEAR(SmoothMath::QuatAngleDegrees(O.Head.LocalPose.Rotation, YawQuat(30.0)), 0.0, 0.01);
		// right hand local (1.3, 1.2, 0.2) -> (10 + 0.2, 1.2, 5 - 1.3) = (10.2, 1.2, 3.7)
		CHECK_NEAR(O.RightHand.Pose.Position.X, 10.2, 1e-4);
		CHECK_NEAR(O.RightHand.Pose.Position.Z, 3.7, 1e-4);
		// virtual 1 local (0, 1.5, 1) -> (10 + 1, 1.5, 5)
		CHECK_NEAR(O.Virtuals[1].Pose.Position.X, 11.0, 1e-4);
		CHECK_NEAR(O.Virtuals[1].Pose.Position.Y, 1.5, 1e-4);
		CHECK_NEAR(O.Virtuals[1].Pose.Position.Z, 5.0, 1e-4);
		// physical is NOT projected: the real world HMD pose, yaw 40
		CHECK(O.bPhysicalUpdated);
		CHECK_NEAR(O.Physical.Pose.Position.X, 2.0, 1e-4);
		CHECK_NEAR(O.Physical.Pose.Position.Z, 3.0, 1e-4);
		// human presence follows the physical pose with yaw only, not the floor
		CHECK(O.bHumanPresenceBound);
		CHECK_NEAR(O.HumanPresence.Position.X, 2.0, 1e-4);
		CHECK_NEAR(O.HumanPresence.Position.Z, 3.0, 1e-4);
		CHECK_NEAR(SmoothMath::QuatAngleDegrees(O.HumanPresence.Rotation, YawQuat(40.0)), 0.0, 0.01);
	}

	// The floor moves (no new snapshot): the avatar follows. Floor B: (-3, 1, 2), yaw 0, scale 2.
	MovingFloorPose FloorB(Vec3(-3.0f, 1.0f, 2.0f), Quat());
	FloorB.Scale = Vec3(2.0f, 2.0f, 2.0f);
	Local += 0.01;
	CHECK(Interp.Tick(1.0f / 60.0f, Local, &FloorB));
	{
		const RemotePoseOutput& O = Interp.Output();
		// (-3, 1, 2) + 2 * (1, 1.6, 0) = (-1, 4.2, 2)
		CHECK_NEAR(O.Head.Pose.Position.X, -1.0, 1e-4);
		CHECK_NEAR(O.Head.Pose.Position.Y, 4.2, 1e-4);
		CHECK_NEAR(O.Head.Pose.Position.Z, 2.0, 1e-4);
		CHECK_NEAR(SmoothMath::QuatAngleDegrees(O.Head.Pose.Rotation, YawQuat(30.0)), 0.0, 0.01);
	}

	// Unresolved floor: head / hands / virtuals are held, the physical channel keeps advancing.
	const Vec3 HeldHead = Interp.Output().Head.Pose.Position;
	Local += 0.01;
	CHECK(!Interp.Tick(1.0f / 60.0f, Local, nullptr));
	CHECK(Interp.Output().bFloorHeld && !Interp.Output().Applied && !Interp.LastTickApplied());
	CHECK(Interp.Output().bPhysicalUpdated && !Interp.Output().bHumanPresenceBound);
	CHECK_NEAR(Interp.Output().Head.Pose.Position.X, HeldHead.X, 1e-6);
	CHECK_NEAR(Interp.Output().Head.Pose.Position.Y, HeldHead.Y, 1e-6);
	CHECK_NEAR(Interp.Output().Head.Pose.Position.Z, HeldHead.Z, 1e-6);
	// The two argument overload has no floor either.
	CHECK(!Interp.Tick(1.0f / 60.0f, Local + 0.01));
	CHECK(Interp.Output().bFloorHeld);
	// ReapplyLatest does nothing after a held tick.
	CHECK(!Interp.ReapplyLatestMovingFloor(FloorA));
	CHECK_NEAR(Interp.Output().Head.Pose.Position.X, HeldHead.X, 1e-6);

	// The floor resolves again.
	Local += 0.01;
	CHECK(Interp.Tick(1.0f / 60.0f, Local, &FloorA));
	CHECK_NEAR(Interp.Output().Head.Pose.Position.Z, 4.0, 1e-4);

	// ReapplyLatestMovingFloor: the same cached sample projected through a later floor pose, time fixed.
	MovingFloorPose FloorC(Vec3(0.0f, 0.0f, 0.0f), YawQuat(180.0));
	const Vec3 BeforeLocal = Interp.Output().Head.LocalPose.Position;
	CHECK(Interp.ReapplyLatestMovingFloor(FloorC));
	{
		const RemotePoseOutput& O = Interp.Output();
		// yaw 180: (x, y, z) -> (-x, y, -z)
		CHECK_NEAR(O.Head.Pose.Position.X, -1.0, 1e-4);
		CHECK_NEAR(O.Head.Pose.Position.Z, 0.0, 1e-4);
		CHECK_NEAR(O.RightHand.Pose.Position.X, -1.3, 1e-4);
		CHECK_NEAR(O.RightHand.Pose.Position.Z, -0.2, 1e-4);
		// virtual 1 local (0, 1.5, 1) -> (0, 1.5, -1)
		CHECK_NEAR(O.Virtuals[1].Pose.Position.Z, -1.0, 1e-4);
		CHECK_NEAR(O.Head.LocalPose.Position.X, BeforeLocal.X, 1e-6); // local sample untouched
		CHECK_NEAR(SmoothMath::QuatAngleDegrees(O.Head.Pose.Rotation, YawQuat(210.0)), 0.0, 0.01);
	}

	// Leaving the floor: the flag change flushes the buffers; world poses are used as received and a floor
	// pointer is ignored for them. ReapplyLatest does nothing for a non-floor pose.
	Feed(15, All);
	CHECK(!Interp.IsMovingFloorLocal());
	CHECK(Interp.Tick(1.0f / 60.0f, Local + 0.001, &FloorA));
	CHECK_NEAR(Interp.Output().Head.Pose.Position.X, 1.0, 1e-4);
	CHECK_NEAR(Interp.Output().Head.Pose.Position.Z, 0.0, 1e-4);
	CHECK(!Interp.Output().bHumanPresenceBound);
	CHECK(!Interp.ReapplyLatestMovingFloor(FloorA));
	CHECK_NEAR(Interp.Output().Head.Pose.Position.X, 1.0, 1e-4);
}

// ---------------------------------------------------------------------------
// Object owner change (UE extension: object poses are ordered by the server's PoseTime, not by the per owner seq)
// ---------------------------------------------------------------------------

struct OwnerChangeResult
{
	double ConvergenceSeconds = -1.0; // from the first pose of the new owner to a settled match with its trajectory
	double MaxXDrop = 0.0;            // largest backwards step of X (both trajectories increase in X)
	double MaxRenderTimeRegress = 0.0; // largest backwards step of the render server time
	double MaxDelayAfterChange = 0.0;
	double DelayBeforeChange = 0.0;
	bool bOldPoseShown = false;       // the output still shows the old owner's trajectory 1 s after the new owner's first pose
};

// Owner A (seq ~500, X = t - 1, Y = 0) is replaced by B at server time 4.0: the server re-broadcasts A's last pose
// (owner B, same PoseTime) and B starts sending 0.5 s after A's last pose (seq from FirstSeqB, PoseTime continues A's, a different
// trajectory 0.6 m away: X = 3.5 + 0.5 * (t - 4.4), Y = 0.5; no teleport detection).
OwnerChangeResult RunOwnerChange(bool bObjectPath, uint16_t FirstSeqB)
{
	constexpr double Latency = 0.03;
	constexpr double ChangeTime = 4.0;
	constexpr double FirstPoseB = 4.4;
	constexpr double EndTime = 8.0;
	constexpr uint16_t FirstSeqA = 500;

	struct Msg
	{
		int Owner;
		double PoseTime;
		double Broadcast;
		uint16_t Seq;
		Vec3 Pos;
	};
	std::vector<Msg> Msgs;
	int K = 0;
	for (double Tp = 1.0; Tp < ChangeTime - 0.05; Tp += 0.1, ++K)
	{
		Msgs.push_back({1, Tp, Tp + Latency, static_cast<uint16_t>(FirstSeqA + K), Vec3(static_cast<float>(Tp - 1.0), 0, 0)});
	}
	const Msg LastA = Msgs.back();
	// Re-broadcast right after the ownership change: the pose of the previous owner, labelled with the new owner.
	Msgs.push_back({2, LastA.PoseTime, ChangeTime + Latency, LastA.Seq, LastA.Pos});
	K = 0;
	for (double Tp = FirstPoseB; Tp < EndTime; Tp += 0.1, ++K)
	{
		Msgs.push_back({2, Tp, Tp + Latency, static_cast<uint16_t>(FirstSeqB + K),
		                Vec3(static_cast<float>(3.5 + 0.5 * (Tp - FirstPoseB)), 0.5f, 0)});
	}
	std::stable_sort(Msgs.begin(), Msgs.end(), [](const Msg& L, const Msg& R) { return L.Broadcast < R.Broadcast; });

	const NetSyncSmoothingSettings Settings;
	NetSyncTimeEstimator Est;
	RemotePoseInterpolator Interp;
	Interp.InitializeForSingle(&Est, Settings, 10.0f);

	OwnerChangeResult R;
	const double ReceiveB = FirstPoseB + Latency + ServerToLocalOffset;
	bool bChanged = false;
	size_t Next = 0;
	double PrevX = -1e9;
	double PrevRender = -1e9;
	double LastBadTime = -1.0; // last tick that did not match B's trajectory
	bool bAnyAfter = false;
	for (double Local = 1.0 + ServerToLocalOffset; Local < EndTime + ServerToLocalOffset; Local += 1.0 / 60.0)
	{
		if (!bChanged && Local >= ChangeTime + ServerToLocalOffset + Latency)
		{
			bChanged = true;
			R.DelayBeforeChange = Interp.LastRenderDelaySeconds();
			if (!bObjectPath)
			{
				Interp.Clear(); // previous behaviour: every owner change clears the buffer
			}
		}
		while (Next < Msgs.size() && Msgs[Next].Broadcast + ServerToLocalOffset <= Local)
		{
			const Msg& M = Msgs[Next++];
			const double Arrival = M.Broadcast + ServerToLocalOffset;
			Est.OnRoomBroadcast(M.Broadcast, Arrival);
			if (bObjectPath)
			{
				Interp.AddObjectSnapshot(M.Owner, M.PoseTime, M.Pos, Quat(), M.Broadcast, Arrival);
			}
			else
			{
				Interp.AddSingleSnapshot(M.PoseTime, M.Seq, M.Pos, Quat(), M.Broadcast, Arrival);
			}
		}
		if (!Interp.Tick(1.0f / 60.0f, Local))
		{
			continue;
		}
		const double X = static_cast<double>(Interp.Output().Single.Pose.Position.X);
		const double Y = static_cast<double>(Interp.Output().Single.Pose.Position.Y);
		const double Render = Est.EstimateServerNow(Local) - Interp.LastRenderDelaySeconds();
		if (bChanged && Local >= ReceiveB)
		{
			R.MaxDelayAfterChange = std::max(R.MaxDelayAfterChange, Interp.LastRenderDelaySeconds());
			R.MaxXDrop = std::max(R.MaxXDrop, PrevX - X);
			R.MaxRenderTimeRegress = std::max(R.MaxRenderTimeRegress, PrevRender - Render);
		}
		PrevX = X;
		PrevRender = Render;
		if (Local >= ReceiveB)
		{
			bAnyAfter = true;
			const double Expected = 3.5 + 0.5 * (Render - FirstPoseB);
			if (std::fabs(X - Expected) > 0.05 || std::fabs(Y - 0.5) > 0.05)
			{
				LastBadTime = Local;
			}
			if (Local >= ReceiveB + 1.0 && Y < 0.25)
			{
				R.bOldPoseShown = true;
			}
		}
	}
	if (bAnyAfter && LastBadTime < EndTime + ServerToLocalOffset - 0.5)
	{
		// Settled: the first tick after the last mismatch (one frame granularity).
		R.ConvergenceSeconds = std::max(0.0, LastBadTime + 1.0 / 60.0 - ReceiveB);
	}
	return R;
}

void TestObjectOwnerChange()
{
	const OwnerChangeResult Fixed = RunOwnerChange(true, 3);
	const OwnerChangeResult Old = RunOwnerChange(false, 3);
	const OwnerChangeResult OldCloseSeq = RunOwnerChange(false, 495);
	std::printf("owner change (object path):         converge %.3f s, max X drop %.4f, max render-time regress %.4f s, "
	            "delay %.3f -> max %.3f s\n",
	            Fixed.ConvergenceSeconds, Fixed.MaxXDrop, Fixed.MaxRenderTimeRegress, Fixed.DelayBeforeChange,
	            Fixed.MaxDelayAfterChange);
	std::printf("owner change (old path, B seq 3):   converge %.3f s, max X drop %.4f, max render-time regress %.4f s, "
	            "delay %.3f -> max %.3f s, old pose still shown after 1 s: %d\n",
	            Old.ConvergenceSeconds, Old.MaxXDrop, Old.MaxRenderTimeRegress, Old.DelayBeforeChange, Old.MaxDelayAfterChange,
	            Old.bOldPoseShown ? 1 : 0);
	std::printf("owner change (old path, B seq 495): converge %.3f s, max X drop %.4f, max render-time regress %.4f s, "
	            "delay %.3f -> max %.3f s, old pose still shown after 1 s: %d\n",
	            OldCloseSeq.ConvergenceSeconds, OldCloseSeq.MaxXDrop, OldCloseSeq.MaxRenderTimeRegress,
	            OldCloseSeq.DelayBeforeChange, OldCloseSeq.MaxDelayAfterChange, OldCloseSeq.bOldPoseShown ? 1 : 0);

	CHECK(Fixed.ConvergenceSeconds >= 0.0 && Fixed.ConvergenceSeconds <= 0.4);
	CHECK(Fixed.MaxXDrop <= 1e-3);
	CHECK(Fixed.MaxRenderTimeRegress <= 0.02);
	CHECK(Fixed.MaxDelayAfterChange <= Fixed.DelayBeforeChange + 0.01);
	CHECK(!Fixed.bOldPoseShown);

	// The old path (seq ordering + Clear) leaves the object frozen on the previous owner's pose until the buffered pose is
	// far enough away to be taken for a teleport (seq 3), or until the new owner's sequence overtakes the old one (seq 495),
	// then it catches up late. The send interval estimate also counts the gap between the two owners' poses, which raises the
	// render delay and moves the render time backwards. (The re-broadcast does not feed the relay age here: it has the
	// previous owner's sequence, which the relay age sampling skips as already seen.)
	CHECK(Old.ConvergenceSeconds > 1.0 && Old.bOldPoseShown);
	CHECK(Old.MaxRenderTimeRegress > 0.05 && Old.MaxDelayAfterChange > Old.DelayBeforeChange + 0.05);
	CHECK(OldCloseSeq.ConvergenceSeconds > 1.0);

	// Object path details: a re-broadcast / duplicate is dropped, Clear() keeps the last PoseTime, ResetObjectStream forgets it.
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(&Est, NetSyncSmoothingSettings(), 10.0f);
		Interp.AddObjectSnapshot(1, 5.0, Vec3(1, 0, 0), Quat(), 5.0, 105.0);
		Interp.AddObjectSnapshot(2, 5.0, Vec3(9, 0, 0), Quat(), 5.2, 105.2); // same PoseTime: dropped
		CHECK(Interp.Tick(0.016f, 105.3));
		CHECK_NEAR(Interp.Output().Single.Pose.Position.X, 1.0, 1e-6);
		Interp.Clear();
		Interp.AddObjectSnapshot(2, 4.0, Vec3(9, 0, 0), Quat(), 5.3, 105.3); // older than before Clear: dropped
		CHECK(!Interp.HasAnySnapshot());
		Interp.ResetObjectStream();
		Interp.AddObjectSnapshot(2, 4.0, Vec3(9, 0, 0), Quat(), 5.3, 105.3);
		CHECK(Interp.HasAnySnapshot());
		CHECK(Interp.Tick(0.016f, 105.4));
		CHECK_NEAR(Interp.Output().Single.Pose.Position.X, 9.0, 1e-6);
	}
	// The first state of a new owner, and the first one after Clear(), do not feed the relay age estimate.
	{
		NetSyncTimeEstimator Est;
		RemotePoseInterpolator Interp;
		Interp.InitializeForSingle(&Est, NetSyncSmoothingSettings(), 10.0f);
		for (int Index = 0; Index < 10; ++Index)
		{
			const double Tp = 5.0 + 0.1 * Index;
			Est.OnRoomBroadcast(Tp + 0.02, Tp + 0.02 + ServerToLocalOffset);
			Interp.AddObjectSnapshot(1, Tp, Vec3(static_cast<float>(Index), 0, 0), Quat(), Tp + 0.02, Tp + 0.02 + ServerToLocalOffset);
		}
		const double Now = 5.92 + ServerToLocalOffset;
		Interp.Tick(0.016f, Now);
		const double Before = Interp.LastRenderDelaySeconds();
		Interp.AddObjectSnapshot(2, 5.95, Vec3(10, 0, 0), Quat(), 6.35, Now + 0.01); // owner change, age 0.4 s
		Interp.Tick(0.016f, Now + 0.02);
		CHECK_NEAR(Interp.LastRenderDelaySeconds(), Before, 0.01);
		Interp.Clear();
		Interp.AddObjectSnapshot(2, 6.0, Vec3(11, 0, 0), Quat(), 6.45, Now + 0.1); // first after Clear, age 0.45 s
		Interp.Tick(0.016f, Now + 0.11);
		CHECK_NEAR(Interp.LastRenderDelaySeconds(), Before, 0.01);
		Interp.AddObjectSnapshot(2, 6.1, Vec3(12, 0, 0), Quat(), 6.55, Now + 0.2); // same owner, age 0.45 s: measured
		Interp.Tick(0.016f, Now + 0.21);
		CHECK(Interp.LastRenderDelaySeconds() > Before + 0.2);
	}
}

} // namespace

int main()
{
	TestMath();
	TestEwma();
	TestTimeEstimator();
	TestSendIntervalEstimator();
	TestSequenceUtil();
	TestRelayAgeEnvelope();
	TestSnapshotBuffer();
	TestPoseChannel();
	TestSingleObjectPipeline();
	TestObjectOwnerChange();
	TestAvatar();
	TestMovingFloorAvatar();
	std::printf("%d checks, %d failures\n", GChecks, GFailures);
	if (GFailures == 0)
	{
		std::printf("SMOOTHING UNIT TESTS PASSED\n");
		return 0;
	}
	return 1;
}
