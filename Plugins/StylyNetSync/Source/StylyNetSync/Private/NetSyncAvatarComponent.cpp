// NetSyncAvatarComponent.cpp
// Part of the STYLY-NetSync Unreal Engine port.
// Ported from STYLY-NetSync NetSyncAvatar.cs and NetSyncTransformApplier.cs (Apache-2.0), modified
// for Unreal Engine (see the header for the Unity -> UE correspondence).
#include "NetSyncAvatarComponent.h"

#include "NetSyncBodyTransformSolverComponent.h"
#include "NetSyncManager.h"
#include "StylyNetSyncLog.h"

#include "Core/NetSyncClientCore.h"
#include "Core/NetSyncSmoothing.h"
#include "Core/NetSyncWire.h"
#include "UE/NetSyncCoordinatesInternal.h"
#include "UE/NetSyncHandPoseNormalizer.h"
#include "UE/NetSyncStringUtil.h"

#include "Camera/CameraComponent.h"
#include "Camera/PlayerCameraManager.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "HAL/PlatformTime.h"
#include "Features/IModularFeatures.h"
#include "HeadMountedDisplayTypes.h"
#include "IHandTracker.h"
#include "IXRTrackingSystem.h"
#include "MotionControllerComponent.h"

namespace
{
	// Unity: DefaultHandPosePositionSqrMagnitude = 1e-6 m^2 = 0.01 cm^2.
	constexpr double AvatarDefaultHandPoseSqrCm = 0.01;
	constexpr double AvatarDefaultHandPoseDegrees = 0.1;
	// Unity: EditorNoXrHandMinHeadDistanceSqrMagnitude = 0.0625 m^2 (25 cm).
	constexpr double AvatarDesktopHandMinHeadDistanceSqrCm = 625.0;
	// Unity: EditorNoXrHandHorizontalOffset 0.32 m, VerticalOffset -0.35 m, ForwardOffset 0 (head space).
	constexpr double AvatarDesktopHandSideCm = 32.0;
	constexpr double AvatarDesktopHandDownCm = -35.0;

	/** World transform of a scene component without scale. */
	FTransform AvatarWorldPoseOf(const USceneComponent* Component)
	{
		return FTransform(Component->GetComponentQuat(), Component->GetComponentLocation());
	}

	FTransform AvatarDesktopHandOffset(bool bRightHand)
	{
		// UE head space: X = forward, Y = right, Z = up.
		return FTransform(FQuat::Identity, FVector(0.0, bRightHand ? AvatarDesktopHandSideCm : -AvatarDesktopHandSideCm, AvatarDesktopHandDownCm));
	}

	void AvatarFillWire(StylyNetSync::Wire::TransformData& Out, const FTransform& World)
	{
		FQuat Rotation = World.GetRotation();
		Rotation.Normalize();
		Out.Position = FNetSyncCoordinatesInternal::ToWire(World.GetLocation());
		Out.Rotation = FNetSyncCoordinatesInternal::ToWire(Rotation);
	}

	void AvatarApplyWorldPose(USceneComponent* Component, const StylyNetSync::Core::PoseSampleData& Pose)
	{
		FQuat Rotation = FNetSyncCoordinatesInternal::FromWire(Pose.Rotation);
		Rotation.Normalize();
		Component->SetWorldLocationAndRotation(FNetSyncCoordinatesInternal::FromWire(Pose.Position), Rotation, false, nullptr, ETeleportType::TeleportPhysics);
	}

	/**
	 * Resolves a component reference to a scene component. An EMPTY FComponentReference is not null:
	 * FComponentReference::GetComponent returns the owner's RootComponent for it, which would defeat the
	 * "unspecified -> default" logic. An unspecified reference is therefore reported as nullptr. (Only
	 * ComponentProperty / PathToComponent are inspected: a reference that names only OtherActor is treated as
	 * unspecified too.)
	 */
	USceneComponent* AvatarResolveReference(const FComponentReference& Reference, AActor* Owner)
	{
		if (Reference.ComponentProperty.IsNone() && Reference.PathToComponent.IsEmpty())
		{
			return nullptr;
		}
		return Cast<USceneComponent>(Reference.GetComponent(Owner));
	}

	/** True when a head mounted display is active for this world (replaces UHeadMountedDisplayFunctionLibrary, which moved to XRBase). */
	bool AvatarIsHmdActive(UWorld* World)
	{
		return World != nullptr && GEngine != nullptr && GEngine->XRSystem.IsValid() && GEngine->XRSystem->IsHeadTrackingAllowedForWorld(*World);
	}

	/** Unity ApplyRemoteHandVisibility: the hand is shown while the sender flags it valid. */
	bool AvatarHandShouldBeShown(bool bSelfInitiallyVisible, const StylyNetSync::Core::RemoteChannelOutput& Channel)
	{
		return bSelfInitiallyVisible && Channel.Valid && Channel.HasPose;
	}
}

UNetSyncAvatarComponent::UNetSyncAvatarComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	// Keep sending poses (the server drops a silent client after ~5 s) and keep remote avatars updating while paused.
	PrimaryComponentTick.bTickEvenWhenPaused = true;
	// After camera / motion controller / physics updates (see ANetSyncManager).
	PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
}

// ---------------------------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------------------------

void UNetSyncAvatarComponent::BeginPlay()
{
	Super::BeginPlay();

	// An actor spawned by the manager (RemoteAvatarClass) is owned by it: that is a remote avatar.
	// The manager calls InitializeRemoteInternal right after the spawn returned.
	const AActor* Owner = GetOwner();
	if (Owner != nullptr && Cast<ANetSyncManager>(Owner->GetOwner()) != nullptr)
	{
		Role = EAvatarRole::Remote;
	}

	ResolveBodyParts();
	EnsureManager();

	// Remote avatar: the manager hands over the identity before SpawnActor, so it is known right here.
	if (Role == EAvatarRole::Remote && !bRemoteInitialized)
	{
		ANetSyncManager* Spawner = Owner != nullptr ? Cast<ANetSyncManager>(Owner->GetOwner()) : nullptr;
		int32 PendingClientNo = 0;
		FString PendingDeviceId;
		if (Spawner != nullptr && Spawner->GetPendingRemoteInitInternal(PendingClientNo, PendingDeviceId))
		{
			ApplyRemoteInitialization(Spawner, PendingClientNo, PendingDeviceId);
		}
	}
}

void UNetSyncAvatarComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (ANetSyncManager* Mgr = Manager.Get())
	{
		if (Role == EAvatarRole::Local)
		{
			Mgr->UnregisterLocalAvatarInternal(this);
		}
		Mgr->UnregisterAvatarInternal(this);
		if (bManagerPrerequisiteAdded)
		{
			RemoveTickPrerequisiteActor(Mgr);
		}
	}
	Manager.Reset();
	bRegisteredWithManager = false;
	bManagerPrerequisiteAdded = false;
	ReleaseInterpolator();
	ReleaseHandNormalizers();

	Super::EndPlay(EndPlayReason);
}

void UNetSyncAvatarComponent::BeginDestroy()
{
	ReleaseInterpolator();
	ReleaseHandNormalizers();
	Super::BeginDestroy();
}

void UNetSyncAvatarComponent::ReleaseInterpolator()
{
	delete Interpolator;
	Interpolator = nullptr;
	InterpolatorEstimator = nullptr;
}

void UNetSyncAvatarComponent::ReleaseHandNormalizers()
{
	// A hand that was flagged lost by its normalizer becomes valid again (no event): nothing would ever restore it.
	if (RightHandNormalizer != nullptr && RightHandNormalizer->GetState() == FNetSyncHandPoseNormalizer::EState::TrueLost)
	{
		bRightHandPoseValid = true;
	}
	if (LeftHandNormalizer != nullptr && LeftHandNormalizer->GetState() == FNetSyncHandPoseNormalizer::EState::TrueLost)
	{
		bLeftHandPoseValid = true;
	}
	delete RightHandNormalizer;
	RightHandNormalizer = nullptr;
	delete LeftHandNormalizer;
	LeftHandNormalizer = nullptr;
	bRightNormalizedHandValid = false;
	bLeftNormalizedHandValid = false;
}

bool UNetSyncAvatarComponent::EnsureManager()
{
	if (!Manager.IsValid())
	{
		Manager = ANetSyncManager::GetNetSyncManager(this);
		bRegisteredWithManager = false;
		bManagerPrerequisiteAdded = false;
	}
	ANetSyncManager* Mgr = Manager.Get();
	if (Mgr == nullptr)
	{
		return false;
	}
	if (!bRegisteredWithManager)
	{
		Mgr->RegisterAvatarInternal(this);
		bRegisteredWithManager = true;
	}
	if (!bManagerPrerequisiteAdded)
	{
		// Tick order inside TG_PostUpdateWork: the manager first (moving floor rig carry, core Tick that delivers the
		// room poses), then the avatars (send the local pose / apply the interpolated remote pose). Without this the
		// order of two tick functions of the same group is undefined, and a local pose could be read before the rig
		// was carried by the floor, or a remote pose applied one frame late.
		AddTickPrerequisiteActor(Mgr);
		bManagerPrerequisiteAdded = true;
	}
	return true;
}

void UNetSyncAvatarComponent::OnManagerShutdownInternal()
{
	ReleaseInterpolator();
	ReleaseHandNormalizers();
	if (bManagerPrerequisiteAdded)
	{
		if (ANetSyncManager* Mgr = Manager.Get())
		{
			RemoveTickPrerequisiteActor(Mgr);
		}
	}
	Manager.Reset();
	bRegisteredWithManager = false;
	bManagerPrerequisiteAdded = false;
	if (Role == EAvatarRole::Local)
	{
		// Be ready to register again with a future manager.
		Role = EAvatarRole::Unassigned;
	}
}

void UNetSyncAvatarComponent::ResolveBodyParts()
{
	AActor* Owner = GetOwner();
	if (Owner == nullptr)
	{
		return;
	}

	if (!bBodyPartsSetExplicitly)
	{
		HeadComponent = AvatarResolveReference(HeadReference, Owner);
		RightHandComponent = AvatarResolveReference(RightHandReference, Owner);
		LeftHandComponent = AvatarResolveReference(LeftHandReference, Owner);
		TrackingOriginComponent = AvatarResolveReference(TrackingOriginReference, Owner);
		VirtualComponents.Reset();
		for (const FComponentReference& Reference : VirtualTransformReferences)
		{
			VirtualComponents.Add(AvatarResolveReference(Reference, Owner));
		}
	}

	// Default head (local avatars only): the owner's camera. Without one the player camera viewpoint is
	// used at runtime (see GetHeadWorldTransform).
	if (HeadComponent == nullptr && Role != EAvatarRole::Remote)
	{
		USceneComponent* Camera = Owner->FindComponentByClass<UCameraComponent>();
		if (Camera != nullptr)
		{
			HeadComponent = Camera;
		}
	}
}

