// NetSyncCoordinatesTest.cpp
// UE Automation Test for FNetSyncCoordinates (UE <-> wire/Unity conversion).
// Run in the editor: Session Frontend > Automation > "StylyNetSync.Coordinates".

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "NetSyncCoordinates.h"
#include "UE/NetSyncCoordinatesInternal.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNetSyncCoordinatesTest,
	"StylyNetSync.Coordinates",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)

bool FNetSyncCoordinatesTest::RunTest(const FString& Parameters)
{
	const double Tol = 1e-3;

	// 1) Unity "1 m forward, 0.5 m right, 1.6 m up" == UE (100, 50, 160).
	{
		const FVector Ue = FNetSyncCoordinates::FromWirePosition(0.5f, 1.6f, 1.0f);
		TestTrue(TEXT("Unity forward 1m -> UE X=100"), FMath::IsNearlyEqual(Ue.X, 100.0, Tol));
		TestTrue(TEXT("Unity right 0.5m -> UE Y=50"), FMath::IsNearlyEqual(Ue.Y, 50.0, Tol));
		TestTrue(TEXT("Unity up 1.6m -> UE Z=160"), FMath::IsNearlyEqual(Ue.Z, 160.0, Tol));
	}

	// 2) Position round trip UE -> wire -> UE.
	{
		const FVector Original(123.0, -45.5, 678.25);
		float X = 0.0f;
		float Y = 0.0f;
		float Z = 0.0f;
		FNetSyncCoordinates::ToWirePosition(Original, X, Y, Z);
		TestTrue(TEXT("wire.x = UE.Y/100"), FMath::IsNearlyEqual(static_cast<double>(X), -0.455, 1e-5));
		TestTrue(TEXT("wire.y = UE.Z/100"), FMath::IsNearlyEqual(static_cast<double>(Y), 6.7825, 1e-4));
		TestTrue(TEXT("wire.z = UE.X/100"), FMath::IsNearlyEqual(static_cast<double>(Z), 1.23, 1e-5));
		const FVector Back = FNetSyncCoordinates::FromWirePosition(X, Y, Z);
		TestTrue(TEXT("position round trip"), Back.Equals(Original, 0.01));
	}

	// 3) Unity Y-axis 90 degrees == UE Z-axis 90 degrees (Yaw=90).
	{
		const float S = static_cast<float>(FMath::Sin(UE_PI / 4.0));
		const float C = static_cast<float>(FMath::Cos(UE_PI / 4.0));
		const FQuat Ue = FNetSyncCoordinates::FromWireRotation(0.0f, S, 0.0f, C);
		const FRotator Rot = Ue.Rotator();
		TestTrue(TEXT("yaw is 90"), FMath::IsNearlyEqual(Rot.Yaw, 90.0, 0.01));
		TestTrue(TEXT("pitch is 0"), FMath::IsNearlyEqual(Rot.Pitch, 0.0, 0.01));
		TestTrue(TEXT("roll is 0"), FMath::IsNearlyEqual(Rot.Roll, 0.0, 0.01));

		// Unity: Y-rot 90 turns forward (0,0,1) into right (1,0,0).
		// UE: forward (1,0,0) must turn into right (0,1,0).
		const FVector Rotated = Ue.RotateVector(FVector(1.0, 0.0, 0.0));
		TestTrue(TEXT("forward turns to right"), Rotated.Equals(FVector(0.0, 1.0, 0.0), 1e-3));

		TestTrue(TEXT("yaw scalar mapping"), FMath::IsNearlyEqual(FNetSyncCoordinates::FromWireYawDegrees(90.0f), 90.0, Tol));
		TestTrue(TEXT("yaw scalar mapping (inverse)"), FMath::IsNearlyEqual(static_cast<double>(FNetSyncCoordinates::ToWireYawDegrees(-30.0)), -30.0, Tol));
	}

	// 4) Rotation round trip UE -> wire -> UE for an arbitrary rotation.
	{
		const FQuat Original = FRotator(20.0, 70.0, -35.0).Quaternion();
		float X = 0.0f;
		float Y = 0.0f;
		float Z = 0.0f;
		float W = 1.0f;
		FNetSyncCoordinates::ToWireRotation(Original, X, Y, Z, W);
		const FQuat Back = FNetSyncCoordinates::FromWireRotation(X, Y, Z, W);
		TestTrue(TEXT("rotation round trip"), Back.Equals(Original, 1e-5));
	}

	// 5) Transform round trip.
	{
		const FTransform Original(FRotator(10.0, 200.0, 5.0), FVector(-300.0, 20.0, 90.0));
		float P[3] = {0.0f, 0.0f, 0.0f};
		float R[4] = {0.0f, 0.0f, 0.0f, 1.0f};
		FNetSyncCoordinates::ToWireTransform(Original, P[0], P[1], P[2], R[0], R[1], R[2], R[3]);
		const FTransform Back = FNetSyncCoordinates::FromWireTransform(P[0], P[1], P[2], R[0], R[1], R[2], R[3]);
		TestTrue(TEXT("transform location round trip"), Back.GetLocation().Equals(Original.GetLocation(), 0.01));
		TestTrue(TEXT("transform rotation round trip"), Back.GetRotation().Equals(Original.GetRotation(), 1e-5));
	}

	// 6) Wire::Vec3 / Wire::Quat overloads agree with the float versions.
	{
		const FVector Pos(100.0, 50.0, 160.0);
		const StylyNetSync::Wire::Vec3 Wire = FNetSyncCoordinatesInternal::ToWire(Pos);
		TestTrue(TEXT("Vec3 x"), FMath::IsNearlyEqual(static_cast<double>(Wire.X), 0.5, 1e-5));
		TestTrue(TEXT("Vec3 y"), FMath::IsNearlyEqual(static_cast<double>(Wire.Y), 1.6, 1e-5));
		TestTrue(TEXT("Vec3 z"), FMath::IsNearlyEqual(static_cast<double>(Wire.Z), 1.0, 1e-5));
		TestTrue(TEXT("Vec3 round trip"), FNetSyncCoordinatesInternal::FromWire(Wire).Equals(Pos, 0.01));

		const FQuat Rot = FRotator(0.0, 90.0, 0.0).Quaternion();
		const StylyNetSync::Wire::Quat WireQ = FNetSyncCoordinatesInternal::ToWire(Rot);
		TestTrue(TEXT("Quat has only wire.y/w for a pure yaw"),
			FMath::IsNearlyEqual(static_cast<double>(WireQ.X), 0.0, 1e-5) && FMath::IsNearlyEqual(static_cast<double>(WireQ.Z), 0.0, 1e-5));
		TestTrue(TEXT("Quat round trip"), FNetSyncCoordinatesInternal::FromWire(WireQ).Equals(Rot, 1e-5));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
