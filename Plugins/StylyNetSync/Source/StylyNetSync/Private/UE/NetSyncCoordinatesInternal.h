// NetSyncCoordinatesInternal.h
// Wire::Vec3 / Wire::Quat overloads of FNetSyncCoordinates (see
// Public/NetSyncCoordinates.h for the conversion rules). Private because the
// Core wire types are not visible from Public/.
#pragma once

#include "CoreMinimal.h"
#include "NetSyncCoordinates.h"

#include "Core/NetSyncWire.h"

struct FNetSyncCoordinatesInternal
{
	/** UE position (cm) -> wire position (m). */
	static FORCEINLINE StylyNetSync::Wire::Vec3 ToWire(const FVector& InUe)
	{
		float X = 0.0f;
		float Y = 0.0f;
		float Z = 0.0f;
		FNetSyncCoordinates::ToWirePosition(InUe, X, Y, Z);
		return StylyNetSync::Wire::Vec3(X, Y, Z);
	}

	/** Wire position (m) -> UE position (cm). */
	static FORCEINLINE FVector FromWire(const StylyNetSync::Wire::Vec3& InWire)
	{
		return FNetSyncCoordinates::FromWirePosition(InWire.X, InWire.Y, InWire.Z);
	}

	/** UE quaternion -> wire quaternion. */
	static FORCEINLINE StylyNetSync::Wire::Quat ToWire(const FQuat& InUe)
	{
		float X = 0.0f;
		float Y = 0.0f;
		float Z = 0.0f;
		float W = 1.0f;
		FNetSyncCoordinates::ToWireRotation(InUe, X, Y, Z, W);
		return StylyNetSync::Wire::Quat(X, Y, Z, W);
	}

	/** Wire quaternion -> UE quaternion. */
	static FORCEINLINE FQuat FromWire(const StylyNetSync::Wire::Quat& InWire)
	{
		return FNetSyncCoordinates::FromWireRotation(InWire.X, InWire.Y, InWire.Z, InWire.W);
	}
};
