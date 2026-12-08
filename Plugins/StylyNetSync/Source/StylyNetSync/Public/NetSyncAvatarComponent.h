// NetSyncAvatarComponent.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync NetSyncAvatar.cs and the Transform bindings of
// Internal Scripts/NetSyncTransformApplier.cs (Apache-2.0), modified: Unity Transforms become
// scene components, the Unity XR Origin becomes a "tracking origin" scene component, UnityEvents
// become dynamic multicast delegates, and the interpolation is done by the engine independent
// RemotePoseInterpolator. Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825).
//
// Hand pose normalizer (HandPoseNormalizer.cs), the hand tracking lost / restored events and the Moving
// Floor handling of NetSyncAvatar.cs (floor-local send, floor projected remote poses, MovingFloorLateApplier)
// are ported.
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/EngineTypes.h"
#include "InputCoreTypes.h" // EControllerHand

#include "NetSyncAvatarComponent.generated.h"

namespace StylyNetSync
{
namespace Core
{
class NetSyncClientCore;
class NetSyncTimeEstimator;
class RemotePoseInterpolator;
struct RemotePoseOutput;
struct LocalPoseSource;
} // namespace Core
namespace Wire
{
struct ClientTransformData;
} // namespace Wire
} // namespace StylyNetSync

class ANetSyncManager;
class APlayerCameraManager;
class FNetSyncHandPoseNormalizer;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FNetSyncAvatarRemoteInitializedSignature, int32, ClientNo, const FString&, DeviceId);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FNetSyncAvatarClientVariableChangedSignature, const FString&, Name, const FString&, OldValue, const FString&, NewValue);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FNetSyncAvatarHandTrackingSignature, EControllerHand, Hand);

/**
 * Synchronizes one avatar (Unity: NetSyncAvatar).
 *
 * Local avatar: add it to your own VR pawn (or any actor that represents the local player). It reads
 * Head / hands / virtual transforms every frame, converts them to the wire space (Unity space) and
 * sends them through the NetSync manager.
 *
 * Remote avatar: the same component sits on the actor class that ANetSyncManager spawns for every
 * remote client (RemoteAvatarClass). It applies the interpolated remote pose to its Head / hands /
 * virtual transforms in WORLD space.
 *
 * Unity -> UE correspondence of the body parts
 *   _head              -> Head (default: the owner's UCameraComponent, else the player camera viewpoint)
 *   _rightHand/_leftHand -> Right Hand / Left Hand (motion controller or any scene component)
 *   _virtualTransforms -> Virtual Transforms (order and count must match across peers)
 *   XR Origin          -> Tracking Origin (default: the parent of Head). The initial world pose of the
 *                         tracking origin is captured once, like Unity's _physicalOffset*.
 */
