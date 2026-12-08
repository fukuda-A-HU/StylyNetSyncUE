// NetSyncMovingFloorComponent.cpp
// Part of the STYLY-NetSync Unreal Engine port.
// Ported from STYLY-NetSync NetSyncMovingFloor.cs and NetSyncMovingFloorIdAssigner.cs (Apache-2.0),
// modified for Unreal Engine (see the header).
#include "NetSyncMovingFloorComponent.h"

#include "NetSyncAvatarComponent.h"
#include "NetSyncManager.h"
#include "StylyNetSyncLog.h"

#include "Core/NetSyncMovingFloor.h"
#include "UE/NetSyncCoordinatesInternal.h"
#include "UE/NetSyncMovingFloorInternal.h"
#include "UE/NetSyncStringUtil.h"

#include "Components/PrimitiveComponent.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Character.h"
#include "HAL/PlatformTime.h"

namespace
{
	// Registration retries: quick while the manager does not exist yet (Unity: Update retries every frame),
	// slow after a refusal (a duplicate id would otherwise log the core's warning twice a second).
	constexpr double FloorComponentNoManagerRetrySeconds = 0.5;
	constexpr double FloorComponentRefusedRetrySeconds = 5.0;
}

UNetSyncMovingFloorComponent::UNetSyncMovingFloorComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	PrimaryComponentTick.bTickEvenWhenPaused = true;
	// Carries the local rig (Unity: LateUpdate order 5000) and retries the registration (Unity: Update). The engine updates
	// the camera between TG_PostPhysics and TG_PostUpdateWork, so the rig must be moved in TG_PostPhysics (or earlier) to
	// show in the same frame. Ticks every frame; the work is a map lookup while the local avatar is not on this floor.
	PrimaryComponentTick.TickGroup = TG_PostPhysics;
}

// ---------------------------------------------------------------------------------------------
// Floor id
// ---------------------------------------------------------------------------------------------

int32 UNetSyncMovingFloorComponent::ComputeAutomaticFloorId() const
{
	const FString Path = NetSyncMovingFloorInternal::StripPiePrefix(GetPathName());
	return static_cast<int32>(NetSyncMovingFloorInternal::HashToNonZero(Path));
}

uint32 UNetSyncMovingFloorComponent::ResolveFloorId() const
{
	if (bManualFloorId)
	{
		if (ManualFloorId != 0)
		{
			return static_cast<uint32>(ManualFloorId);
		}
		// Unity: "manual Floor ID enabled but ID is 0; falling back to auto until a non-zero ID is entered".
		UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncMovingFloor on '%s' has Manual Floor Id enabled but the id is 0; falling back to the automatic id until a non-zero id is entered"), *GetNameSafe(GetOwner()));
	}
	return static_cast<uint32>(ComputeAutomaticFloorId());
}

FString UNetSyncMovingFloorComponent::GetFloorIdHex() const
{
	return NetSyncStr::FromStd(StylyNetSync::Core::FormatMovingFloorId(static_cast<uint32>(FloorId)));
}

USceneComponent* UNetSyncMovingFloorComponent::GetFloorRoot() const
{
	AActor* Owner = GetOwner();
	if (Owner == nullptr)
	{
		return nullptr;
	}
	// An EMPTY FComponentReference is not null: GetComponent returns the owner's RootComponent for it, which is
	// exactly the default wanted here, but an unresolvable named reference must also fall back to the root.
	if (!FloorRootReference.ComponentProperty.IsNone() || !FloorRootReference.PathToComponent.IsEmpty())
	{
		if (USceneComponent* Referenced = Cast<USceneComponent>(FloorRootReference.GetComponent(Owner)))
		{
			return Referenced;
		}
	}
	return Owner->GetRootComponent();
}

// ---------------------------------------------------------------------------------------------
// Lifecycle / registration
// ---------------------------------------------------------------------------------------------

void UNetSyncMovingFloorComponent::BeginPlay()
{
	Super::BeginPlay();

	const UWorld* World = GetWorld();
	if (World == nullptr || World->GetNetMode() == NM_DedicatedServer)
	{
		// No networking in dedicated server worlds (see ANetSyncManager::PostInitializeComponents).
		SetComponentTickEnabled(false);
		return;
	}

	// After the floor actor itself (a floor that moves in TG_PostPhysics is moved before the rig is carried).
	AddTickPrerequisiteActor(GetOwner());

	Manager = ANetSyncManager::GetNetSyncManager(this);
	TryRegister(true);
}

void UNetSyncMovingFloorComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (AActor* RootActor = FloorRootActorPrerequisite.Get())
	{
		RemoveTickPrerequisiteActor(RootActor);
	}
	FloorRootActorPrerequisite.Reset();

	if (ANetSyncManager* Mgr = Manager.Get())
	{
		if (bFloorRegistered)
		{
			// Unity OnDisable. Takes the local avatar off the floor when it is on it.
			Mgr->UnregisterMovingFloor(static_cast<int32>(RegisteredFloorId));
		}
		Mgr->UnregisterMovingFloorComponentInternal(this);
	}
	bFloorRegistered = false;
	RegisteredFloorId = 0;
	RegisteredFloorRoot.Reset();
	Manager.Reset();
	ResetCarryState();
	bWasOnFloor = false;

	Super::EndPlay(EndPlayReason);
}

void UNetSyncMovingFloorComponent::OnManagerShutdownInternal()
{
	bFloorRegistered = false;
	RegisteredFloorId = 0;
	RegisteredFloorRoot.Reset();
	Manager.Reset();
	ResetCarryState();
	bWasOnFloor = false;
}

void UNetSyncMovingFloorComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	// Keep retrying until the manager exists (components created mid game, or a manager that was replaced).
	if (!bFloorRegistered || !Manager.IsValid())
	{
		const double Now = FPlatformTime::Seconds();
		if (Now >= NextRegisterAttemptTime && !TryRegister(false))
		{
			NextRegisterAttemptTime = Now + (Manager.IsValid() ? FloorComponentRefusedRetrySeconds : FloorComponentNoManagerRetrySeconds);
		}
	}

	TickLocalRigCarryInternal();
}

bool UNetSyncMovingFloorComponent::TryRegister(bool bLogWarning)
{
	if (bFloorRegistered)
	{
		if (Manager.IsValid())
		{
			return true;
		}
		// The manager is gone (destroyed / world teardown): register again with a future manager.
		bFloorRegistered = false;
		RegisteredFloorId = 0;
		FloorId = 0;
		RegisteredFloorRoot.Reset();
		ResetCarryState();
		bWasOnFloor = false;
	}

	if (!Manager.IsValid())
	{
		Manager = ANetSyncManager::GetNetSyncManager(this);
	}
	ANetSyncManager* Mgr = Manager.Get();
	if (Mgr == nullptr)
	{
		if (bLogWarning && !bWarnedNoManager)
		{
			bWarnedNoManager = true;
			UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncMovingFloor on '%s': NetSyncManager is not available"), *GetNameSafe(GetOwner()));
		}
		return false;
	}

	USceneComponent* Root = GetFloorRoot();
	if (Root == nullptr)
	{
		if (bLogWarning)
		{
			UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncMovingFloor on '%s' has no scene component to use as the floor"), *GetNameSafe(GetOwner()));
		}
		return false;
	}

	const uint32 Id = ResolveFloorId();
	if (!Mgr->RegisterMovingFloor(static_cast<int32>(Id), Root))
	{
		if (bLogWarning)
		{
			UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncMovingFloor on '%s': failed to register moving floor '%s' (duplicate id? Give one of the floors a Manual Floor Id)"),
				*GetNameSafe(GetOwner()), *NetSyncStr::FromStd(StylyNetSync::Core::FormatMovingFloorId(Id)));
		}
		return false;
	}

	RegisteredFloorId = Id;
	FloorId = static_cast<int32>(Id);
	RegisteredFloorRoot = Root;
	bFloorRegistered = true;

	// A floor root that belongs to another actor: tick after that actor too.
	if (AActor* RootActor = Root->GetOwner())
	{
		if (RootActor != GetOwner() && FloorRootActorPrerequisite.Get() != RootActor)
		{
			if (AActor* OldActor = FloorRootActorPrerequisite.Get())
			{
				RemoveTickPrerequisiteActor(OldActor);
			}
			AddTickPrerequisiteActor(RootActor);
			FloorRootActorPrerequisite = RootActor;
		}
	}
	Mgr->RegisterMovingFloorComponentInternal(this);
	return true;
}

// ---------------------------------------------------------------------------------------------
// Boarding
// ---------------------------------------------------------------------------------------------

