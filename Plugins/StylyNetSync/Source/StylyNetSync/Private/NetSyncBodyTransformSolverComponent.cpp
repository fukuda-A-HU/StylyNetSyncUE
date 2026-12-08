// NetSyncBodyTransformSolverComponent.cpp
// Part of the STYLY-NetSync Unreal Engine port.
// Ported from STYLY-NetSync Util Scripts/BodyTransformSolver.cs (Apache-2.0), modified for Unreal Engine
// (see the header).
#include "NetSyncBodyTransformSolverComponent.h"

#include "NetSyncAvatarComponent.h"

#include "GameFramework/Actor.h"

namespace
{
	/** Same rule as the avatar component: an EMPTY FComponentReference would resolve to the owner's root component. */
	bool BodySolverIsReferenceSet(const FComponentReference& Reference)
	{
		return !(Reference.ComponentProperty.IsNone() && Reference.PathToComponent.IsEmpty());
	}

	USceneComponent* BodySolverResolveReference(const FComponentReference& Reference, AActor* Owner)
	{
		if (!BodySolverIsReferenceSet(Reference))
		{
			return nullptr;
		}
		return Cast<USceneComponent>(Reference.GetComponent(Owner));
	}

	/**
	 * Unity TryGetYawRotation: yaw-only rotation of a facing direction. Returns false (identity) when the
	 * rotation looks straight up / down.
	 */
	bool BodySolverTryGetYawRotation(const FQuat& Rotation, FQuat& OutYawRotation)
	{
		FVector Forward = Rotation.GetForwardVector();
		Forward.Z = 0.0;
		if (Forward.SizeSquared() <= 0.001)
		{
			OutYawRotation = FQuat::Identity;
			return false;
		}
		OutYawRotation = FRotator(0.0, Forward.Rotation().Yaw, 0.0).Quaternion();
		return true;
	}
}

UNetSyncBodyTransformSolverComponent::UNetSyncBodyTransformSolverComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	PrimaryComponentTick.bTickEvenWhenPaused = true;
	// Same group as the avatar component; the tick prerequisite (see ResolveAvatar) orders it after the avatar.
	PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
}

void UNetSyncBodyTransformSolverComponent::SetTargets(USceneComponent* InBody, USceneComponent* InGroundCenter)
{
	bTargetsSetExplicitly = true;
	BodyComponent = InBody;
	GroundCenterComponent = InGroundCenter;
}

void UNetSyncBodyTransformSolverComponent::BeginPlay()
{
	Super::BeginPlay();
	ResolveTargets();
	ResolveAvatar();
}

void UNetSyncBodyTransformSolverComponent::ResolveTargets()
{
	AActor* Owner = GetOwner();
	if (Owner == nullptr || bTargetsSetExplicitly)
	{
		return;
	}
	BodyComponent = BodySolverResolveReference(BodyReference, Owner);
	GroundCenterComponent = BodySolverResolveReference(GroundCenterReference, Owner);
}

void UNetSyncBodyTransformSolverComponent::SetNetSyncAvatar(UNetSyncAvatarComponent* InAvatar)
{
	NetSyncAvatar = InAvatar;
}

UNetSyncAvatarComponent* UNetSyncBodyTransformSolverComponent::ResolveAvatar()
{
	if (NetSyncAvatar == nullptr)
	{
		AActor* Owner = GetOwner();
		if (Owner != nullptr)
		{
			// An unspecified reference is skipped (it would resolve to the root component), then the owner is searched.
			if (BodySolverIsReferenceSet(NetSyncAvatarReference))
			{
				NetSyncAvatar = Cast<UNetSyncAvatarComponent>(NetSyncAvatarReference.GetComponent(Owner));
			}
			if (NetSyncAvatar == nullptr)
			{
				NetSyncAvatar = Owner->FindComponentByClass<UNetSyncAvatarComponent>();
			}
		}
	}
	UNetSyncAvatarComponent* Avatar = NetSyncAvatar.Get();
	if (Avatar != nullptr && PrerequisiteAvatar.Get() != Avatar)
	{
		// Unity: DefaultExecutionOrder 10010 (after everything that moves the avatar). Tick after the avatar
		// component, which applies the remote pose / reads the local pose.
		AddTickPrerequisiteComponent(Avatar);
		PrerequisiteAvatar = Avatar;
	}
	return Avatar;
}

void UNetSyncBodyTransformSolverComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	Solve(ResolveAvatar());
}

void UNetSyncBodyTransformSolverComponent::SolveForAvatarInternal(const UNetSyncAvatarComponent* Avatar)
{
	if (Avatar != nullptr && NetSyncAvatar.Get() == Avatar)
	{
		Solve(NetSyncAvatar.Get());
	}
}

void UNetSyncBodyTransformSolverComponent::Solve(UNetSyncAvatarComponent* Avatar)
{
	if (Avatar == nullptr)
	{
		return;
	}
	// A remote avatar sits at its spawn position until the first pose was applied.
	if (Avatar->IsRemoteInitialized() && (!Avatar->HasAppliedRemotePose() || Avatar->GetHeadComponent() == nullptr))
	{
		// (Without a head component the head would fall back to the LOCAL player camera, which is wrong for a remote avatar.)
		return;
	}
	FTransform HeadWorld = FTransform::Identity;
	if (!Avatar->GetHeadWorldPose(HeadWorld))
	{
		return;
	}

	// Yaw-only rotation, shared by the body targets.
	FQuat HeadYawRotation = FQuat::Identity;
	const bool bHasYaw = BodySolverTryGetYawRotation(HeadWorld.GetRotation(), HeadYawRotation);

	if (BodyComponent != nullptr)
	{
		FVector BodyPosition = HeadWorld.GetLocation();
		BodyPosition.Z -= static_cast<double>(BodyOffsetZ);
		BodyComponent->SetWorldLocation(BodyPosition, false, nullptr, ETeleportType::TeleportPhysics);
		if (bHasYaw)
		{
			BodyComponent->SetWorldRotation(HeadYawRotation, false, nullptr, ETeleportType::TeleportPhysics);
		}
	}

	if (GroundCenterComponent != nullptr)
	{
		// Straight below the head at the rig floor height: head world Z minus the head height in physical
		// (rig local) space. Tracks vertical rig motion (elevators, lifts) without snapping to world Z = 0.
		FVector GroundPosition = HeadWorld.GetLocation();
		GroundPosition.Z -= Avatar->PhysicalTransform.GetLocation().Z;
		GroundCenterComponent->SetWorldLocation(GroundPosition, false, nullptr, ETeleportType::TeleportPhysics);

		FQuat GroundRotation = FQuat::Identity;
		if (BodySolverTryGetYawRotation(Avatar->PhysicalTransform.GetRotation(), GroundRotation))
		{
			GroundCenterComponent->SetWorldRotation(GroundRotation, false, nullptr, ETeleportType::TeleportPhysics);
		}
	}
}
