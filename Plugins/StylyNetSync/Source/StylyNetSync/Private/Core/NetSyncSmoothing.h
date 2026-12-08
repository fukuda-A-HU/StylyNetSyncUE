// NetSyncSmoothing.h
// Ported from STYLY-NetSync NetSyncSmoothing.cs and the Transform-independent part of
// NetSyncTransformApplier.cs (Apache-2.0), modified: UnityEngine types replaced by
// Wire::Vec3 / Wire::Quat (Unity space, meters, Y-up, left-handed), the Unity Mathf /
// Vector3 / Quaternion functions re-implemented in SmoothMath, the high-resolution clock
// (NetSyncClock) replaced by explicit time arguments, and Transform bindings replaced by
// an output struct that the engine layer applies. Original:
// https://github.com/styly-dev/STYLY-NetSync (commit f9ec825).
//
// Engine independent (std only), no threads. All time values are seconds (double).
// "Local" times come from one monotonic clock of the caller (UE: FPlatformTime::Seconds());
// "server" times are the server's monotonic clock carried in the pose messages.
//
// Moving floor (phase 2): when the latest snapshot carries PoseFlags::MovingFloorLocal the head, hands
// and virtuals are floor-local. Tick() projects them through the floor pose the caller passes in
// (NetSyncTransformApplier.ApplyBinding: position = floor.TransformPoint, rotation = floor.rotation *
// local), holds them while no floor is available (Output().bFloorHeld) and
// ReapplyLatestMovingFloor() re-projects the cached samples after the floor moved again in the same
// frame. See NetSyncMovingFloor.h for how the floor pose reaches the caller.

#pragma once

