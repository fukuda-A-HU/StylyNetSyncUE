// NetSyncCoordinates.h
// Part of the STYLY-NetSync Unreal Engine port (no direct Unity counterpart).
//
// Conversion between Unreal Engine space and the wire space (= Unity space).
//
//   Unreal : X = forward, Y = right, Z = up,  centimeters, left-handed
//   Wire   : x = right,   y = up,    z = forward, meters,  left-handed (Unity)
//
// Both systems are left-handed and the axis mapping is a cyclic permutation
// (an even permutation, i.e. a pure rotation), so NO sign flips are needed:
//
//   Wire.x = UE.Y / 100        UE.X = Wire.z * 100
//   Wire.y = UE.Z / 100        UE.Y = Wire.x * 100
//   Wire.z = UE.X / 100        UE.Z = Wire.y * 100
//   Quat : Wire(x, y, z, w) = (UE.Y, UE.Z, UE.X, UE.W)
//          UE(X, Y, Z, W)   = (Wire.z, Wire.x, Wire.y, Wire.w)
//
// Examples
//   * Unity (x=0.5, y=1.6, z=1.0) m  ->  UE (X=100, Y=50, Z=160) cm
//     ("1 m forward, 0.5 m right, 1.6 m up").
//   * A rotation of 90 degrees about Unity's Y axis (quaternion
//     (0, sin45, 0, cos45)) is a rotation of 90 degrees about UE's Z axis,
//     i.e. FRotator(Pitch=0, Yaw=90, Roll=0). Unity's yaw (Euler Y) and UE's
//     yaw are the same number with the same sign.
//   * Round trips FromWire(ToWire(v)) reproduce v (up to float precision).
//
// This header only depends on CoreMinimal so it can live in Public/. The wire
// types of Private/Core are not visible here, so values are exchanged as plain
// floats. Private/UE/NetSyncCoordinatesInternal.h adds Wire::Vec3/Quat overloads.

#pragma once

#include "CoreMinimal.h"

struct FNetSyncCoordinates
{
	/** Centimeters per meter (UE unit scale). */
	static constexpr double CentimetersPerMeter = 100.0;

	// ----- Scalars -------------------------------------------------------

	/** UE centimeters -> wire meters. */
	static FORCEINLINE float ToWireLength(double Centimeters)
	{
		return static_cast<float>(Centimeters / CentimetersPerMeter);
	}

	/** Wire meters -> UE centimeters. */
	static FORCEINLINE double FromWireLength(float Meters)
	{
		return static_cast<double>(Meters) * CentimetersPerMeter;
	}

	/**
	 * UE yaw (rotation about Z, degrees) -> wire yaw (rotation about Unity's Y
	 * axis, degrees). Same value, same sign; kept as a function so call sites
	 * document the intent.
	 */
	static FORCEINLINE float ToWireYawDegrees(double UeYawDegrees)
	{
		return static_cast<float>(UeYawDegrees);
	}

	/** Wire yaw (Unity Y-axis degrees) -> UE yaw (Z-axis degrees). */
	static FORCEINLINE double FromWireYawDegrees(float WireYawDegrees)
	{
		return static_cast<double>(WireYawDegrees);
	}

	// ----- Position ------------------------------------------------------

	/** UE position (cm) -> wire position (m). */
	static FORCEINLINE void ToWirePosition(const FVector& InUe, float& OutX, float& OutY, float& OutZ)
	{
		OutX = static_cast<float>(InUe.Y / CentimetersPerMeter);
		OutY = static_cast<float>(InUe.Z / CentimetersPerMeter);
		OutZ = static_cast<float>(InUe.X / CentimetersPerMeter);
	}

	/** Wire position (m) -> UE position (cm). */
	static FORCEINLINE FVector FromWirePosition(float InX, float InY, float InZ)
	{
		return FVector(
			static_cast<double>(InZ) * CentimetersPerMeter,
			static_cast<double>(InX) * CentimetersPerMeter,
			static_cast<double>(InY) * CentimetersPerMeter);
	}

	// ----- Rotation ------------------------------------------------------

	/** UE quaternion -> wire quaternion components (x, y, z, w). */
	static FORCEINLINE void ToWireRotation(const FQuat& InUe, float& OutX, float& OutY, float& OutZ, float& OutW)
	{
		OutX = static_cast<float>(InUe.Y);
		OutY = static_cast<float>(InUe.Z);
		OutZ = static_cast<float>(InUe.X);
		OutW = static_cast<float>(InUe.W);
	}

	/** Wire quaternion components (x, y, z, w) -> UE quaternion. Not renormalized. */
	static FORCEINLINE FQuat FromWireRotation(float InX, float InY, float InZ, float InW)
	{
		return FQuat(
			static_cast<double>(InZ),
			static_cast<double>(InX),
			static_cast<double>(InY),
			static_cast<double>(InW));
	}

	// ----- Transform (position + rotation; scale is not synchronized) -----

	/** UE transform -> wire position (m) + wire rotation. */
	static FORCEINLINE void ToWireTransform(const FTransform& InUe,
		float& OutPosX, float& OutPosY, float& OutPosZ,
		float& OutRotX, float& OutRotY, float& OutRotZ, float& OutRotW)
	{
		ToWirePosition(InUe.GetLocation(), OutPosX, OutPosY, OutPosZ);
		ToWireRotation(InUe.GetRotation(), OutRotX, OutRotY, OutRotZ, OutRotW);
	}

	/** Wire position + rotation -> UE transform (unit scale). */
	static FORCEINLINE FTransform FromWireTransform(
		float PosX, float PosY, float PosZ,
		float RotX, float RotY, float RotZ, float RotW)
	{
		return FTransform(
			FromWireRotation(RotX, RotY, RotZ, RotW),
			FromWirePosition(PosX, PosY, PosZ));
	}
};