bool UNetSyncMovingFloorComponent::GetCurrentFloorTransform(FTransform& OutTransform) const
{
	const USceneComponent* Root = RegisteredFloorRoot.Get();
	if (!NetSyncMovingFloorInternal::IsFloorComponentAlive(Root))
	{
		return false;
	}
	OutTransform = Root->GetComponentTransform();
	return true;
}

void UNetSyncMovingFloorComponent::ResetCarryState()
{
	bHasPreviousFloorPose = false;
}

void UNetSyncMovingFloorComponent::SyncBoardedState(bool bOnFloor)
{
	if (bOnFloor == bWasOnFloor)
	{
		return;
	}
	bWasOnFloor = bOnFloor;
	if (bOnFloor)
	{
		OnLocalAvatarBoarded.Broadcast();
	}
	else
	{
		OnLocalAvatarLeft.Broadcast();
	}
}

bool UNetSyncMovingFloorComponent::IsLocalAvatarOnFloor() const
{
	const ANetSyncManager* Mgr = Manager.Get();
	return Mgr != nullptr && bFloorRegistered && Mgr->IsLocalAvatarOnMovingFloorId(static_cast<int32>(RegisteredFloorId));
}

bool UNetSyncMovingFloorComponent::BoardLocalAvatar()
{
	if (!Manager.IsValid())
	{
		Manager = ANetSyncManager::GetNetSyncManager(this);
	}
	ANetSyncManager* Mgr = Manager.Get();
	if (Mgr == nullptr)
	{
		UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncMovingFloor on '%s': NetSyncManager is not available"), *GetNameSafe(GetOwner()));
		SyncBoardedState(false);
		return false;
	}
	if (!TryRegister(true))
	{
		SyncBoardedState(false);
		return false;
	}

	// Seed the delta tracker with the current floor pose so the first carry after boarding does not snap the rig by
	// the floor's accumulated motion (Unity: PrepareLocalXRRigCarry).
	ResetCarryState();
	if (bCarryLocalRigWhileOnFloor)
	{
		bHasPreviousFloorPose = GetCurrentFloorTransform(PreviousFloorTransform);
		EnsureLocalRigRoot();
	}

	const bool bBoarded = Mgr->BoardLocalAvatarOnMovingFloor(static_cast<int32>(RegisteredFloorId));
	if (!bBoarded)
	{
		ResetCarryState();
	}
	SyncBoardedState(bBoarded);
	return bBoarded;
}

void UNetSyncMovingFloorComponent::LeaveLocalAvatar()
{
	ANetSyncManager* Mgr = Manager.Get();
	if (Mgr != nullptr && bFloorRegistered && Mgr->IsLocalAvatarOnMovingFloorId(static_cast<int32>(RegisteredFloorId)))
	{
		Mgr->LeaveLocalAvatarFromMovingFloor();
	}
	ResetCarryState();
	SyncBoardedState(false);
}

void UNetSyncMovingFloorComponent::SetLocalRigRoot(USceneComponent* InRigRoot)
{
	LocalRigRoot = InRigRoot;
	bWarnedNoRig = false;
	// The rig changed: the delta tracking of the old rig does not apply.
	ResetCarryState();
}

// ---------------------------------------------------------------------------------------------
// Rig carry
// ---------------------------------------------------------------------------------------------

USceneComponent* UNetSyncMovingFloorComponent::EnsureLocalRigRoot()
{
	if (USceneComponent* Explicit = LocalRigRoot.Get())
	{
		if (IsValid(Explicit))
		{
			return Explicit;
		}
	}
	if (!LocalRigRootReference.ComponentProperty.IsNone() || !LocalRigRootReference.PathToComponent.IsEmpty())
	{
		if (USceneComponent* Referenced = Cast<USceneComponent>(LocalRigRootReference.GetComponent(GetOwner())))
		{
			LocalRigRoot = Referenced;
			return Referenced;
		}
	}

	// Default: the root component of the local avatar's actor, i.e. the whole rig (Unity RigTransformResolver carries the
	// root of the XR Origin the same way). Not the tracking origin: that is usually a child of the root (a VROrigin under
	// the capsule), and moving only it would leave the rest of the pawn behind. Not cached (the avatar may change).
	const ANetSyncManager* Mgr = Manager.Get();
	const UNetSyncAvatarComponent* Avatar = Mgr != nullptr ? Mgr->GetLocalAvatarInternal() : nullptr;
	if (Avatar != nullptr)
	{
		const AActor* AvatarOwner = Avatar->GetOwner();
		if (AvatarOwner != nullptr && AvatarOwner->GetRootComponent() != nullptr)
		{
			return AvatarOwner->GetRootComponent();
		}
	}

	if (!bWarnedNoRig && Avatar != nullptr)
	{
		// Unity: "Local XR Rig Root is required when Carry Local XR Rig While On Floor is enabled".
		bWarnedNoRig = true;
		UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncMovingFloor on '%s': the local rig root could not be resolved, so the rig is not carried. Set Local Rig Root Reference or call SetLocalRigRoot"), *GetNameSafe(GetOwner()));
	}
	return nullptr;
}

