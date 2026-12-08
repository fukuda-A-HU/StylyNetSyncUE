// NetSyncHandPoseNormalizer.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync Internal Scripts/HandPoseNormalizer.cs (Apache-2.0), modified: the Unity
// MonoBehaviour that drives a hand Transform from the XRHandSubsystem wrist joint becomes a plain state
// machine object. It does not touch any scene component and does not query any XR API: the owner
// (UNetSyncAvatarComponent) feeds it the wrist pose / tracked flag every frame and applies the result.
// That keeps the state machine free of engine services so it can be unit tested.
//
// State machine (identical to the original):
//   Unknown / ControllerMode --tracked--> Tracking                       (event: tracking restored)
//   Tracking --not tracked--> PendingLostCheck
//   PendingLostCheck --tracked--> Tracking                               (event: tracking restored)
//   PendingLostCheck --not tracked for 3 frames--> ControllerMode        (a controller supplies the pose; no event)
//                                                 or TrueLost            (event: tracking lost; the hand pose is
//                                                                          held relative to the head)
//   PendingLostCheck --controller becomes active--> ControllerMode       (no event: no loss was reported yet)
//   TrueLost --tracked--> Tracking                                       (event: tracking restored)
//   TrueLost --controller becomes active--> ControllerMode               (event: tracking restored, which pairs the
//                                                                          earlier loss event; the held pose is dropped)
// A tracked hand whose wrist pose stays bit-identical for 0.1 s is treated as not tracked (frozen runtime).
#pragma once

#include "CoreMinimal.h"

class FNetSyncHandPoseNormalizer
{
public:
	enum class EState : uint8
	{
		/** Not yet initialized or no hand tracker available. */
		Unknown,
		/** The hand is tracked. */
		Tracking,
		/** Waiting to confirm that tracking is really lost (3 frame delay). */
		PendingLostCheck,
		/** Tracking is really lost: the hand pose is held relative to the head. */
		TrueLost,
		/** A motion controller supplies the pose. */
		ControllerMode
	};

	struct FInput
	{
		/** A hand tracker implementation exists (Unity: a running XRHandSubsystem). */
		bool bTrackerAvailable = false;
		/** The tracker reports the hand as tracked and delivered a wrist pose this frame. */
		bool bRawTracked = false;
		/**
		 * Wrist pose in WORLD space (valid when bRawTracked): this is what is sent, applied to the hand and what the held pose
		 * of a lost hand is derived from.
		 */
		FTransform WristWorld = FTransform::Identity;
		/**
		 * The same wrist pose in TRACKING space as the hand tracker reports it (valid when bRawTracked). Only the stale pose
		 * check reads it: a tracked hand that stays still while the rig moves (locomotion, moving floor) changes in world
		 * space but not in tracking space, and must not be mistaken for a moving hand (Unity: the XRHandSubsystem joint pose
		 * is rig relative as well).
		 */
		FTransform WristTracking = FTransform::Identity;
		bool bHasHead = false;
		FTransform HeadWorld = FTransform::Identity;
		/** A motion controller supplies a tracked pose for this hand (Unity: TrackedPoseDriver enabled). */
		bool bControllerActive = false;
		/** Monotonic seconds. */
		double NowSeconds = 0.0;
	};

	struct FResult
	{
		/** The normalizer wants this world pose to be used as the hand pose (wrist pose, or the held pose while lost). */
		bool bHasHandPose = false;
		FTransform HandPoseWorld = FTransform::Identity;
		/** A tracking state change event is due (Unity: OnTrackingStateChanged). */
		bool bHasEvent = false;
		/** true = acquired / restored, false = lost. Valid when bHasEvent. */
		bool bEventTracking = false;
	};

	/** Frames to wait before a loss is confirmed (Unity: LostCheckDelayFrames). */
	static constexpr int32 LostCheckDelayFrames = 3;
	/** Sustained no change before a tracked hand is treated as lost (Unity: PoseStaleSeconds). */
	static constexpr double PoseStaleSeconds = 0.1;
	/** Only a bit-identical position repeat stays under this (Unity: PoseStaleEpsilon 1e-6 m = 1e-4 cm). */
	static constexpr double PoseStaleEpsilonCm = 1.0e-4;
	/** Degrees; only a bit-identical rotation repeat stays under this (Unity: PoseStaleRotEpsilon). */
	static constexpr double PoseStaleRotEpsilonDegrees = 1.0e-3;

	/** Runs one frame. */
	FResult Update(const FInput& Input);

	/** Back to Unknown (e.g. when the HMD goes away). Does not emit an event. */
	void Reset();

	EState GetState() const { return State; }

private:
	/** Unity UpdateHandTrackingState. Returns true when an event is due and fills bOutTracking. */
	bool UpdateState(const FInput& Input, bool& bOutTracking);
	bool IsWristPoseStale(const FInput& Input);

	EState State = EState::Unknown;
	int32 LostCheckFrameCount = 0;

	// Last wrist pose that was handed out (Unity: the hand Transform keeps its last pose).
	bool bHasLastHandPose = false;
	FTransform LastHandPoseWorld = FTransform::Identity;

	// Pose staleness detection.
	bool bStaleHasLast = false;
	FVector StaleLastPosition = FVector::ZeroVector;
	FQuat StaleLastRotation = FQuat::Identity;
	double StaleUnchangedSince = 0.0;

	// Hand pose relative to the head, recorded when a loss was confirmed.
	FTransform LostOffsetFromHead = FTransform::Identity;
};