void UNetSyncAvatarComponent::SetBodyParts(USceneComponent* InHead, USceneComponent* InRightHand, USceneComponent* InLeftHand,
	const TArray<USceneComponent*>& InVirtualTransforms, USceneComponent* InTrackingOrigin)
{
	// The effective tracking origin is the explicit one, else the parent of the head.
	const auto EffectiveOrigin = [](const USceneComponent* Origin, const USceneComponent* Head) -> const USceneComponent*
	{
		return Origin != nullptr ? Origin : (Head != nullptr ? Head->GetAttachParent() : nullptr);
	};
	const bool bOriginChanged = EffectiveOrigin(InTrackingOrigin, InHead) != EffectiveOrigin(TrackingOriginComponent.Get(), HeadComponent.Get());
	const bool bHandsChanged = InHead != HeadComponent.Get() || InRightHand != RightHandComponent.Get() || InLeftHand != LeftHandComponent.Get();
	const int32 OldVirtualCount = VirtualComponents.Num();

	bBodyPartsSetExplicitly = true;
	HeadComponent = InHead;
	RightHandComponent = InRightHand;
	LeftHandComponent = InLeftHand;
	TrackingOriginComponent = InTrackingOrigin;
	VirtualComponents.Reset();
	for (USceneComponent* Virtual : InVirtualTransforms)
	{
		VirtualComponents.Add(Virtual);
	}
	// A pending local capture belongs to the old parts: redo it only when the relevant parts changed (calling
	// SetBodyParts again with the same tracking origin must not re-capture the initial origin while running).
	if (bOriginChanged)
	{
		bOriginCaptured = false;
	}
	if (bHandsChanged)
	{
		bHandOffsetsCaptured = false;
	}

	if (Role == EAvatarRole::Remote)
	{
		// Parts may be set after BeginPlay: refresh the visibility bookkeeping and the interpolator layout.
		CacheInitialHandVisibility();
		if (bRemoteInitialized && VirtualComponents.Num() != OldVirtualCount)
		{
			CreateInterpolator();
		}
	}
}

void UNetSyncAvatarComponent::CaptureHandVisibility(USceneComponent* Hand, FHandVisibilityState& State)
{
	State = FHandVisibilityState();
	State.bCaptured = true;
	if (Hand == nullptr)
	{
		return;
	}
	State.bSelfInitiallyVisible = Hand->IsVisible();
	State.bShown = State.bSelfInitiallyVisible;
	TArray<USceneComponent*> Descendants;
	Hand->GetChildrenComponents(true, Descendants);
	for (USceneComponent* Child : Descendants)
	{
		if (Child != nullptr)
		{
			State.Children.Add(TPair<TWeakObjectPtr<USceneComponent>, bool>(Child, Child->IsVisible()));
		}
	}
}

void UNetSyncAvatarComponent::ApplyHandVisibility(USceneComponent* Hand, FHandVisibilityState& State, bool bShouldBeShown)
{
	if (Hand == nullptr || State.bShown == bShouldBeShown)
	{
		return;
	}
	State.bShown = bShouldBeShown;
	// Never propagate: every component is set individually so that children that were hidden on purpose stay hidden.
	if (bShouldBeShown)
	{
		Hand->SetVisibility(State.bSelfInitiallyVisible, false);
		for (const TPair<TWeakObjectPtr<USceneComponent>, bool>& Child : State.Children)
		{
			if (USceneComponent* ChildComponent = Child.Key.Get())
			{
				ChildComponent->SetVisibility(Child.Value, false);
			}
		}
	}
	else
	{
		Hand->SetVisibility(false, false);
		for (const TPair<TWeakObjectPtr<USceneComponent>, bool>& Child : State.Children)
		{
			if (USceneComponent* ChildComponent = Child.Key.Get())
			{
				ChildComponent->SetVisibility(false, false);
			}
		}
	}
}

void UNetSyncAvatarComponent::CacheInitialHandVisibility()
{
	CaptureHandVisibility(RightHandComponent, RightHandVisibility);
	CaptureHandVisibility(LeftHandComponent, LeftHandVisibility);
}

bool UNetSyncAvatarComponent::IsLocalAvatar() const
{
	return Role == EAvatarRole::Local;
}

bool UNetSyncAvatarComponent::HasRemotePose() const
{
	return Interpolator != nullptr && Interpolator->HasAnySnapshot();
}

void UNetSyncAvatarComponent::SetHandPoseValid(bool bRightHand, bool bValid)
{
	if (bRightHand)
	{
		bRightHandPoseValid = bValid;
	}
	else
	{
		bLeftHandPoseValid = bValid;
	}
}

bool UNetSyncAvatarComponent::GetHeadWorldPose(FTransform& OutHead) const
{
	return GetHeadWorldTransform(OutHead);
}

void UNetSyncAvatarComponent::NotifyHandTrackingStateChanged(bool bRightHand, bool bTracking)
{
	// Unity NetSyncAvatar.NotifyHandTrackingStateChanged: validity flag + event.
	SetHandPoseValid(bRightHand, bTracking);

	const EControllerHand Hand = bRightHand ? EControllerHand::Right : EControllerHand::Left;
	UE_LOG(LogStylyNetSync, Log, TEXT("%s hand tracking %s"), bRightHand ? TEXT("Right") : TEXT("Left"), bTracking ? TEXT("restored") : TEXT("lost"));
	if (bTracking)
	{
		OnHandTrackingRestored.Broadcast(Hand);
	}
	else
	{
		OnHandTrackingLost.Broadcast(Hand);
	}
}