bool UNetSyncMovingFloorComponent::IsRigCarriedByCharacterMovement(const USceneComponent* Rig) const
{
	// The movement base following of the Character Movement Component (it moves the character with the component it
	// stands on) already carries the capsule and everything attached to it: moving it here as well would double the motion.
	if (Rig == nullptr)
	{
		return false;
	}
	const ANetSyncManager* Mgr = Manager.Get();
	const UNetSyncAvatarComponent* Avatar = Mgr != nullptr ? Mgr->GetLocalAvatarInternal() : nullptr;
	const ACharacter* Character = Avatar != nullptr ? Cast<ACharacter>(Avatar->GetOwner()) : nullptr;
	if (Character == nullptr || Rig->GetOwner() != Character)
	{
		return false;
	}
	// GetMovementBase() is deprecated in UE 5.8; this is what its wrapper returned.
	const UPrimitiveComponent* Base = Cast<UPrimitiveComponent>(Character->GetMovementBaseObject());
	if (Base == nullptr)
	{
		return false;
	}
	const AActor* BaseActor = Base->GetOwner();
	if (BaseActor == nullptr)
	{
		return false;
	}
	const USceneComponent* FloorRoot = RegisteredFloorRoot.Get();
	return BaseActor == GetOwner() || (FloorRoot != nullptr && BaseActor == FloorRoot->GetOwner());
}

void UNetSyncMovingFloorComponent::PollBoardingStateInternal()
{
	SyncBoardedState(IsLocalAvatarOnFloor());
}

void UNetSyncMovingFloorComponent::TickLocalRigCarryInternal()
{
	const bool bOnFloor = IsLocalAvatarOnFloor();
	SyncBoardedState(bOnFloor);

	if (!bCarryLocalRigWhileOnFloor || !bOnFloor)
	{
		bHasPreviousFloorPose = false;
		return;
	}

	FTransform Current = FTransform::Identity;
	if (!GetCurrentFloorTransform(Current))
	{
		bHasPreviousFloorPose = false;
		return;
	}

	if (bHasPreviousFloorPose)
	{
		const FTransform& Previous = PreviousFloorTransform;
		// Apply only the floor's per-frame delta on top of the rig's current pose: rig motion of this frame
		// (locomotion, snap turn, recenter) is preserved instead of being overwritten by a cached absolute pose.
		// An unmoved floor gives a zero delta, so the rig is not touched at all (exact comparison: an unmoved floor
		// yields bit identical transforms).
		if (!NetSyncMovingFloorInternal::IsSameTransform(Previous, Current))
		{
			USceneComponent* Rig = EnsureLocalRigRoot();
			if (Rig != nullptr && !IsRigCarriedByCharacterMovement(Rig))
			{
				// Same math as the core MovingFloorCarryRig (the floor scale is not applied to the rig), evaluated in double
				// precision UE space: delta = Current.Rotation * Previous.Rotation^-1,
				// rig position = Current.Position + delta * (Rig.Position - Previous.Position), rig rotation = delta * rig rotation.
				// (Equal to Rig * Previous^-1 * Current without the scale.)
				const FQuat DeltaRotation = Current.GetRotation().GetNormalized() * Previous.GetRotation().GetNormalized().Inverse();
				const FVector NewLocation = Current.GetLocation() + DeltaRotation.RotateVector(Rig->GetComponentLocation() - Previous.GetLocation());
				const FQuat NewRotation = (DeltaRotation * Rig->GetComponentQuat()).GetNormalized();
				Rig->SetWorldLocationAndRotation(NewLocation, NewRotation, false, nullptr, ETeleportType::TeleportPhysics);
			}
		}
	}

	PreviousFloorTransform = Current;
	bHasPreviousFloorPose = true;
}
