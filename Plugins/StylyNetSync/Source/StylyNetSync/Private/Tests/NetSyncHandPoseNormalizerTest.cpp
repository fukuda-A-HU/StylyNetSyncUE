// NetSyncHandPoseNormalizerTest.cpp
// UE Automation Test for FNetSyncHandPoseNormalizer (port of the HandPoseNormalizer.cs state machine).
// Run in the editor: Session Frontend > Automation > "StylyNetSync.HandPoseNormalizer".

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "UE/NetSyncHandPoseNormalizer.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNetSyncHandPoseNormalizerTest,
	"StylyNetSync.HandPoseNormalizer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)

namespace
{
	using FNormalizer = FNetSyncHandPoseNormalizer;

	/** One frame of input. The wrist moves a little every frame so that the staleness check never triggers by accident. */
	FNormalizer::FInput MakeHandTestInput(bool bTracked, double Seconds, const FVector& HeadLocation, bool bController)
	{
		FNormalizer::FInput Input;
		Input.bTrackerAvailable = true;
		Input.bRawTracked = bTracked;
		Input.WristWorld = FTransform(FQuat::Identity, FVector(50.0 + Seconds * 10.0, 20.0, 100.0));
		Input.WristTracking = Input.WristWorld; // identity tracking-to-world unless a test says otherwise
		Input.bHasHead = true;
		Input.HeadWorld = FTransform(FQuat::Identity, HeadLocation);
		Input.bControllerActive = bController;
		Input.NowSeconds = Seconds;
		return Input;
	}
}