void UNetSyncAvatarComponent::UpdateHandNormalizers(bool bHasHead, const FTransform& HeadWorld)
{
	bRightNormalizedHandValid = false;
	bLeftNormalizedHandValid = false;

	if (!bEnableHandPoseNormalizer || !AvatarIsHmdActive(GetWorld()))
	{
		ReleaseHandNormalizers();
		return;
	}

	// Query the hand trackers (OpenXR hand tracking plugin, vendor plugins) for the wrist of both hands. The modular
	// feature list lock is held only for the queries (the tracker pointers must stay valid meanwhile; a tracker plugin may
	// register / unregister on another thread), not while the events below run.
	// Keypoint poses are reported in TRACKING space (the OpenXR implementation does not apply TrackingToWorld), so they
	// are brought to the world with the tracking-to-world transform of the XR system.
	bool bTrackerAvailable = false;
	bool bWristTracked[2] = { false, false };
	FTransform WristInWorld[2] = { FTransform::Identity, FTransform::Identity };
	FTransform WristInTracking[2] = { FTransform::Identity, FTransform::Identity };
	{
		IModularFeatures::FScopedLockModularFeatureList ModularFeatureListLock;
		FTransform TrackingToWorld = FTransform::Identity;
		if (GEngine != nullptr && GEngine->XRSystem.IsValid())
		{
			TrackingToWorld = GEngine->XRSystem->GetTrackingToWorldTransform();
		}
		const TArray<IHandTracker*> Trackers = IModularFeatures::Get().GetModularFeatureImplementations<IHandTracker>(IHandTracker::GetModularFeatureName());
		for (IHandTracker* Tracker : Trackers)
		{
			bTrackerAvailable = bTrackerAvailable || Tracker != nullptr;
		}
		for (int32 HandIndex = 0; HandIndex < 2; ++HandIndex)
		{
			const bool bRightHand = HandIndex == 0;
			if ((bRightHand ? RightHandComponent.Get() : LeftHandComponent.Get()) == nullptr)
			{
				continue;
			}
			const EControllerHand ControllerHand = bRightHand ? EControllerHand::Right : EControllerHand::Left;
			for (IHandTracker* Tracker : Trackers)
			{
				FTransform Keypoint = FTransform::Identity;
				float Radius = 0.0f;
				if (Tracker != nullptr && Tracker->GetKeypointState(ControllerHand, EHandKeypoint::Wrist, Keypoint, Radius))
				{
					FQuat TrackingRotation = Keypoint.GetRotation();
					TrackingRotation.Normalize();
					WristInTracking[HandIndex] = FTransform(TrackingRotation, Keypoint.GetLocation());
					const FTransform KeypointInWorld = Keypoint * TrackingToWorld;
					FQuat WorldRotation = KeypointInWorld.GetRotation();
					WorldRotation.Normalize();
					WristInWorld[HandIndex] = FTransform(WorldRotation, KeypointInWorld.GetLocation());
					bWristTracked[HandIndex] = true;
					break;
				}
			}
		}
	}

	const double Now = FPlatformTime::Seconds();
	for (int32 HandIndex = 0; HandIndex < 2; ++HandIndex)
	{
		const bool bRightHand = HandIndex == 0;
		USceneComponent* Hand = bRightHand ? RightHandComponent.Get() : LeftHandComponent.Get();
		FNetSyncHandPoseNormalizer*& Normalizer = bRightHand ? RightHandNormalizer : LeftHandNormalizer;
		if (Hand == nullptr)
		{
			continue; // Unity: no hand Transform, no normalizer.
		}
		if (Normalizer == nullptr)
		{
			Normalizer = new FNetSyncHandPoseNormalizer();
		}

		FNetSyncHandPoseNormalizer::FInput Input;
		Input.bTrackerAvailable = bTrackerAvailable;
		Input.bHasHead = bHasHead;
		Input.HeadWorld = HeadWorld;
		Input.NowSeconds = Now;
		// World pose: sent, applied to the hand and the base of the held pose of a lost hand. Tracking space pose: only for
		// the stale check (a moving rig must not make a still wrist look "moving").
		Input.bRawTracked = bWristTracked[HandIndex];
		Input.WristWorld = WristInWorld[HandIndex];
		Input.WristTracking = WristInTracking[HandIndex];

		// Unity: ControllerMode is entered while the TrackedPoseDriver (controller input) is active.
		const UMotionControllerComponent* MotionController = Cast<UMotionControllerComponent>(Hand);
		Input.bControllerActive = MotionController != nullptr && MotionController->IsTracked();

		const FNetSyncHandPoseNormalizer::FResult Result = Normalizer->Update(Input);
		if (Result.bHasHandPose)
		{
			FTransform& NormalizedWorld = bRightHand ? RightNormalizedHandWorld : LeftNormalizedHandWorld;
			NormalizedWorld = Result.HandPoseWorld;
			if (bRightHand)
			{
				bRightNormalizedHandValid = true;
			}
			else
			{
				bLeftNormalizedHandValid = true;
			}
			if (bApplyNormalizedPoseToHandComponents)
			{
				Hand->SetWorldLocationAndRotation(Result.HandPoseWorld.GetLocation(), Result.HandPoseWorld.GetRotation(), false, nullptr, ETeleportType::TeleportPhysics);
			}
		}
		if (Result.bHasEvent)
		{
			NotifyHandTrackingStateChanged(bRightHand, Result.bEventTracking);
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------------------------

void UNetSyncAvatarComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	if (!EnsureManager())
	{
		return;
	}
	StylyNetSync::Core::NetSyncClientCore* Core = Manager->GetCoreInternal();
	if (Core == nullptr)
	{
		return;
	}

	const double Now = FPlatformTime::Seconds();

	if (Role == EAvatarRole::Unassigned)
	{
		TryAssignLocalRole();
	}

	if (Role == EAvatarRole::Local)
	{
		TickLocal(Core, Now);
	}
	else if (Role == EAvatarRole::Remote)
	{
		TickRemote(DeltaTime, Now);
	}
}

void UNetSyncAvatarComponent::TryAssignLocalRole()
{
	const AActor* Owner = GetOwner();
	if (Owner == nullptr)
	{
		return;
	}

	// A pawn is only "the local player" when a local controller possesses it. Pawns without a controller
	// yet are re-checked next tick (possession can happen after BeginPlay).
	if (const APawn* Pawn = Cast<APawn>(Owner))
	{
		if (!Pawn->IsLocallyControlled())
		{
			if (Pawn->GetController() != nullptr)
			{
				Role = EAvatarRole::Inactive; // Possessed by a non-local controller (a remote player's pawn).
			}
			return;
		}
	}

	if (Manager->RegisterLocalAvatarInternal(this))
	{
		Role = EAvatarRole::Local;
		bOriginCaptured = false;
		bHandOffsetsCaptured = false;
		UE_LOG(LogStylyNetSync, Log, TEXT("Local NetSync avatar registered on '%s'"), *GetNameSafe(Owner));
	}
	else
	{
		Role = EAvatarRole::Inactive;
		UE_LOG(LogStylyNetSync, Warning, TEXT("'%s': another local NetSync avatar already exists; this component stays inactive"), *GetNameSafe(Owner));
	}
}

void UNetSyncAvatarComponent::TickLocal(StylyNetSync::Core::NetSyncClientCore* Core, double NowSeconds)
{
	// Unity: NetSyncAvatar.Update copies the client number of the manager.
	ClientNo = Core->GetClientNo();
	DeviceId = Manager->GetDeviceId();

	StylyNetSync::Core::LocalPoseSource Source;
	BuildLocalPoseSource(Source); // Also refreshes PhysicalTransform.

	// Stealth clients send no avatar (the core sends the stealth heartbeat itself).
	if (Core->IsRunning() && !Core->IsStealthMode())
	{
		// World poses in; the core applies the local moving floor (floor-local head / hands / virtuals and the
		// MovingFloorLocal flag while boarded), the send policy (SendRate cap, only on change, 1 Hz heartbeat) and
		// fills DeviceId / PoseSeq. Runs after the manager ticked (tick prerequisite, see EnsureManager), i.e. after
		// the moving floor carried the rig this frame.
		Core->UpdateLocalPoseFromWorld(Source, NowSeconds);
	}
}

void UNetSyncAvatarComponent::TickRemote(float DeltaTime, double NowSeconds)
{
	if (Interpolator == nullptr || !Manager.IsValid())
	{
		return;
	}
	// The manager can have been restarted (new estimator): the interpolator would point to freed memory.
	if (Manager->GetTimeEstimatorInternal() != InterpolatorEstimator)
	{
		CreateInterpolator();
		return;
	}
	// An empty channel samples as the origin, so skip until the first snapshot arrived.
	if (!Interpolator->HasAnySnapshot())
	{
		return;
	}

	// Moving floor (Unity NetSyncAvatar.Update): a sender standing on a floor sends floor-local poses. Resolve the
	// CURRENT pose of that floor on this client (null while the floor id / floor is unknown: the interpolator then
	// holds head / hands / virtuals instead of showing floor-local values as world poses).
	StylyNetSync::Core::NetSyncClientCore* Core = Manager->GetCoreInternal();
	StylyNetSync::Core::MovingFloorPose Floor;
	bool bHaveFloor = false;
	if (Core != nullptr && Interpolator->IsMovingFloorLocal())
	{
		bHaveFloor = Core->TryGetMovingFloorForClient(ClientNo, true, Floor);
	}

	Interpolator->Tick(DeltaTime, NowSeconds, bHaveFloor ? &Floor : nullptr);
	const StylyNetSync::Core::RemotePoseOutput& Output = Interpolator->Output();
	// A held floor pose (bFloorHeld) still advances the physical channel.
	if (Output.Applied || Output.bFloorHeld)
	{
		ApplyRemoteOutput(Output, false);
	}
}

void UNetSyncAvatarComponent::ReapplyMovingFloorInternal()
{
	if (Role != EAvatarRole::Remote || Interpolator == nullptr || !Manager.IsValid())
	{
		return;
	}
	if (!Interpolator->IsMovingFloorLocal() || !Interpolator->LastTickApplied())
	{
		return;
	}
	StylyNetSync::Core::NetSyncClientCore* Core = Manager->GetCoreInternal();
	if (Core == nullptr)
	{
		return;
	}
	// Unity ReapplyLatestMovingFloorPose: no warning here (TickRemote already reported a missing floor).
	StylyNetSync::Core::MovingFloorPose Floor;
	if (Core->TryGetMovingFloorForClient(ClientNo, false, Floor) && Interpolator->ReapplyLatestMovingFloor(Floor))
	{
		ApplyRemoteOutput(Interpolator->Output(), true);

		// The pose changed after the solver ticked: run the body estimation again on the re-projected pose (Unity:
		// BodyTransformSolver 10010 runs after MovingFloorLateApplier 10000).
		if (const AActor* Owner = GetOwner())
		{
			TInlineComponentArray<UNetSyncBodyTransformSolverComponent*> Solvers(Owner);
			for (UNetSyncBodyTransformSolverComponent* Solver : Solvers)
			{
				if (Solver != nullptr)
				{
					Solver->SolveForAvatarInternal(this);
				}
			}
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Local pose (UE world -> wire)
// ---------------------------------------------------------------------------------------------

APlayerCameraManager* UNetSyncAvatarComponent::FindCameraManager() const
{
	const APawn* Pawn = Cast<APawn>(GetOwner());
	APlayerController* Controller = Pawn != nullptr ? Cast<APlayerController>(Pawn->GetController()) : nullptr;
	if (Controller == nullptr && GetWorld() != nullptr)
	{
		Controller = GetWorld()->GetFirstPlayerController();
	}
	return Controller != nullptr ? Controller->PlayerCameraManager.Get() : nullptr;
}

bool UNetSyncAvatarComponent::GetHeadWorldTransform(FTransform& OutHead) const
{
	if (HeadComponent != nullptr)
	{
		OutHead = AvatarWorldPoseOf(HeadComponent);
		return true;
	}
	// Desktop fallback (no camera component on the owner): the player camera viewpoint.
	const APlayerCameraManager* CameraManager = FindCameraManager();
	if (CameraManager != nullptr)
	{
		OutHead = FTransform(CameraManager->GetCameraRotation().Quaternion(), CameraManager->GetCameraLocation());
		return true;
	}
	return false;
}

bool UNetSyncAvatarComponent::GetOriginWorldTransform(FTransform& OutOrigin) const
{
	const USceneComponent* Origin = TrackingOriginComponent;
	if (Origin == nullptr && HeadComponent != nullptr)
	{
		Origin = HeadComponent->GetAttachParent();
	}
	if (Origin == nullptr)
	{
		return false;
	}
	OutOrigin = AvatarWorldPoseOf(Origin);
	return true;
}

bool UNetSyncAvatarComponent::ResolveLocalHandPose(bool bRightHand, const FTransform& HeadWorld, bool bHasOrigin,
	const FTransform& OriginWorld, FTransform& OutWorld)
{
	const USceneComponent* Hand = bRightHand ? RightHandComponent.Get() : LeftHandComponent.Get();
	if (Hand == nullptr)
	{
		return false; // Unity IsHandPoseValid: null transform.
	}

	// Unity (editor, no XR device): hands follow the head at the offset they had at startup.
	const bool bHmdActive = AvatarIsHmdActive(GetWorld());
	if (bUseDesktopHandFallback && !bHmdActive)
	{
		const FTransform& Relative = bRightHand ? RightHandRelativeToHead : LeftHandRelativeToHead;
		OutWorld = Relative * HeadWorld;
		return true;
	}

	if (!(bRightHand ? bRightHandPoseValid : bLeftHandPoseValid))
	{
		return false;
	}

	// Hand tracking: the normalized (wrist joint) pose replaces the hand component pose. It is already known to be
	// a real pose, so the "motion controller not tracked" and "default pose" checks below do not apply.
	if (bHmdActive && (bRightHand ? bRightNormalizedHandValid : bLeftNormalizedHandValid))
	{
		OutWorld = bRightHand ? RightNormalizedHandWorld : LeftNormalizedHandWorld;
		return true;
	}

	// A motion controller that is not tracked this frame has no valid pose (Unity: invalid input device).
	if (bHmdActive)
	{
		if (const UMotionControllerComponent* MotionController = Cast<UMotionControllerComponent>(Hand))
		{
			if (!MotionController->IsTracked())
			{
				return false;
			}
		}
	}

	OutWorld = AvatarWorldPoseOf(Hand);

	// Unity IsDefaultHandPose: TrackedPoseDriver reports the default pose (at the origin, identity rotation)
	// while no controller is bound. UE adaptation: the default pose is "at the tracking origin" (the Unity
	// check uses the world origin, which only works for a rig at the world origin).
	const FTransform HandLocal = bHasOrigin ? OutWorld.GetRelativeTransform(OriginWorld) : OutWorld;
	const FTransform HeadLocal = bHasOrigin ? HeadWorld.GetRelativeTransform(OriginWorld) : HeadWorld;
	const bool bHandAtDefaultPosition = HandLocal.GetLocation().SizeSquared() <= AvatarDefaultHandPoseSqrCm;
	const bool bHandAtDefaultRotation = FMath::RadiansToDegrees(FQuat::Identity.AngularDistance(HandLocal.GetRotation())) <= AvatarDefaultHandPoseDegrees;
	const bool bHeadAtOrigin = HeadLocal.GetLocation().SizeSquared() <= AvatarDefaultHandPoseSqrCm;
	if (bHandAtDefaultPosition && bHandAtDefaultRotation && !bHeadAtOrigin)
	{
		return false;
	}
	return true;
}

USceneComponent* UNetSyncAvatarComponent::GetEffectiveTrackingOrigin() const
{
	USceneComponent* Origin = TrackingOriginComponent;
	if (Origin == nullptr && HeadComponent != nullptr)
	{
		Origin = HeadComponent->GetAttachParent();
	}
	return Origin;
}

bool UNetSyncAvatarComponent::BuildLocalPoseSource(StylyNetSync::Core::LocalPoseSource& OutSource)
{
	namespace Wire = StylyNetSync::Wire;

	FTransform HeadWorld = FTransform::Identity;
	const bool bHasHead = GetHeadWorldTransform(HeadWorld);
	if (!bHasHead && !bWarnedNoHead)
	{
		bWarnedNoHead = true;
		UE_LOG(LogStylyNetSync, Warning, TEXT("Local NetSync avatar on '%s' has no head (no camera component, no player camera): the head is sent as invalid"), *GetNameSafe(GetOwner()));
	}

	FTransform OriginWorld = FTransform::Identity;
	const bool bHasOrigin = GetOriginWorldTransform(OriginWorld);
	if (bHasOrigin && !bOriginCaptured)
	{
		// Unity NetSyncManager.Start: _physicalOffsetPosition / Rotation = XR Origin pose at startup.
		InitialOriginWorld = OriginWorld;
		bOriginCaptured = true;
	}

	// Desktop hand fallback offsets (Unity CacheInitialHeadRelativePose).
	if (bHasHead && !bHandOffsetsCaptured)
	{
		const auto CaptureOffset = [&HeadWorld](const USceneComponent* Hand, bool bRightHand, FTransform& OutOffset)
		{
			OutOffset = AvatarDesktopHandOffset(bRightHand);
			if (Hand != nullptr)
			{
				const FTransform Relative = AvatarWorldPoseOf(Hand).GetRelativeTransform(HeadWorld);
				if (Relative.GetLocation().SizeSquared() >= AvatarDesktopHandMinHeadDistanceSqrCm)
				{
					OutOffset = Relative;
				}
			}
		};
		CaptureOffset(RightHandComponent.Get(), true, RightHandRelativeToHead);
		CaptureOffset(LeftHandComponent.Get(), false, LeftHandRelativeToHead);
		bHandOffsetsCaptured = true;
	}

	// Hand pose normalizer (Unity HandPoseNormalizer.LateUpdate): runs before the hands are resolved below.
	UpdateHandNormalizers(bHasHead, HeadWorld);

	// The flags (HeadValid / RightValid / LeftValid / PhysicalValid / VirtualsValid / MovingFloorLocal) are built by the
	// core from this source (Unity BuildPoseFlags).
	OutSource = StylyNetSync::Core::LocalPoseSource();
	OutSource.bStealth = false;
	OutSource.bHasHead = bHasHead;

	// ----- Hands -----
	FTransform RightWorld = FTransform::Identity;
	FTransform LeftWorld = FTransform::Identity;
	OutSource.bRightValid = bHasHead && ResolveLocalHandPose(true, HeadWorld, bHasOrigin, OriginWorld, RightWorld);
	OutSource.bLeftValid = bHasHead && ResolveLocalHandPose(false, HeadWorld, bHasOrigin, OriginWorld, LeftWorld);

	// ----- Poses (UE world space, converted to the wire space; floor localisation is done by the core) -----
	if (bHasHead)
	{
		AvatarFillWire(OutSource.Head, HeadWorld);
	}
	if (OutSource.bRightValid)
	{
		AvatarFillWire(OutSource.RightHand, RightWorld);
	}
	if (OutSource.bLeftValid)
	{
		AvatarFillWire(OutSource.LeftHand, LeftWorld);
	}

	// ----- Virtual transforms -----
	const int32 VirtualCount = FMath::Min(VirtualComponents.Num(), static_cast<int32>(Wire::MAX_VIRTUAL_TRANSFORMS));
	OutSource.Virtuals.resize(static_cast<size_t>(VirtualCount));
	for (int32 Index = 0; Index < VirtualCount; ++Index)
	{
		const USceneComponent* Virtual = VirtualComponents[Index];
		StylyNetSync::Core::LocalPoseSource::VirtualSlot& Slot = OutSource.Virtuals[static_cast<size_t>(Index)];
		Slot.bPresent = Virtual != nullptr;
		if (Virtual != nullptr)
		{
			AvatarFillWire(Slot.World, AvatarWorldPoseOf(Virtual));
		}
	}

	// ----- XR origin delta (Unity NetSyncManager.ComputeXrOriginDelta) -----
	// P0 / yaw0 = tracking origin at startup, P1 / yaw1 = tracking origin now (wire space, yaw in degrees;
	// UE yaw about Z equals Unity yaw about Y, same sign). Without a tracking origin both are the same pose,
	// i.e. a zero delta (Unity: _XrOriginTransform == null). Sent in the physical slot while NOT on a moving floor.
	Wire::Vec3 P0;
	Wire::Vec3 P1;
	float Yaw0 = 0.0f;
	float Yaw1 = 0.0f;
	if (bHasOrigin && bOriginCaptured)
	{
		P0 = FNetSyncCoordinatesInternal::ToWire(InitialOriginWorld.GetLocation());
		Yaw0 = FNetSyncCoordinates::ToWireYawDegrees(InitialOriginWorld.Rotator().Yaw);
		P1 = FNetSyncCoordinatesInternal::ToWire(OriginWorld.GetLocation());
		Yaw1 = FNetSyncCoordinates::ToWireYawDegrees(OriginWorld.Rotator().Yaw);
	}
	Wire::ComputeXrOriginDelta(P0, Yaw0, P1, Yaw1, OutSource.XrOriginDeltaPosition, OutSource.XrOriginDeltaYaw);

	// ----- Physical pose (Unity: head.localPosition + physicalOffset, head.localRotation * Euler(offset)) -----
	// Head relative to the tracking origin plus the initial origin pose. Without a tracking origin the head's
	// world pose is used. Sent in the physical slot only while ON a moving floor (the real HMD pose in the rig).
	const FTransform HeadLocal = bHasOrigin ? HeadWorld.GetRelativeTransform(OriginWorld) : HeadWorld;
	const FVector OffsetPosition = bOriginCaptured ? InitialOriginWorld.GetLocation() : FVector::ZeroVector;
	const FQuat OffsetRotation = bOriginCaptured ? InitialOriginWorld.GetRotation() : FQuat::Identity;
	FQuat PhysicalRotation = HeadLocal.GetRotation() * OffsetRotation;
	PhysicalRotation.Normalize();
	PhysicalTransform = FTransform(PhysicalRotation, HeadLocal.GetLocation() + OffsetPosition);
	AvatarFillWire(OutSource.Physical, PhysicalTransform);

	return true;
}

// ---------------------------------------------------------------------------------------------
// Remote avatar (wire -> UE world)
// ---------------------------------------------------------------------------------------------

void UNetSyncAvatarComponent::InitializeRemoteInternal(ANetSyncManager* InManager, int32 InClientNo, const FString& InDeviceId)
{
	// Normally already done in BeginPlay (identity handed over before the spawn); this covers actors whose
	// BeginPlay did not run the initialization.
	if (bRemoteInitialized)
	{
		return;
	}
	ApplyRemoteInitialization(InManager, InClientNo, InDeviceId);
}

void UNetSyncAvatarComponent::ApplyRemoteInitialization(ANetSyncManager* InManager, int32 InClientNo, const FString& InDeviceId)
{
	Manager = InManager;
	bRegisteredWithManager = false;
	ClientNo = InClientNo;
	DeviceId = InDeviceId;
	Role = EAvatarRole::Remote;
	bRemoteInitialized = true;
	bHasAppliedRemotePose = false;

	ResolveBodyParts();
	CacheInitialHandVisibility();
	CreateInterpolator();
	EnsureManager();

	OnRemoteInitialized.Broadcast(ClientNo, DeviceId);
}

void UNetSyncAvatarComponent::CreateInterpolator()
{
	namespace Core = StylyNetSync::Core;

	ReleaseInterpolator();

	ANetSyncManager* InManager = Manager.Get();
	Core::NetSyncClientCore* ManagerCore = InManager != nullptr ? InManager->GetCoreInternal() : nullptr;
	Core::NetSyncTimeEstimator* Estimator = InManager != nullptr ? InManager->GetTimeEstimatorInternal() : nullptr;
	if (ManagerCore == nullptr || Estimator == nullptr)
	{
		return;
	}

	const int32 VirtualCount = FMath::Min(VirtualComponents.Num(), static_cast<int32>(StylyNetSync::Wire::MAX_VIRTUAL_TRANSFORMS));
	Interpolator = new Core::RemotePoseInterpolator();
	InterpolatorEstimator = Estimator;
	// Default smoothing settings equal the Unity defaults.
	Interpolator->InitializeForAvatar(Estimator, Core::NetSyncSmoothingSettings(), ManagerCore->GetTransformSendRate(), VirtualCount);
}

void UNetSyncAvatarComponent::ReceiveRemotePoseInternal(const StylyNetSync::Wire::ClientTransformData& Data, double NowSeconds)
{
	if (Interpolator == nullptr)
	{
		return;
	}
	Interpolator->AddSnapshot(Data, NowSeconds);
	ClientNo = Data.ClientNo;
	if (DeviceId.IsEmpty() && !Data.DeviceId.empty())
	{
		DeviceId = NetSyncStr::FromStd(Data.DeviceId);
	}
}

void UNetSyncAvatarComponent::ApplyRemoteOutput(const StylyNetSync::Core::RemotePoseOutput& Output, bool bLateReapply)
{
	if (!bLateReapply)
	{
		// Physical pose (smoothed, reconstructed from head + xrOriginDelta, or the real HMD pose of a floor rider),
		// exposed in UE space. Updated also while the floor-local poses are held (Unity reads LastPhysicalSample).
		if (Output.Physical.HasPose)
		{
			FQuat PhysicalRotation = FNetSyncCoordinatesInternal::FromWire(Output.Physical.Pose.Rotation);
			PhysicalRotation.Normalize();
			PhysicalTransform = FTransform(PhysicalRotation, FNetSyncCoordinatesInternal::FromWire(Output.Physical.Pose.Position));
		}

		// Human Presence of a floor rider (Unity UpdateBoundHumanPresenceFromPhysical): the marker sits at the smoothed
		// physical position (the real world position, not carried by the floor) with the physical yaw only.
		if (Output.bHumanPresenceBound)
		{
			if (ANetSyncManager* Mgr = Manager.Get())
			{
				FQuat PresenceRotation = FNetSyncCoordinatesInternal::FromWire(Output.HumanPresence.Rotation);
				PresenceRotation.Normalize();
				Mgr->SetHumanPresenceTransformImmediateInternal(ClientNo, FNetSyncCoordinatesInternal::FromWire(Output.HumanPresence.Position), PresenceRotation);
			}
		}
	}

	// A sender on a moving floor whose floor this client cannot resolve (yet): head, hands and virtuals were not
	// advanced. Hold the previous state and leave the hand visibility untouched (Unity: NetSyncTransformApplier holds
	// the poses, ApplyRemoteHandVisibility freezes the visibility). Floor-local values are never applied as world poses.
	if (Output.bFloorHeld)
	{
		return;
	}

	// Head: world pose of the last snapshot that flagged it valid.
	if (HeadComponent != nullptr && Output.Head.Valid && Output.Head.HasPose)
	{
		AvatarApplyWorldPose(HeadComponent, Output.Head.Pose);
		bHasAppliedRemotePose = true;
	}

	// Hands: shown only while the sender flags them valid (Unity ApplyRemoteHandVisibility).
	if (RightHandComponent != nullptr)
	{
		const bool bShow = AvatarHandShouldBeShown(RightHandVisibility.bSelfInitiallyVisible, Output.RightHand);
		if (bShow)
		{
			// Pose first, then visibility, so the hand never flashes at a stale position.
			AvatarApplyWorldPose(RightHandComponent, Output.RightHand.Pose);
		}
		ApplyHandVisibility(RightHandComponent, RightHandVisibility, bShow);
	}
	if (LeftHandComponent != nullptr)
	{
		const bool bShow = AvatarHandShouldBeShown(LeftHandVisibility.bSelfInitiallyVisible, Output.LeftHand);
		if (bShow)
		{
			AvatarApplyWorldPose(LeftHandComponent, Output.LeftHand.Pose);
		}
		ApplyHandVisibility(LeftHandComponent, LeftHandVisibility, bShow);
	}

	// Virtual transforms (order and count must match the sender; extra entries on either side are ignored).
	const int32 VirtualCount = FMath::Min(VirtualComponents.Num(), static_cast<int32>(Output.Virtuals.size()));
	for (int32 Index = 0; Index < VirtualCount; ++Index)
	{
		USceneComponent* Virtual = VirtualComponents[Index];
		const StylyNetSync::Core::RemoteChannelOutput& Channel = Output.Virtuals[static_cast<size_t>(Index)];
		if (Virtual != nullptr && Channel.Valid && Channel.HasPose)
		{
			AvatarApplyWorldPose(Virtual, Channel.Pose);
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Client variables
// ---------------------------------------------------------------------------------------------

void UNetSyncAvatarComponent::NotifyClientVariableChangedInternal(const FString& Name, const FString& OldValue, const FString& NewValue)
{
	OnClientVariableChanged.Broadcast(Name, OldValue, NewValue);
}

bool UNetSyncAvatarComponent::SetClientVariable(const FString& Name, const FString& Value)
{
	if (!EnsureManager())
	{
		return false;
	}
	// The local avatar's owner is this client (works before the client number is known: queued).
	return Role == EAvatarRole::Local ? Manager->SetClientVariable(Name, Value) : Manager->SetClientVariableForClient(Name, Value, ClientNo);
}

FString UNetSyncAvatarComponent::GetClientVariable(const FString& Name, const FString& DefaultValue) const
{
	const ANetSyncManager* Mgr = Manager.Get();
	if (Mgr == nullptr)
	{
		return DefaultValue;
	}
	return Role == EAvatarRole::Local ? Mgr->GetClientVariable(Name, DefaultValue) : Mgr->GetClientVariableForClient(Name, ClientNo, DefaultValue);
}

bool UNetSyncAvatarComponent::SetClientVariableForClient(const FString& Name, const FString& Value, int32 TargetClientNo)
{
	return EnsureManager() ? Manager->SetClientVariableForClient(Name, Value, TargetClientNo) : false;
}

FString UNetSyncAvatarComponent::GetClientVariableForClient(const FString& Name, int32 TargetClientNo, const FString& DefaultValue) const
{
	const ANetSyncManager* Mgr = Manager.Get();
	return Mgr != nullptr ? Mgr->GetClientVariableForClient(Name, TargetClientNo, DefaultValue) : DefaultValue;
}
