// NetSyncMovingFloorInternal.h
// Part of the STYLY-NetSync Unreal Engine port (no direct Unity counterpart).
//
// Helpers shared by ANetSyncManager and UNetSyncMovingFloorComponent: conversion between a UE scene
// component transform and the core's MovingFloorPose (Unity space, meters, lossy scale), and the
// automatic floor id (the UE counterpart of NetSyncMovingFloorIdAssigner.cs).
#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "GameFramework/Actor.h"

#include "Core/NetSyncMovingFloor.h"
#include "UE/NetSyncCoordinatesInternal.h"

namespace NetSyncMovingFloorInternal
{
	/** Scale component for the division of InverseTransformPoint: a (nearly) zero scale would divide by zero. */
	inline float SafeScale(double Value)
	{
		const float Scale = static_cast<float>(Value);
		return FMath::Abs(Scale) < 1.0e-4f ? 1.0f : Scale;
	}

	/**
	 * UE world transform -> MovingFloorPose. Position cm -> m, rotation axis permutation, and the lossy world scale
	 * permuted like the axes (UE X = Unity z, UE Y = Unity x, UE Z = Unity y), because the core applies the scale in
	 * the floor's local Unity axes (Unity Transform.TransformPoint includes lossyScale).
	 */
	inline StylyNetSync::Core::MovingFloorPose PoseFromTransform(const FTransform& WorldTransform)
	{
		StylyNetSync::Core::MovingFloorPose Pose;
		FQuat Rotation = WorldTransform.GetRotation();
		Rotation.Normalize();
		Pose.Position = FNetSyncCoordinatesInternal::ToWire(WorldTransform.GetLocation());
		Pose.Rotation = FNetSyncCoordinatesInternal::ToWire(Rotation);
		const FVector Scale = WorldTransform.GetScale3D();
		Pose.Scale = StylyNetSync::Wire::Vec3(SafeScale(Scale.Y), SafeScale(Scale.Z), SafeScale(Scale.X));
		return Pose;
	}

	/** MovingFloorPose -> UE world transform (inverse of PoseFromTransform). */
	inline FTransform TransformFromPose(const StylyNetSync::Core::MovingFloorPose& Pose)
	{
		FQuat Rotation = FNetSyncCoordinatesInternal::FromWire(Pose.Rotation);
		Rotation.Normalize();
		return FTransform(Rotation, FNetSyncCoordinatesInternal::FromWire(Pose.Position),
			FVector(static_cast<double>(Pose.Scale.Z), static_cast<double>(Pose.Scale.X), static_cast<double>(Pose.Scale.Y)));
	}

	/** True while the component (and its actor) can still be used as a floor. */
	inline bool IsFloorComponentAlive(const USceneComponent* Component)
	{
		if (!IsValid(Component))
		{
			return false;
		}
		const AActor* Owner = Component->GetOwner();
		return Owner != nullptr && IsValid(Owner) && !Owner->IsActorBeingDestroyed();
	}

	/** Writes the current world pose of the floor component in Unity space. False when the component is gone. */
	inline bool ResolveFloorPose(const USceneComponent* Component, StylyNetSync::Core::MovingFloorPose& OutPose)
	{
		if (!IsFloorComponentAlive(Component))
		{
			return false;
		}
		OutPose = PoseFromTransform(Component->GetComponentTransform());
		return true;
	}

	/** Pose equality for the "floor did not move" shortcut (exact: an unmoved floor gives bit identical floats). */
	inline bool IsSamePose(const StylyNetSync::Core::MovingFloorPose& A, const StylyNetSync::Core::MovingFloorPose& B)
	{
		return A.Position.X == B.Position.X && A.Position.Y == B.Position.Y && A.Position.Z == B.Position.Z
			&& A.Rotation.X == B.Rotation.X && A.Rotation.Y == B.Rotation.Y && A.Rotation.Z == B.Rotation.Z && A.Rotation.W == B.Rotation.W;
	}

	/** Exact transform equality (location and rotation) for the "floor did not move" shortcut of the rig carry: an unmoved floor gives bit identical values. */
	inline bool IsSameTransform(const FTransform& A, const FTransform& B)
	{
		const FVector LocationA = A.GetLocation();
		const FVector LocationB = B.GetLocation();
		const FQuat RotationA = A.GetRotation();
		const FQuat RotationB = B.GetRotation();
		return LocationA.X == LocationB.X && LocationA.Y == LocationB.Y && LocationA.Z == LocationB.Z
			&& RotationA.X == RotationB.X && RotationA.Y == RotationB.Y && RotationA.Z == RotationB.Z && RotationA.W == RotationB.W;
	}

	/** Removes EVERY PIE world prefix "UEDPIE_<n>_" so that PIE instances and a packaged game hash the same path. */
	inline FString StripPiePrefix(const FString& InPath)
	{
		FString Result = InPath;
		for (;;)
		{
			const int32 Position = Result.Find(TEXT("UEDPIE_"), ESearchCase::CaseSensitive);
			if (Position == INDEX_NONE)
			{
				break;
			}
			int32 End = Position + 7;
			while (End < Result.Len() && FChar::IsDigit(Result[End]))
			{
				++End;
			}
			if (End < Result.Len() && Result[End] == TEXT('_'))
			{
				++End;
			}
			Result.RemoveAt(Position, End - Position);
		}
		return Result;
	}

	/** FNV-1a 32 bit over UTF-16 code units, low byte then high byte (NetSyncMovingFloorIdAssigner.HashToNonZeroUint32). 0 is reserved. */
	inline uint32 HashToNonZero(const FString& Text)
	{
		constexpr uint32 Offset = 2166136261u;
		constexpr uint32 Prime = 16777619u;
		uint32 Hash = Offset;
		for (int32 Index = 0; Index < Text.Len(); ++Index)
		{
			const uint32 Unit = static_cast<uint32>(Text[Index]) & 0xFFFFu;
			Hash ^= (Unit & 0xFFu);
			Hash *= Prime;
			Hash ^= ((Unit >> 8) & 0xFFu);
			Hash *= Prime;
		}
		return Hash == 0u ? 1u : Hash;
	}
}