bool FNetSyncHandPoseNormalizerTest::RunTest(const FString& Parameters)
{
	const FVector Head0(0.0, 0.0, 160.0);

	// 1) First tracked frame: Unknown -> Tracking, "restored" event, the wrist pose is the hand pose.
	{
		FNormalizer Normalizer;
		const FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(true, 0.0, Head0, false));
		TestEqual(TEXT("state is Tracking"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::Tracking));
		TestTrue(TEXT("acquired event"), Result.bHasEvent && Result.bEventTracking);
		TestTrue(TEXT("wrist pose is used"), Result.bHasHandPose && Result.HandPoseWorld.GetLocation().Equals(FVector(50.0, 20.0, 100.0), 1e-3));
	}

	// 2) True loss: the event fires on the 4th not tracked frame (1 frame Tracking -> Pending, then 3 frames of delay);
	//    afterwards the hand is held relative to the head. A tracked frame restores it.
	{
		FNormalizer Normalizer;
		Normalizer.Update(MakeHandTestInput(true, 0.0, Head0, false));
		const FVector LastWrist = FVector(50.0, 20.0, 100.0);

		int32 LostEvents = 0;
		double Seconds = 0.016;
		for (int32 Frame = 1; Frame <= 3; ++Frame, Seconds += 0.016)
		{
			const FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(false, Seconds, Head0, false));
			TestFalse(*FString::Printf(TEXT("no event in frame %d"), Frame), Result.bHasEvent);
			TestTrue(TEXT("last pose is held while the loss is checked"), Result.bHasHandPose && Result.HandPoseWorld.GetLocation().Equals(LastWrist, 1e-3));
		}
		TestEqual(TEXT("pending"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::PendingLostCheck));

		FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(false, Seconds, Head0, false));
		Seconds += 0.016;
		if (Result.bHasEvent && !Result.bEventTracking)
		{
			++LostEvents;
		}
		TestEqual(TEXT("lost event after the delay"), LostEvents, 1);
		TestEqual(TEXT("state is TrueLost"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::TrueLost));

		// The head walks 1 m forward: the held hand follows (same offset from the head).
		Result = Normalizer.Update(MakeHandTestInput(false, Seconds, Head0 + FVector(100.0, 0.0, 0.0), false));
		Seconds += 0.016;
		TestTrue(TEXT("held relative to the head"), Result.bHasHandPose && Result.HandPoseWorld.GetLocation().Equals(LastWrist + FVector(100.0, 0.0, 0.0), 1e-3));

		Result = Normalizer.Update(MakeHandTestInput(true, Seconds, Head0, false));
		TestTrue(TEXT("restored event"), Result.bHasEvent && Result.bEventTracking);
		TestEqual(TEXT("state is Tracking again"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::Tracking));
	}

	// 3) Controller mode: the loss is suppressed while a controller supplies a pose; tracking again raises "restored".
	{
		FNormalizer Normalizer;
		Normalizer.Update(MakeHandTestInput(true, 0.0, Head0, false));
		double Seconds = 0.016;
		int32 Events = 0;
		for (int32 Frame = 1; Frame <= 6; ++Frame, Seconds += 0.016)
		{
			const FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(false, Seconds, Head0, true));
			Events += Result.bHasEvent ? 1 : 0;
			TestFalse(TEXT("the controller pose is not overridden"), Result.bHasHandPose);
		}
		TestEqual(TEXT("no loss event in controller mode"), Events, 0);
		TestEqual(TEXT("state is ControllerMode"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::ControllerMode));

		const FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(true, Seconds, Head0, false));
		TestTrue(TEXT("hand tracking acquired after the controller"), Result.bHasEvent && Result.bEventTracking);
	}

	// 4) Tracking resumes inside the 3 frame window: no lost event, "restored" is raised again.
	{
		FNormalizer Normalizer;
		Normalizer.Update(MakeHandTestInput(true, 0.0, Head0, false));
		Normalizer.Update(MakeHandTestInput(false, 0.016, Head0, false));
		Normalizer.Update(MakeHandTestInput(false, 0.032, Head0, false));
		const FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(true, 0.048, Head0, false));
		TestTrue(TEXT("restored inside the window"), Result.bHasEvent && Result.bEventTracking);
		TestEqual(TEXT("state is Tracking"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::Tracking));
	}

	// 5) A "tracked" hand whose wrist pose is frozen for 0.1 s counts as lost.
	{
		FNormalizer Normalizer;
		bool bLostEvent = false;
		for (int32 Frame = 0; Frame < 40; ++Frame)
		{
			FNormalizer::FInput Input = MakeHandTestInput(true, 0.016 * Frame, Head0, false);
			Input.WristWorld = FTransform(FQuat::Identity, FVector(10.0, 10.0, 100.0)); // never changes
			Input.WristTracking = Input.WristWorld;
			const FNormalizer::FResult Result = Normalizer.Update(Input);
			bLostEvent = bLostEvent || (Result.bHasEvent && !Result.bEventTracking);
		}
		TestTrue(TEXT("a frozen wrist pose is reported as lost"), bLostEvent);
	}

	// 5b) The stale check reads the TRACKING space pose: a wrist that does not move in tracking space is frozen even
	//     while the rig carries it through the world (moving floor / locomotion).
	{
		FNormalizer Normalizer;
		bool bLostEvent = false;
		for (int32 Frame = 0; Frame < 40; ++Frame)
		{
			FNormalizer::FInput Input = MakeHandTestInput(true, 0.016 * Frame, Head0, false);
			Input.WristWorld = FTransform(FQuat::Identity, FVector(10.0 + 5.0 * Frame, 10.0, 100.0)); // moves in the world
			Input.WristTracking = FTransform(FQuat::Identity, FVector(10.0, 10.0, 100.0));              // frozen in tracking space
			const FNormalizer::FResult Result = Normalizer.Update(Input);
			bLostEvent = bLostEvent || (Result.bHasEvent && !Result.bEventTracking);
		}
		TestTrue(TEXT("a wrist frozen in tracking space is reported as lost even while it moves in the world"), bLostEvent);

		FNormalizer MovingNormalizer;
		bool bMovingLost = false;
		for (int32 Frame = 0; Frame < 40; ++Frame)
		{
			FNormalizer::FInput Input = MakeHandTestInput(true, 0.016 * Frame, Head0, false);
			Input.WristTracking = FTransform(FQuat::Identity, FVector(10.0 + 5.0 * Frame, 10.0, 100.0));
			Input.WristWorld = FTransform(FQuat::Identity, FVector(10.0, 10.0, 100.0));                // world pose does not matter
			const FNormalizer::FResult Result = MovingNormalizer.Update(Input);
			bMovingLost = bMovingLost || (Result.bHasEvent && !Result.bEventTracking);
		}
		TestFalse(TEXT("a wrist that moves in tracking space is not stale"), bMovingLost);
	}

	// 5c) TrueLost -> a controller becomes active (hand put down, controller picked up): the held pose is dropped, the
	//     hand becomes valid again with a restored event that pairs the lost event, and the state is ControllerMode.
	{
		FNormalizer Normalizer;
		Normalizer.Update(MakeHandTestInput(true, 0.0, Head0, false));
		double Seconds = 0.016;
		bool bLost = false;
		for (int32 Frame = 0; Frame < 8 && !bLost; ++Frame, Seconds += 0.016)
		{
			const FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(false, Seconds, Head0, false));
			bLost = Result.bHasEvent && !Result.bEventTracking;
		}
		TestTrue(TEXT("the hand was reported lost"), bLost);
		TestEqual(TEXT("state is TrueLost"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::TrueLost));

		FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(false, Seconds, Head0, true));
		Seconds += 0.016;
		TestTrue(TEXT("restored event pairs the lost event"), Result.bHasEvent && Result.bEventTracking);
		TestFalse(TEXT("the held pose is no longer output"), Result.bHasHandPose);
		TestEqual(TEXT("state is ControllerMode"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::ControllerMode));

		// Stays in ControllerMode without further events or poses.
		for (int32 Frame = 0; Frame < 5; ++Frame, Seconds += 0.016)
		{
			Result = Normalizer.Update(MakeHandTestInput(false, Seconds, Head0, true));
			TestFalse(TEXT("no event while the controller is used"), Result.bHasEvent);
			TestFalse(TEXT("no pose while the controller is used"), Result.bHasHandPose);
		}
		// The hand tracker takes over again.
		Result = Normalizer.Update(MakeHandTestInput(true, Seconds, Head0, false));
		TestTrue(TEXT("hand tracking acquired again"), Result.bHasEvent && Result.bEventTracking);
	}

	// 5d) PendingLostCheck -> a controller becomes active: ControllerMode at once, no event (no loss was reported).
	{
		FNormalizer Normalizer;
		Normalizer.Update(MakeHandTestInput(true, 0.0, Head0, false));
		Normalizer.Update(MakeHandTestInput(false, 0.016, Head0, false));
		TestEqual(TEXT("pending"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::PendingLostCheck));
		const FNormalizer::FResult Result = Normalizer.Update(MakeHandTestInput(false, 0.032, Head0, true));
		TestFalse(TEXT("no event"), Result.bHasEvent);
		TestFalse(TEXT("the held pose is not output"), Result.bHasHandPose);
		TestEqual(TEXT("state is ControllerMode"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::ControllerMode));
	}

	// 6) No hand tracker: stays Unknown, no events, no pose.
	{
		FNormalizer Normalizer;
		FNormalizer::FInput Input = MakeHandTestInput(false, 0.0, Head0, false);
		Input.bTrackerAvailable = false;
		const FNormalizer::FResult Result = Normalizer.Update(Input);
		TestFalse(TEXT("no event"), Result.bHasEvent);
		TestFalse(TEXT("no pose"), Result.bHasHandPose);
		TestEqual(TEXT("state is Unknown"), static_cast<int32>(Normalizer.GetState()), static_cast<int32>(FNormalizer::EState::Unknown));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
