// NetSyncMovingFloorTest.cpp
// UE Automation Test for the UE side helpers of the moving floor (pose conversion, automatic floor id).
// Run in the editor: Session Frontend > Automation > "StylyNetSync.MovingFloor".
// The moving floor math itself is covered by the engine independent core tests.

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "UE/NetSyncMovingFloorInternal.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNetSyncMovingFloorTest,
	"StylyNetSync.MovingFloor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)

bool FNetSyncMovingFloorTest::RunTest(const FString& Parameters)
{
	// 1) UE transform -> floor pose: position cm -> m with the axis permutation, scale permuted like the axes.
	{
		const FTransform Ue(FQuat::Identity, FVector(100.0, 50.0, 160.0), FVector(2.0, 3.0, 4.0));
		const StylyNetSync::Core::MovingFloorPose Pose = NetSyncMovingFloorInternal::PoseFromTransform(Ue);
		TestTrue(TEXT("wire.x = UE.Y / 100"), FMath::IsNearlyEqual(static_cast<double>(Pose.Position.X), 0.5, 1e-5));
		TestTrue(TEXT("wire.y = UE.Z / 100"), FMath::IsNearlyEqual(static_cast<double>(Pose.Position.Y), 1.6, 1e-5));
		TestTrue(TEXT("wire.z = UE.X / 100"), FMath::IsNearlyEqual(static_cast<double>(Pose.Position.Z), 1.0, 1e-5));
		TestTrue(TEXT("unity scale x = UE scale Y"), FMath::IsNearlyEqual(static_cast<double>(Pose.Scale.X), 3.0, 1e-5));
		TestTrue(TEXT("unity scale y = UE scale Z"), FMath::IsNearlyEqual(static_cast<double>(Pose.Scale.Y), 4.0, 1e-5));
		TestTrue(TEXT("unity scale z = UE scale X"), FMath::IsNearlyEqual(static_cast<double>(Pose.Scale.Z), 2.0, 1e-5));
	}

	// 2) Round trip UE -> pose -> UE.
	{
		const FTransform Original(FRotator(10.0, 35.0, -20.0).Quaternion(), FVector(-420.0, 133.5, 80.0), FVector(1.5, 1.0, 0.5));
		const FTransform Back = NetSyncMovingFloorInternal::TransformFromPose(NetSyncMovingFloorInternal::PoseFromTransform(Original));
		TestTrue(TEXT("location round trip"), Back.GetLocation().Equals(Original.GetLocation(), 0.01));
		TestTrue(TEXT("rotation round trip"), Back.GetRotation().Equals(Original.GetRotation(), 1e-4));
		TestTrue(TEXT("scale round trip"), Back.GetScale3D().Equals(Original.GetScale3D(), 1e-4));
	}

	// 3) Automatic floor id: deterministic, never 0, and independent of the PIE world prefix.
	{
		const FString PieA = TEXT("/Game/UEDPIE_0_Map.UEDPIE_0_Map:PersistentLevel.Platform_2.NetSyncMovingFloor");
		const FString PieB = TEXT("/Game/UEDPIE_3_Map.UEDPIE_3_Map:PersistentLevel.Platform_2.NetSyncMovingFloor");
		const FString Packaged = TEXT("/Game/Map.Map:PersistentLevel.Platform_2.NetSyncMovingFloor");
		const uint32 IdA = NetSyncMovingFloorInternal::HashToNonZero(NetSyncMovingFloorInternal::StripPiePrefix(PieA));
		const uint32 IdB = NetSyncMovingFloorInternal::HashToNonZero(NetSyncMovingFloorInternal::StripPiePrefix(PieB));
		const uint32 IdPackaged = NetSyncMovingFloorInternal::HashToNonZero(NetSyncMovingFloorInternal::StripPiePrefix(Packaged));
		TestTrue(TEXT("different PIE instances give the same id"), IdA == IdB);
		TestTrue(TEXT("PIE and packaged give the same id"), IdA == IdPackaged);
		TestTrue(TEXT("id is not 0"), IdA != 0u);
		TestTrue(TEXT("different floors give different ids"),
			IdA != NetSyncMovingFloorInternal::HashToNonZero(TEXT("/Game/Map.Map:PersistentLevel.Platform_3.NetSyncMovingFloor")));
		TestTrue(TEXT("empty text is not 0"), NetSyncMovingFloorInternal::HashToNonZero(FString()) != 0u);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
