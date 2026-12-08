// NetSyncMovingFloorComponent.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync NetSyncMovingFloor.cs and Internal Scripts/NetSyncMovingFloorIdAssigner.cs
// (Apache-2.0), modified: the editor-only GlobalObjectId based id assigner is replaced by a deterministic
// runtime hash of the component path name, the Unity Transform becomes a scene component, and the
// per-frame carrying of the XR rig (LateUpdate, execution order 5000) runs in the tick of this component
// (TG_PostPhysics, see below). Original: https://github.com/styly-dev/STYLY-NetSync
// (commit f9ec825, protocol v8).
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/EngineTypes.h"

#include "NetSyncMovingFloorComponent.generated.h"

namespace StylyNetSync
{
namespace Core
{
struct MovingFloorPose;
} // namespace Core
} // namespace StylyNetSync

class ANetSyncManager;

DECLARE_DYNAMIC_MULTICAST_DELEGATE(FNetSyncMovingFloorBoardingSignature);

/**
 * Marks the owning actor (or a chosen scene component) as a moving floor for LBE platforms and vehicles
 * (Unity: NetSyncMovingFloor). Every client that loads the same level registers the floor under the same
 * non-zero id. While the local avatar is boarded (BoardLocalAvatar) it sends its poses in this floor's local
 * space and, by default, the local XR rig is carried along with the floor's motion. Remote avatars that
 * stand on the floor are projected through THIS client's copy of the floor.
 *
 * Floor id
 *   By default the id is an FNV-1a hash of the path name of this component with the PIE prefix
 *   ("UEDPIE_<n>_") removed (the UE counterpart of Unity's GlobalObjectId hash, evaluated at runtime), so
 *   every client that loads the same level computes the same id. It is stable only for actors placed in the
 *   level. For actors spawned at runtime, or to mix UE and Unity clients (or different levels) in one room,
 *   enable Manual Floor Id and enter the same non-zero id everywhere (Unity: the manual Floor ID option).
 *
 * Moving the floor
 *   Move the floor in any tick group up to and including TG_PostPhysics (the default TG_PrePhysics, physics simulation,
 *   Sequencer / timelines). This component ticks in TG_PostPhysics, after its own actor (and the actor of a floor root
 *   that belongs to another actor) and carries the local rig by the floor's motion there: the engine updates the camera
 *   (APlayerController::UpdateCameraManager) after TG_PostPhysics and before TG_PostUpdateWork, so a rig that was moved
 *   later would be drawn one frame behind the floor. The manager and the avatar components (TG_PostUpdateWork) then read
 *   the carried rig and send the pose.
 */
