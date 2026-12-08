// NetSyncHandPoseNormalizer.cpp
// Part of the STYLY-NetSync Unreal Engine port.
// Ported from STYLY-NetSync Internal Scripts/HandPoseNormalizer.cs (Apache-2.0), modified for Unreal Engine
// (see the header).
#include "UE/NetSyncHandPoseNormalizer.h"

void FNetSyncHandPoseNormalizer::Reset()
{
	State = EState::Unknown;
	LostCheckFrameCount = 0;
	bHasLastHandPose = false;
	bStaleHasLast = false;
	StaleUnchangedSince = 0.0;
}

FNetSyncHandPoseNormalizer::FResult FNetSyncHandPoseNormalizer::Update(const FInput& Input)
{
	FResult Result;

	// ----- Pose (Unity LateUpdate) -----
	switch (State)
	{
	case EState::TrueLost:
		// A controller took over (and the hand is not tracked): stop holding the pose, the controller drives the hand.
		if (Input.bControllerActive && !Input.bRawTracked)
		{
			break;
		}
		// Maintain the head relative position.
		if (Input.bHasHead)
		{
			Result.bHasHandPose = true;
			Result.HandPoseWorld = LostOffsetFromHead * Input.HeadWorld;
		}
		break;

	case EState::ControllerMode:
		// The controller supplies the pose; only the state is checked.
		break;

	default:
		if (Input.bTrackerAvailable && Input.bRawTracked)
		{
			// Hand tracking mode: the wrist pose is the hand pose.
			Result.bHasHandPose = true;
			Result.HandPoseWorld = Input.WristWorld;
			bHasLastHandPose = true;
			LastHandPoseWorld = Input.WristWorld;
		}
		else if ((State == EState::Tracking || State == EState::PendingLostCheck) && bHasLastHandPose && !Input.bControllerActive)
		{
			// Unity: the hand Transform keeps its last pose while the loss is being confirmed (unless a
			// controller already supplies a pose).
			Result.bHasHandPose = true;
			Result.HandPoseWorld = LastHandPoseWorld;
		}
		break;
	}

	// ----- State (Unity UpdateHandTrackingState, called after the pose was applied) -----
	bool bTracking = false;
	if (UpdateState(Input, bTracking))
	{
		Result.bHasEvent = true;
		Result.bEventTracking = bTracking;
	}
	return Result;
}

bool FNetSyncHandPoseNormalizer::IsWristPoseStale(const FInput& Input)
{
	if (!Input.bRawTracked)
	{
		bStaleHasLast = false;
		return false;
	}

	const double Now = Input.NowSeconds;
	if (!bStaleHasLast)
	{
		bStaleHasLast = true;
		StaleLastPosition = Input.WristTracking.GetLocation();
		StaleLastRotation = Input.WristTracking.GetRotation();
		StaleUnchangedSince = Now;
		return false;
	}

	// Position OR rotation change counts as movement (a wrist turning in place is not stale).
	const FVector Position = Input.WristTracking.GetLocation();
	const FQuat Rotation = Input.WristTracking.GetRotation();
	const double AngleDegrees = FMath::RadiansToDegrees(StaleLastRotation.AngularDistance(Rotation));
	const bool bMoved = FVector::Dist(Position, StaleLastPosition) > PoseStaleEpsilonCm || AngleDegrees > PoseStaleRotEpsilonDegrees;
	if (bMoved)
	{
		StaleLastPosition = Position;
		StaleLastRotation = Rotation;
		StaleUnchangedSince = Now;
		return false;
	}
	return (Now - StaleUnchangedSince) >= PoseStaleSeconds;
}

bool FNetSyncHandPoseNormalizer::UpdateState(const FInput& Input, bool& bOutTracking)
{
	// No hand tracker: back to Unknown (a controller session stays in ControllerMode).
	if (!Input.bTrackerAvailable)
	{
		if (State != EState::Unknown && State != EState::ControllerMode)
		{
			State = EState::Unknown;
			LostCheckFrameCount = 0;
		}
		// Re-init the staleness check on the next available frame, so a tracker drop / reacquire is not
		// misread as a frozen pose from before the gap.
		bStaleHasLast = false;
		return false;
	}

	// A frozen (stale) wrist pose while "tracked" stays true counts as not tracked.
	const bool bPoseStale = IsWristPoseStale(Input);
	const bool bTracked = Input.bRawTracked && !bPoseStale;

	// A controller that supplies a pose ends the "lost" phase at once. Without this, putting the hand down to pick up a
	// controller (the typical sequence) would leave the hand held at the head and disabled for good: ControllerMode only
	// left through "tracked". A reported loss is paired with a restored event so that the hand is valid again.
	if (!bTracked && Input.bControllerActive && (State == EState::TrueLost || State == EState::PendingLostCheck))
	{
		const bool bReportedLost = State == EState::TrueLost;
		State = EState::ControllerMode;
		LostCheckFrameCount = 0;
		if (bReportedLost)
		{
			bOutTracking = true;
			return true;
		}
		return false;
	}

	switch (State)
	{
	case EState::Unknown:
	case EState::ControllerMode:
		if (bTracked)
		{
			State = EState::Tracking;
			bOutTracking = true;
			return true;
		}
		break;

	case EState::Tracking:
		if (!bTracked)
		{
			State = EState::PendingLostCheck;
			LostCheckFrameCount = 0;
		}
		break;

	case EState::PendingLostCheck:
		++LostCheckFrameCount;
		if (bTracked)
		{
			// Tracking resumed: cancel the loss check.
			State = EState::Tracking;
			LostCheckFrameCount = 0;
			bOutTracking = true;
			return true;
		}
		if (LostCheckFrameCount >= LostCheckDelayFrames)
		{
			LostCheckFrameCount = 0;
			if (Input.bControllerActive)
			{
				// Controller mode: the loss event is suppressed.
				State = EState::ControllerMode;
			}
			else
			{
				// True loss: remember the hand pose relative to the head and report it.
				if (Input.bHasHead && bHasLastHandPose)
				{
					LostOffsetFromHead = LastHandPoseWorld.GetRelativeTransform(Input.HeadWorld);
				}
				else
				{
					LostOffsetFromHead = FTransform::Identity;
				}
				State = EState::TrueLost;
				bOutTracking = false;
				return true;
			}
		}
		break;

	case EState::TrueLost:
		if (bTracked)
		{
			State = EState::Tracking;
			bOutTracking = true;
			return true;
		}
		break;
	}
	return false;
}
