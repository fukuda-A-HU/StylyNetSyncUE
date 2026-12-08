#pragma once

#include "CoreMinimal.h"
#include "Misc/DateTime.h"
#include "Misc/Parse.h"
#include "Misc/CommandLine.h"

// Deterministic motion patterns of the E2E harness. Everything is a function of the UTC unix time, so the UE
// processes and the Python harness (which evaluates the same formulas) agree without any extra synchronization.
namespace NetSyncTestPattern
{
	constexpr double PatternPeriodSeconds = 8.0;
	constexpr double FloorPeriodSeconds = 12.0;
	constexpr double FloorYawPeriodSeconds = 16.0;

	/** UTC time in seconds since 1970-01-01 (millisecond resolution). */
	inline double UnixNow()
	{
		return (FDateTime::UtcNow() - FDateTime::FromUnixTimestamp(0)).GetTotalSeconds();
	}

	inline double Phase(double UnixTime, double Period)
	{
		return 2.0 * UE_DOUBLE_PI * FMath::Fmod(UnixTime, Period) / Period;
	}

	/** Head position relative to the pawn root (cm): X = 200 + 50 sin(phi), Y = 0, Z = 160. */
	inline FVector HeadRelativeLocation(double UnixTime)
	{
		return FVector(200.0 + 50.0 * FMath::Sin(Phase(UnixTime, PatternPeriodSeconds)), 0.0, 160.0);
	}

	/** Head yaw relative to the pawn root (degrees): 60 cos(phi). */
	inline double HeadRelativeYaw(double UnixTime)
	{
		return 60.0 * FMath::Cos(Phase(UnixTime, PatternPeriodSeconds));
	}

	/** Position of the test object while it is owned by OwnerClientNo (cm). */
	inline FVector ObjectLocation(double UnixTime, int32 OwnerClientNo)
	{
		return FVector(300.0, 100.0 * OwnerClientNo, 100.0 + 30.0 * FMath::Sin(Phase(UnixTime, PatternPeriodSeconds)));
	}

	/** Moving floor position (cm) and yaw (degrees). */
	inline FVector FloorLocation(double UnixTime)
	{
		return FVector(100.0 * FMath::Sin(Phase(UnixTime, FloorPeriodSeconds)), 600.0, 0.0);
	}

	inline double FloorYaw(double UnixTime)
	{
		return 20.0 * FMath::Sin(Phase(UnixTime, FloorYawPeriodSeconds));
	}

	constexpr int32 ManualFloorId = 0x1234ABCD;
	constexpr int32 ManualObjectId = 0x00ABCDEF;

	/** True (and the name) when -NetSyncAutoTest=<name> is on the command line. */
	inline bool GetAutoTestName(FString& OutName)
	{
		return FParse::Value(FCommandLine::Get(), TEXT("NetSyncAutoTest="), OutName) && !OutName.IsEmpty();
	}

	inline bool IsAutoTest()
	{
		FString Name;
		return GetAutoTestName(Name);
	}
}