UCLASS(BlueprintType, ClassGroup = (NetSync), meta = (BlueprintSpawnableComponent, DisplayName = "NetSync Avatar"))
class STYLYNETSYNC_API UNetSyncAvatarComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UNetSyncAvatarComponent();

	// ----- Body parts (set one of: these references, or SetBodyParts at runtime) -----

	/** Head (typically the VR camera). Synced as an absolute pose. Empty: the owner's camera component, then the player camera. */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Parts", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference HeadReference;

	/** Right hand (motion controller or tracked hand root). Synced relative to the head. */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Parts", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference RightHandReference;

	/** Left hand. Synced relative to the head. */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Parts", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference LeftHandReference;

	/** Additional transforms synchronized in world space (e.g. held objects). Order must match across peers. */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Parts", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	TArray<FComponentReference> VirtualTransformReferences;

	/** Unity XR Origin equivalent: the component that is moved by locomotion. Empty: the parent of Head. */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Parts", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference TrackingOriginReference;

	/**
	 * Local avatar only. When no head mounted display is active (e.g. desktop PIE) send the hands at a
	 * fixed offset from the head instead of the hand components (Unity: editor no-XR hand fallback).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Body Parts")
	bool bUseDesktopHandFallback = true;

	// ----- Hand tracking (Unity: HandPoseNormalizer) -----

	/**
	 * Local avatar only. While an OpenXR hand tracker reports a hand as tracked, the wrist joint pose (identical
	 * across platforms) is synchronized as the hand pose instead of the hand component pose, and the hand tracking
	 * lost / restored events are raised. Without a hand tracker (controllers only) nothing changes. Unity: the
	 * HandPoseNormalizer that is added to both hands of the local avatar.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Hand Tracking")
	bool bEnableHandPoseNormalizer = true;

	/**
	 * Local avatar only. Also move the hand components to the normalized pose (wrist pose while tracked, the pose
	 * held relative to the head while the hand is lost), like the Unity HandPoseNormalizer moves the hand
	 * Transform. Turn off to leave the hand components untouched (only the synchronized pose is normalized).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Hand Tracking", meta = (EditCondition = "bEnableHandPoseNormalizer"))
	bool bApplyNormalizedPoseToHandComponents = true;

	// ----- Runtime info -----

	/** Device id of the owner of this avatar. */
	UPROPERTY(VisibleInstanceOnly, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	FString DeviceId;

	/** Client number of the owner of this avatar. 0 until known. */
	UPROPERTY(VisibleInstanceOnly, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	int32 ClientNo = 0;

	/**
	 * Physical (real-world, relative to the tracking origin) pose of the avatar, in Unreal space.
	 * Updated every frame. Unity: PhysicalPosition / PhysicalRotation.
	 */
	UPROPERTY(VisibleInstanceOnly, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	FTransform PhysicalTransform;

	// ----- Events -----

	/** Fired when a client variable of this avatar's owner changes. Parameters: name, old value, new value. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncAvatarClientVariableChangedSignature OnClientVariableChanged;

	/**
	 * Remote avatars: fired once when ClientNo / DeviceId are known. This happens in BeginPlay of the
	 * component (the manager hands the identity over before spawning the actor), so a Blueprint that binds
	 * after BeginPlay should also check IsRemoteInitialized().
	 */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncAvatarRemoteInitializedSignature OnRemoteInitialized;

	/**
	 * Local avatar only. Fired when hand tracking is really lost (not when switching to a controller). The hand is
	 * flagged invalid in the sent pose, so remote clients hide it. Unity: OnHandTrackingLost.
	 */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncAvatarHandTrackingSignature OnHandTrackingLost;

	/** Local avatar only. Fired when a hand is tracked (first acquisition included) after it was lost or unknown. Unity: OnHandTrackingRestored. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncAvatarHandTrackingSignature OnHandTrackingRestored;

	// ----- API -----

	/**
	 * Specify the body parts from code / Blueprint (overrides the references). Null entries are allowed.
	 * Call before BeginPlay of a local avatar, or right after spawning a remote avatar actor.
	 */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Avatar")
	void SetBodyParts(USceneComponent* InHead, USceneComponent* InRightHand, USceneComponent* InLeftHand,
		const TArray<USceneComponent*>& InVirtualTransforms, USceneComponent* InTrackingOrigin);

	/** Remote avatars: true once at least one pose has been received (before that the parts sit at their spawn position). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	bool HasRemotePose() const;

	/** Remote avatars: true once at least one pose has actually been applied to the body parts (not while the sender stands on a moving floor that this client cannot resolve). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	bool HasAppliedRemotePose() const { return bHasAppliedRemotePose; }

	/** Remote avatars: true once ClientNo / DeviceId are set (see OnRemoteInitialized). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	bool IsRemoteInitialized() const { return bRemoteInitialized; }

	/** True for the avatar of this client, false for avatars of remote clients. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	bool IsLocalAvatar() const;

	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	int32 GetClientNo() const { return ClientNo; }

	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	FString GetDeviceId() const { return DeviceId; }

	/**
	 * Marks a hand as tracked / lost (Unity: SetHandPoseValidity, driven by the hand pose normalizer).
	 * A lost hand is flagged invalid in the sent pose, so remote clients hide it.
	 */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Avatar")
	void SetHandPoseValid(bool bRightHand, bool bValid);

	/**
	 * The scene component that plays the role of the Unity XR Origin: Tracking Origin Reference, else the parent of
	 * Head. Null when neither exists. A moving floor carries it while the local avatar is on the floor.
	 */
	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	USceneComponent* GetEffectiveTrackingOrigin() const;

	/** The resolved head component (null when the head comes from the player camera viewpoint). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	USceneComponent* GetHeadComponent() const { return HeadComponent; }

	/** World pose of the head (the head component, else the player camera viewpoint). Returns false when there is none. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Avatar")
	bool GetHeadWorldPose(FTransform& OutHead) const;

	/** Set a client variable of this avatar's owner. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	bool SetClientVariable(const FString& Name, const FString& Value);

	/** Get a client variable of this avatar's owner. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Variables")
	FString GetClientVariable(const FString& Name, const FString& DefaultValue) const;

	/** Set a client variable of a specific client. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	bool SetClientVariableForClient(const FString& Name, const FString& Value, int32 TargetClientNo);

	/** Get a client variable of a specific client. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Variables")
	FString GetClientVariableForClient(const FString& Name, int32 TargetClientNo, const FString& DefaultValue) const;

	// ----- UActorComponent interface -----
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void BeginDestroy() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

	// ----- Module internal API (used by ANetSyncManager; not for Blueprint / game code) -----

	/** Called by the manager right after it spawned the remote avatar actor. */
	void InitializeRemoteInternal(ANetSyncManager* InManager, int32 InClientNo, const FString& InDeviceId);
	void ReceiveRemotePoseInternal(const StylyNetSync::Wire::ClientTransformData& Data, double NowSeconds);
	void NotifyClientVariableChangedInternal(const FString& Name, const FString& OldValue, const FString& NewValue);
	/**
	 * Moving floor, remote avatars (Unity: MovingFloorLateApplier -> ReapplyLatestMovingFloorPose). Projects the latest
	 * floor-local samples through the floor pose again, for floors that moved after this avatar ticked. Called by the
	 * manager after all actors ticked.
	 */
	void ReapplyMovingFloorInternal();
	/** The manager is shutting down: drop every pointer into it. */
	void OnManagerShutdownInternal();

private:
	enum class EAvatarRole : uint8
	{
		Unassigned, // Decided on the first tick: local unless the owner was spawned by the manager.
		Local,
		Remote,
		Inactive // Another local avatar already exists / owner is a remote pawn.
	};

	void ResolveBodyParts();
	void CacheInitialHandVisibility();
	void ReleaseInterpolator();
	void CreateInterpolator();
	void ApplyRemoteInitialization(ANetSyncManager* InManager, int32 InClientNo, const FString& InDeviceId);
	bool EnsureManager();
	void TryAssignLocalRole();
	void TickLocal(StylyNetSync::Core::NetSyncClientCore* Core, double NowSeconds);
	void TickRemote(float DeltaTime, double NowSeconds);
	/** Reads the local avatar into world space poses (Unity space); also refreshes PhysicalTransform. */
	bool BuildLocalPoseSource(StylyNetSync::Core::LocalPoseSource& OutSource);
	bool GetHeadWorldTransform(FTransform& OutHead) const;
	bool GetOriginWorldTransform(FTransform& OutOrigin) const;
	bool ResolveLocalHandPose(bool bRightHand, const FTransform& HeadWorld, bool bHasOrigin, const FTransform& OriginWorld, FTransform& OutWorld);
	/** Runs the hand pose normalizers of both hands for this frame (local avatar, hand tracker based). */
	void UpdateHandNormalizers(bool bHasHead, const FTransform& HeadWorld);
	void ReleaseHandNormalizers();
	/** Unity NotifyHandTrackingStateChanged: updates the validity flag and raises the lost / restored event. */
	void NotifyHandTrackingStateChanged(bool bRightHand, bool bTracking);
	APlayerCameraManager* FindCameraManager() const;
	/** bLateReapply: only the floor projected body poses are written (physical pose and Human Presence are left alone). */
	void ApplyRemoteOutput(const StylyNetSync::Core::RemotePoseOutput& Output, bool bLateReapply);

	/** Resolved body parts. */
	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> HeadComponent;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> RightHandComponent;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> LeftHandComponent;

	UPROPERTY(Transient)
	TArray<TObjectPtr<USceneComponent>> VirtualComponents;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> TrackingOriginComponent;

	TWeakObjectPtr<ANetSyncManager> Manager;

	/** Interpolation state of a remote avatar (null for local avatars). Private type, hence a raw pointer. */
	StylyNetSync::Core::RemotePoseInterpolator* Interpolator = nullptr;
	StylyNetSync::Core::NetSyncTimeEstimator* InterpolatorEstimator = nullptr;

	EAvatarRole Role = EAvatarRole::Unassigned;

	// Local avatar state (Unity: _physicalOffset*, hand caches).
	FTransform InitialOriginWorld = FTransform::Identity;
	FTransform RightHandRelativeToHead = FTransform::Identity;
	FTransform LeftHandRelativeToHead = FTransform::Identity;
	bool bOriginCaptured = false;
	bool bHandOffsetsCaptured = false;
	bool bRightHandPoseValid = true;
	bool bLeftHandPoseValid = true;

	/** Hand pose normalizers (private type, hence raw pointers like the interpolator). Created on first use. */
	FNetSyncHandPoseNormalizer* RightHandNormalizer = nullptr;
	FNetSyncHandPoseNormalizer* LeftHandNormalizer = nullptr;
	/** Normalized world pose of each hand for the current frame (valid when the matching flag is set). */
	FTransform RightNormalizedHandWorld = FTransform::Identity;
	FTransform LeftNormalizedHandWorld = FTransform::Identity;
	bool bRightNormalizedHandValid = false;
	bool bLeftNormalizedHandValid = false;

	/**
	 * Visibility bookkeeping of one remote hand. SetVisibility(b, true) would overwrite the visibility of
	 * every child, so the initial state of the hand and of each descendant is recorded and restored.
	 */
	struct FHandVisibilityState
	{
		bool bCaptured = false;
		bool bSelfInitiallyVisible = true;
		bool bShown = true; // current state as applied by this component
		TArray<TPair<TWeakObjectPtr<USceneComponent>, bool>> Children;
	};
	static void CaptureHandVisibility(USceneComponent* Hand, FHandVisibilityState& State);
	static void ApplyHandVisibility(USceneComponent* Hand, FHandVisibilityState& State, bool bShouldBeShown);

	// Remote avatar state.
	FHandVisibilityState RightHandVisibility;
	FHandVisibilityState LeftHandVisibility;
	bool bRemoteInitialized = false;
	bool bHasAppliedRemotePose = false;

	bool bBodyPartsSetExplicitly = false;
	bool bRegisteredWithManager = false;
	/** The tick order prerequisite on the manager was added (see EnsureManager). */
	bool bManagerPrerequisiteAdded = false;
	bool bWarnedNoHead = false;
};