UCLASS(BlueprintType, ClassGroup = (NetSync), meta = (BlueprintSpawnableComponent, DisplayName = "NetSync Moving Floor"))
class STYLYNETSYNC_API UNetSyncMovingFloorComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UNetSyncMovingFloorComponent();

	// ----- Floor -----

	/** Use ManualFloorId instead of the automatic path hash. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Moving Floor")
	bool bManualFloorId = false;

	/** Non-zero id shared by every client (also with Unity clients). Only used when Manual Floor Id is enabled. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Moving Floor", meta = (EditCondition = "bManualFloorId"))
	int32 ManualFloorId = 0;

	/**
	 * The scene component that is the floor (its world transform defines the floor space, scale included).
	 * Empty: the root component of the owning actor.
	 */
	UPROPERTY(EditAnywhere, Category = "NetSync|Moving Floor", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference FloorRootReference;

	/** Effective floor id (the unsigned 32-bit id reinterpreted as int32). 0 until registered. */
	UPROPERTY(VisibleInstanceOnly, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	int32 FloorId = 0;

	// ----- Local XR rig -----

	/**
	 * Move the local XR rig with this floor while the local avatar is on it (Unity: Carry Local XR Rig While On
	 * Floor). The rig is carried by the floor's per-frame delta, so locomotion / snap turn between floor updates
	 * is kept.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Local Rig")
	bool bCarryLocalRigWhileOnFloor = true;

	/**
	 * Scene component that is carried by this floor (Unity: Local XR Rig Root). Pick a component of a level placed
	 * pawn via "Other Actor", or use SetLocalRigRoot at runtime. Empty: the ROOT COMPONENT OF THE LOCAL AVATAR'S ACTOR
	 * (the whole rig; the Unity RigTransformResolver carries the root of the XR Origin the same way).
	 *
	 * Not carried (to avoid moving twice) while the local pawn is an ACharacter whose Character Movement Component is
	 * based on a component of this floor's actor: the movement base following of the character already moves it.
	 */
	UPROPERTY(EditAnywhere, Category = "NetSync|Local Rig", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference LocalRigRootReference;

	// ----- Events -----

	/** The local avatar boarded this floor (also when boarded through the manager API). */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncMovingFloorBoardingSignature OnLocalAvatarBoarded;

	/** The local avatar left this floor (also when it was taken off by a room change, floor unregistration, ...). */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncMovingFloorBoardingSignature OnLocalAvatarLeft;

	// ----- API -----

	/**
	 * Board the local avatar: from now on it sends floor-local poses and (Carry Local Rig) the rig follows the
	 * floor. Returns false when the manager is missing, the floor could not be registered (id 0, duplicate id) or
	 * the manager refused. Unity returns false when the XR rig cannot be found; here the rig is resolved lazily
	 * (the local avatar registers on its first tick) and a warning is logged once if it is still missing.
	 */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	bool BoardLocalAvatar();

	/** Take the local avatar off this floor (no effect when it is on another floor / on none). */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	void LeaveLocalAvatar();

	/** True while the local avatar is on this floor. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	bool IsLocalAvatarOnFloor() const;

	/** Effective floor id as int32 (the unsigned id reinterpreted). 0 until registered. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	int32 GetFloorId() const { return FloorId; }

	/** Effective floor id formatted like "0x1A2B3C4D" (the Unity format; "(unassigned)" for 0). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	FString GetFloorIdHex() const;

	/** Computes the automatic id (without the manual override) of this component, as the uint32 reinterpreted to int32. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	int32 ComputeAutomaticFloorId() const;

	/** True when the floor is registered with the manager. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	bool IsFloorRegistered() const { return bFloorRegistered; }

	/** The scene component that acts as the floor (FloorRootReference, else the actor root). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	USceneComponent* GetFloorRoot() const;

	/** Set the component that is carried while the local avatar is on this floor (Unity: Local XR Rig Root). */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Local Rig")
	void SetLocalRigRoot(USceneComponent* InRigRoot);

	// ----- UActorComponent interface -----
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

	// ----- Module internal API (used by ANetSyncManager; not for Blueprint / game code) -----

	/**
	 * Carries the local rig by the floor's per-frame delta (Unity: NetSyncMovingFloor.LateUpdate /
	 * UpdateLocalXRRigRootPose) and raises the boarding events. Runs from TickComponent (TG_PostPhysics).
	 */
	void TickLocalRigCarryInternal();
	/** Raises the boarding events only (the manager calls it at the end of its tick: boarding changes made through the manager API or by a room change). */
	void PollBoardingStateInternal();
	/** The manager is shutting down: drop every pointer into it. */
	void OnManagerShutdownInternal();

private:
	uint32 ResolveFloorId() const;
	bool TryRegister(bool bLogWarning);
	USceneComponent* EnsureLocalRigRoot();
	void SyncBoardedState(bool bOnFloor);
	void ResetCarryState();
	bool GetCurrentFloorTransform(FTransform& OutTransform) const;
	/** True when the character movement base following already moves the rig (the local pawn is an ACharacter standing on this floor). */
	bool IsRigCarriedByCharacterMovement(const USceneComponent* Rig) const;

	TWeakObjectPtr<ANetSyncManager> Manager;

	/** Explicit rig root (SetLocalRigRoot / LocalRigRootReference), resolved lazily. */
	TWeakObjectPtr<USceneComponent> LocalRigRoot;
	/** The scene component that was registered (the owner token of the registration). */
	TWeakObjectPtr<USceneComponent> RegisteredFloorRoot;

	/**
	 * Previous floor pose tracked so the rig is carried by the per-frame delta and not snapped to a cached
	 * absolute pose (Unity: _previousFloorPosition / _previousFloorRotation / _hasPreviousFloorPose). Kept as a UE
	 * transform (double precision, cm): the rig is carried in UE space directly, without a round trip through the
	 * float Unity space of the wire, which would make the rig jitter far from the world origin.
	 */
	FTransform PreviousFloorTransform = FTransform::Identity;
	bool bHasPreviousFloorPose = false;

	/** Actor of the registered floor root when it is not the owner of this component: this component ticks after it. */
	TWeakObjectPtr<AActor> FloorRootActorPrerequisite;

	double NextRegisterAttemptTime = 0.0;
	uint32 RegisteredFloorId = 0;
	/** Registered with the manager (named bFloorRegistered: UActorComponent has its own bRegistered). */
	bool bFloorRegistered = false;
	bool bWasOnFloor = false;
	bool bWarnedNoManager = false;
	bool bWarnedNoRig = false;
};