#include "NetSyncMovingFloor.h"
#include "NetSyncWire.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace StylyNetSync
{
namespace Core
{

// ---------------------------------------------------------------------------
// Unity math equivalents
// ---------------------------------------------------------------------------

namespace SmoothMath
{
float Clamp01(float Value);
/** Mathf.Lerp (t clamped). */
float Lerp(float A, float B, float T);
Wire::Vec3 Vec3LerpUnclamped(const Wire::Vec3& A, const Wire::Vec3& B, float T);
/** Vector3.Lerp (t clamped to 0..1). */
Wire::Vec3 Vec3Lerp(const Wire::Vec3& A, const Wire::Vec3& B, float T);
float Vec3Distance(const Wire::Vec3& A, const Wire::Vec3& B);
float QuatDot(const Wire::Quat& A, const Wire::Quat& B);
/** Quaternion.Angle in degrees (always the shortest arc, 0..180). */
float QuatAngleDegrees(const Wire::Quat& A, const Wire::Quat& B);
/** Quaternion.Normalize (zero quaternion becomes identity). */
Wire::Quat QuatNormalize(const Wire::Quat& Q);
/** Quaternion.SlerpUnclamped: shortest path (negates B when dot < 0), nlerp when nearly parallel. */
Wire::Quat QuatSlerpUnclamped(const Wire::Quat& A, const Wire::Quat& B, float T);
/** Quaternion.Slerp (t clamped to 0..1). */
Wire::Quat QuatSlerp(const Wire::Quat& A, const Wire::Quat& B, float T);
} // namespace SmoothMath

// ---------------------------------------------------------------------------
// Estimators
// ---------------------------------------------------------------------------

struct PoseSampleData
{
	Wire::Vec3 Position;
	Wire::Quat Rotation;

	PoseSampleData() = default;
	PoseSampleData(const Wire::Vec3& InPosition, const Wire::Quat& InRotation) : Position(InPosition), Rotation(InRotation) {}
};

/** Exponentially weighted moving mean / standard deviation with a time constant in seconds. */
class EwmaMeanStd
{
public:
	explicit EwmaMeanStd(double TauSeconds);

	double Mean() const { return MeanValue; }
	double StdDev() const;
	bool Initialized() const { return InitializedFlag; }

	void Reset();
	void AddSample(double X, double DtSeconds);

private:
	double Tau;
	bool InitializedFlag = false;
	double MeanValue = 0.0;
	double MeanSq = 0.0;
};

/**
 * Estimates the offset between the local clock and the server clock from room broadcasts
 * (localReceiveTime - serverBroadcastTime) and its jitter. One instance is shared by all
 * remote avatars / objects of a connection (owned by the manager).
 */
class NetSyncTimeEstimator
{
public:
	explicit NetSyncTimeEstimator(double TauSeconds = 1.0);

	bool IsReady() const { return OffsetStats.Initialized(); }
	double OffsetJitterStdSeconds() const { return OffsetStats.StdDev(); }

	void Reset();

	/** Call for every received MSG_ROOM_POSE (and room-objects) broadcast. */
	void OnRoomBroadcast(double ServerBroadcastTime, double LocalReceiveTime);

	/** Server time corresponding to LocalNow (LocalNow itself until the first broadcast). */
	double EstimateServerNow(double LocalNow) const;

	double ComputeDynamicBufferMultiplier(double SendIntervalSeconds, double BaseMultiplier, bool DynamicEnabled,
	                                      double Tolerance, double MinMultiplier, double MaxMultiplier) const;

private:
	EwmaMeanStd OffsetStats;
	double LastLocalReceiveTime = 0.0;
	bool HasLast = false;
};

/** Estimates the sender's pose interval from consecutive pose times. */
class SendIntervalEstimator
{
public:
	explicit SendIntervalEstimator(double TauSeconds = 2.0);

	void Reset();
	void OnPoseTime(double PoseTime);
	/** Forgets the previous pose time (the next OnPoseTime adds no interval sample) but keeps the statistics. */
	void BreakChain() { HasLast = false; }
	double EstimatedIntervalSeconds(double Fallback) const;

private:
	EwmaMeanStd DtStats;
	double LastPoseTime = 0.0;
	bool HasLast = false;
};

struct SequenceUtil
{
	/** True when A comes strictly after B (RFC 1982 serial arithmetic, handles 65535 -> 0). */
	static bool IsNewer(uint16_t A, uint16_t B);
};

/**
 * Tracks how long poses sit on the server before relay (broadcastTime - poseTime) as a slowly
 * decaying maximum: rises are instant, it shrinks by 50 ms per second.
 */
class RelayAgeEnvelope
{
public:
	void Reset();
	void AddSample(double AgeSeconds, double LocalNow);
	double Current(double LocalNow) const;

private:
	double Decayed(double LocalNow) const;

	double Envelope = 0.0;
	double LastSampleTime = 0.0;
	bool Has = false;
};

// ---------------------------------------------------------------------------
// Snapshot buffer and channel
// ---------------------------------------------------------------------------

enum class SampleState
{
	Empty,
	HoldSingle,
	Interpolating,
	Extrapolating
};

struct PoseSnapshot
{
	double Time = 0.0;
	uint16_t Seq = 0;
	PoseSampleData Pose;

	PoseSnapshot() = default;
	PoseSnapshot(double InTime, uint16_t InSeq, const PoseSampleData& InPose) : Time(InTime), Seq(InSeq), Pose(InPose) {}
};

struct PoseSample
{
	SampleState State = SampleState::Empty;
	PoseSampleData Target;
	float LinearSpeed = 0.0f;
	float AngularSpeedDeg = 0.0f;
};

/** Fixed-capacity, time-ordered snapshot ring (oldest dropped when full). */
class PoseSnapshotBuffer
{
public:
	explicit PoseSnapshotBuffer(int Capacity);

	int Count() const { return CountValue; }
	const PoseSnapshot& Newest() const { return Items[static_cast<size_t>(CountValue - 1)]; }
	const PoseSnapshot& At(int Index) const { return Items[static_cast<size_t>(Index)]; }

	void Clear() { CountValue = 0; }

	/** Appends; returns false (and drops it) for a duplicate / out-of-order snapshot. */
	bool Add(const PoseSnapshot& Snap);

	bool TryGetBracket(double RenderTime, int& FromIdx, int& ToIdx, double& T) const;

private:
	static bool SequenceLE(uint16_t A, uint16_t B);

	std::vector<PoseSnapshot> Items;
	int CountValue = 0;
};

/** Per-channel smoothing parameters. Defaults equal the C# PoseChannelSettings. */
class PoseChannelSettings
{
public:
	/** Maximum time to extrapolate beyond the newest snapshot. */
	double MaxExtrapolationSeconds = 0.05;
	/** Whether to apply the second-phase exponential smoothing after interpolation. */
	bool EnableSecondPhaseSmoothing = true;
	float TauMinSeconds = 0.02f;
	float TauMaxSeconds = 0.08f;
	/** Teleport detection (buffer is flushed and the pose snaps). */
	float TeleportDistanceMeters = 2.0f;
	float TeleportAngleDegrees = 140.0f;
	float MaxReasonableSpeed = 15.0f;
	float MaxReasonableAngularSpeed = 2000.0f;

	/** Linear speed (m/s) at which TauMin is used. Setter clamps to >= 0.001. */
	float SpeedForTauMin() const { return SpeedForTauMinValue; }
	void SetSpeedForTauMin(float Value);
	/** Angular speed (deg/s) at which TauMin is used. Setter clamps to >= 0.001. */
	float AngularSpeedForTauMin() const { return AngularSpeedForTauMinValue; }
	void SetAngularSpeedForTauMin(float Value);

private:
	float SpeedForTauMinValue = 2.0f;
	float AngularSpeedForTauMinValue = 360.0f;
};

/** Defaults equal the C# NetSyncSmoothingSettings. */
struct NetSyncSmoothingSettings
{
	double BaseBufferMultiplier = 1.3;
	bool DynamicBuffer = true;
	double DynamicTolerance = 0.3;
	double MinBufferMultiplier = 1.25;
	double MaxBufferMultiplier = 2.0;

	PoseChannelSettings Physical;
	PoseChannelSettings Head;
	PoseChannelSettings Right;
	PoseChannelSettings Left;
	PoseChannelSettings Virtual;

	NetSyncSmoothingSettings();
};

/** Snapshot interpolation + bounded extrapolation + adaptive exponential smoothing of one pose. */
class PoseChannel
{
public:
	/** The settings are copied. */
	explicit PoseChannel(const PoseChannelSettings& InSettings, int Capacity = 32);

	void Clear();
	/** Feeds one snapshot (rotation normalized; teleports flush the buffer). */
	void AddSnapshot(double PoseTime, uint16_t Seq, const PoseSampleData& Pose);
	/** Samples at RenderServerTime and advances the smoothed pose by DeltaTime. */
	PoseSampleData Tick(double RenderServerTime, float DeltaTime);

	/** True once a pose exists (false after Clear() until the next snapshot). */
	bool HasCurrent() const { return HasCurrentFlag; }
	const PoseSampleData& Current() const { return CurrentPose; }
	int BufferedCount() const { return Buffer.Count(); }

	/** Raw (pre second-phase smoothing) sample; exposed for tests. */
	PoseSample Sample(double RenderServerTime) const;

private:
	float EvaluateAdaptiveTau(float LinearSpeed, float AngularSpeedDeg) const;

	PoseSnapshotBuffer Buffer;
	PoseChannelSettings Settings;
	bool HasCurrentFlag = false;
	PoseSampleData CurrentPose;
};

// ---------------------------------------------------------------------------
// Remote pose interpolator (NetSyncTransformApplier without the Transform bindings)
// ---------------------------------------------------------------------------

/** Result for one body part after the last Tick(). */
struct RemoteChannelOutput
{
	/** The most recent snapshot flagged this part as valid (PoseFlags.*Valid). Use for visibility. */
	bool Valid = false;
	/** Pose holds meaningful data (the channel has received a snapshot since the last Clear). */
	bool HasPose = false;
	/**
	 * Smoothed pose, Unity space, absolute world space. For a MovingFloorLocal snapshot this is LocalPose
	 * projected through the floor pose given to Tick() / ReapplyLatestMovingFloor() (head / hands /
	 * virtuals); the physical channel is never projected. While the floor is unavailable the previous
	 * value is kept (see RemotePoseOutput::bFloorHeld).
	 */
	PoseSampleData Pose;
	/** The smoothed pose before the floor projection (floor-local for floor channels, else == Pose). */
	PoseSampleData LocalPose;
};

struct RemotePoseOutput
{
	/**
	 * True when the last Tick() produced output for head / hands / virtuals (false before the first
	 * snapshot / without estimator, and while a floor-local pose is held: bFloorHeld).
	 */
	bool Applied = false;
	/** PoseFlags::MovingFloorLocal of the latest snapshot: head/hands/virtuals are floor-local. */
	bool MovingFloorLocal = false;
	/**
	 * MovingFloorLocal snapshot but no floor pose was passed to Tick(): head, hands and virtuals were NOT
	 * advanced (the previous Pose values stay valid, nothing must be applied). The caller keeps the
	 * visibility of hands as is (NetSyncAvatar.ApplyRemoteHandVisibility does the same).
	 */
	bool bFloorHeld = false;
	/** The physical channel was ticked by the last Tick() (also while the floor is held). */
	bool bPhysicalUpdated = false;
	/**
	 * Human Presence of a floor-riding client (NetSyncManager.UpdateBoundHumanPresenceFromPhysical):
	 * valid when MovingFloorLocal and the floor was applied. The marker sits at the smoothed physical
	 * HMD position (the real world position, NOT carried by the floor) with the yaw of the physical
	 * rotation only; apply it immediately (no further smoothing). For clients that are not on a floor
	 * the presence is driven from the physical channel by the caller as before.
	 */
	bool bHumanPresenceBound = false;
	PoseSampleData HumanPresence;

	// Avatar mode. Physical is the smoothed physical pose (see Wire::ReconstructPhysicalPose).
	RemoteChannelOutput Physical;
	RemoteChannelOutput Head;
	RemoteChannelOutput RightHand;
	RemoteChannelOutput LeftHand;
	std::vector<RemoteChannelOutput> Virtuals;

	// Single-object mode.
	RemoteChannelOutput Single;
};

class RemotePoseInterpolator
{
public:
	/**
	 * Avatar mode (head / right / left / physical / VirtualCount virtual transforms). Estimator is
	 * NOT owned and must outlive this object; null makes AddSnapshot/Tick no-ops (as in C#).
	 * Resets all state.
	 */
	void InitializeForAvatar(NetSyncTimeEstimator* Estimator, const NetSyncSmoothingSettings& Settings, float SendRateHz,
	                         int VirtualCount);

	/** Single-object mode (NetSyncObject, human presence): one channel using Settings.Physical. */
	void InitializeForSingle(NetSyncTimeEstimator* Estimator, const NetSyncSmoothingSettings& Settings, float SendRateHz);

	/**
	 * Avatar mode: ingest one received pose (from MSG_ROOM_POSE; Data.RelayBroadcastTime should be
	 * stamped with the room broadcast time by the caller). Stealth poses clear everything.
	 */
	void AddSnapshot(const Wire::ClientTransformData& Data, double LocalNow);

	/** Single-object mode: ingest one object pose (BroadcastTime = room-objects broadcast time, 0 if unknown). */
	void AddSingleSnapshot(double PoseTime, uint16_t PoseSeq, const Wire::Vec3& Position, const Wire::Quat& Rotation,
	                       double BroadcastTime, double LocalNow);

	/**
	 * Single-object mode, UE extension (Unity orders object poses by sequence, which differs per owner): ingest one
	 * object pose ordered by the server's monotonic PoseTime instead of the sequence (the buffer gets seq 0).
	 * States whose PoseTime is not newer than the last accepted one (re-broadcasts of the previous owner's last pose
	 * after an owner change, duplicates) are dropped without a relay age sample. The first accepted state of a
	 * different OwnerClientNo (or the first one after Clear()) does not feed the relay age estimate either. The last accepted PoseTime survives
	 * Clear(); ResetObjectStream() (and the Initialize functions) forget it.
	 */
	void AddObjectSnapshot(int OwnerClientNo, double PoseTime, const Wire::Vec3& Position, const Wire::Quat& Rotation,
	                       double BroadcastTime, double LocalNow);

	/** Forgets the last accepted object PoseTime / owner (new stream: room change, session loss). */
	void ResetObjectStream();

	void Clear();

	/**
	 * Advances every channel to the render time derived from LocalNow and updates Output().
	 * DeltaTime is the frame time (drives the second-phase smoothing). Returns Output().Applied.
	 * Equivalent to Tick(DeltaTime, LocalNow, nullptr): a MovingFloorLocal snapshot is held (no floor).
	 */
	bool Tick(float DeltaTime, double LocalNow);

	/**
	 * NetSyncTransformApplier.Tick(deltaTime, localNow, movingFloor). MovingFloor is the CURRENT world pose
	 * of the floor the sender stands on (null = unresolved) and is only used when IsMovingFloorLocal().
	 * With a floor the head / hands / virtuals are projected into world space; without one they are held
	 * (bFloorHeld, return false) while the physical channel still advances. Non-floor snapshots behave
	 * exactly like the two argument overload. Game thread only.
	 */
	bool Tick(float DeltaTime, double LocalNow, const MovingFloorPose* MovingFloor);

	/**
	 * NetSyncTransformApplier.ReapplyLatestMovingFloor: projects the samples of the last Tick() again
	 * through MovingFloor without advancing time (call it after the floor moved later in the same frame,
	 * Unity: MovingFloorLateApplier in LateUpdate). Updates Output().*.Pose of head / hands / virtuals.
	 * False (nothing changed) unless the last Tick() applied a MovingFloorLocal pose.
	 */
	bool ReapplyLatestMovingFloor(const MovingFloorPose& MovingFloor);
	/** The last Tick() applied head / hands / virtuals (NetSyncTransformApplier.LastTickApplied). */
	bool LastTickApplied() const { return LastTickAppliedFlag; }

	/** True once any snapshot was ingested; skip Tick() while false (an empty channel samples as origin). */
	bool HasAnySnapshot() const { return HasAnySnapshotFlag; }
	bool IsMovingFloorLocal() const { return MovingFloorLocalFlag; }
	const RemotePoseOutput& Output() const { return OutputData; }

	/** Diagnostics: the render delay (seconds) used by the last Tick(). */
	double LastRenderDelaySeconds() const { return LastRenderDelay; }

private:
	void SampleRelayAge(double BroadcastTime, double PoseTime, uint16_t PoseSeq, double LocalNow);
	void ResetCommon();
	void ClearLastSamples();
	static void FillOutput(RemoteChannelOutput& Out, PoseChannel& Channel, const PoseSampleData& Pose, bool Valid,
	                       const MovingFloorPose* Floor);
	static void ProjectOutput(RemoteChannelOutput& Out, const MovingFloorPose& Floor);

	NetSyncTimeEstimator* TimeEstimator = nullptr;
	NetSyncSmoothingSettings Settings;
	SendIntervalEstimator IntervalEstimator;
	double ConfiguredSendIntervalSeconds = 0.1;

	RelayAgeEnvelope RelayAge;
	uint16_t LastRelaySeq = 0;
	double LastRelayPoseTime = 0.0;
	bool HasRelaySample = false;
	// AddObjectSnapshot stream state (kept across Clear()).
	bool HasObjectStream = false;
	double LastObjectPoseTime = 0.0;
	int LastObjectOwner = 0;
	bool HasObjectOwner = false; // false after Clear(): the next state counts as an owner change for the relay age

	std::unique_ptr<PoseChannel> Physical;
	std::unique_ptr<PoseChannel> Head;
	std::unique_ptr<PoseChannel> RightHand;
	std::unique_ptr<PoseChannel> LeftHand;
	std::vector<std::unique_ptr<PoseChannel>> Virtuals;
	std::unique_ptr<PoseChannel> SingleChannel;

	bool HasAnySnapshotFlag = false;
	bool MovingFloorLocalFlag = false;
	bool LastTickAppliedFlag = false;
	// A sample of the channel was produced since the last Clear (NetSyncTransformApplier._has*Sample).
	bool HasHeadSample = false;
	bool HasRightSample = false;
	bool HasLeftSample = false;
	std::vector<bool> HasVirtualSamples;
	uint8_t LastFlags = 0;
	size_t LastVirtualCount = 0;
	double LastRenderDelay = 0.0;
	RemotePoseOutput OutputData;
};

} // namespace Core
} // namespace StylyNetSync
