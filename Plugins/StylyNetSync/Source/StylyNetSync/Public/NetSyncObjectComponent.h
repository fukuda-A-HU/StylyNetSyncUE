// NetSyncObjectComponent.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync NetSyncObject.cs, Internal Scripts/ObjectSyncManager.cs and
// Internal Scripts/NetSyncObjectIdAssigner.cs (Apache-2.0), modified: the editor-only
// GlobalObjectId based id assigner is replaced by a deterministic runtime hash of the component
// path name, UnityEvents become dynamic multicast delegates. Original:
// https://github.com/styly-dev/STYLY-NetSync (commit f9ec825).
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"

#include "NetSyncObjectComponent.generated.h"

namespace StylyNetSync
{
namespace Core
{
class NetSyncClientCore;
class NetSyncTimeEstimator;
class RemotePoseInterpolator;
struct ObjectStateUpdate;
} // namespace Core
} // namespace StylyNetSync

class ANetSyncManager;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FNetSyncOwnershipChangedSignature, int32, NewOwnerClientNo, int32, PreviousOwnerClientNo);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FNetSyncOwnershipRejectedSignature, int32, CurrentOwnerClientNo, int32, ReasonCode);

/**
 * Synchronizes the root transform (world position and rotation) of the owning actor across clients
 * (Unity: NetSyncObject). One client owns an object at a time: the owner sends the pose, everybody
 * else interpolates the received pose. An unowned object is driven by local physics / gameplay.
 *
 * ObjectId
 *   By default the id is an FNV-1a hash of the path name of this component with the PIE prefix
 *   ("UEDPIE_<n>_") removed, so every client that loads the same level computes the same id (this is
 *   the UE counterpart of Unity's GlobalObjectId hash, but evaluated at runtime). It is stable only for
 *   actors placed in the level. For actors spawned at runtime, or to mix UE and Unity clients in one
 *   room, enable Manual Object Id and enter the same non-zero id on every client (Unity: the manual
 *   ObjectID option of NetSyncObject).
 */
UCLASS(BlueprintType, ClassGroup = (NetSync), meta = (BlueprintSpawnableComponent, DisplayName = "NetSync Object"))
class STYLYNETSYNC_API UNetSyncObjectComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UNetSyncObjectComponent();

	/** Use ManualObjectId instead of the automatic path hash. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Object")
	bool bManualObjectId = false;

	/** Non-zero id shared by every client (also with Unity clients). Only used when Manual Object Id is enabled. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Object", meta = (EditCondition = "bManualObjectId"))
	int32 ManualObjectId = 0;

	/** Effective object id (the unsigned 32-bit id reinterpreted as int32). 0 until registered. */
	UPROPERTY(VisibleInstanceOnly, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	int32 ObjectId = 0;

	/** Client number of the current owner. 0 = unowned. */
	UPROPERTY(VisibleInstanceOnly, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	int32 OwnerClientNo = 0;

	/** Fired when the owner changes. Parameters: new owner client number, previous owner client number (0 = nobody). */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncOwnershipChangedSignature OnOwnershipChanged;

	/**
	 * Reason codes below 100 come from the server (1 = release by a non-owner). The plugin itself uses
	 * LocalReasonNoManager and LocalReasonQueueFull when a request could not even be queued.
	 */
	static constexpr int32 LocalReasonNoManager = 100;
	static constexpr int32 LocalReasonQueueFull = 101;

	/** Fired when the server rejected an ownership request. Parameters: current owner client number, reason code (see LocalReason*). */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncOwnershipRejectedSignature OnOwnershipRejected;

	/** Ask the server to make this client the owner of the object. The result arrives via OnOwnershipChanged / OnOwnershipRejected. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Object")
	void RequestOwnership();

	/** Give up ownership. Rejected by the server when this client is not the owner. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Object")
	void ReleaseOwnership();

	/** True when this client owns the object. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Object")
	bool IsOwnedByMe() const;

	/** Client number of the current owner (0 = unowned). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Object")
	int32 GetOwnerClientNo() const;

	/** Effective object id as int32 (the unsigned id reinterpreted). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Object")
	int32 GetObjectId() const { return ObjectId; }

	/** Effective object id formatted like "0x1A2B3C4D" (matches the Unity inspector / log format). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Object")
	FString GetObjectIdHex() const;

	/** Computes the automatic id (without the manual override) of this component, as the uint32 reinterpreted to int32. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Object")
	int32 ComputeAutomaticObjectId() const;

	// ----- UActorComponent interface -----
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void BeginDestroy() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

	// ----- Module internal API (used by ANetSyncManager; not for Blueprint / game code) -----
	void ReceiveObjectStateInternal(const StylyNetSync::Core::ObjectStateUpdate& Update, double NowSeconds);
	void HandleOwnershipChangedInternal(int32 NewOwnerClientNo, int32 PreviousOwnerClientNo);
	void HandleOwnershipRejectedInternal(int32 CurrentOwnerClientNo, int32 InReasonCode);
	void OnManagerShutdownInternal();
	/** Room switch / session loss: forget interpolation history and the last snapshot. */
	void ResetSyncStateInternal();

private:
	uint32 ResolveObjectId() const;
	bool EnsureRegistered();
	void EnsureInterpolator(StylyNetSync::Core::NetSyncClientCore* Core);
	void ReleaseInterpolator();

	TWeakObjectPtr<ANetSyncManager> Manager;

	/** Interpolation state used while another client owns the object. Private type, hence a raw pointer. */
	StylyNetSync::Core::RemotePoseInterpolator* Interpolator = nullptr;
	StylyNetSync::Core::NetSyncTimeEstimator* InterpolatorEstimator = nullptr;

	void HandleOwnerTransition(int32 NewOwner, int32 PreviousOwner);
	void SubmitOwnershipRequest(uint8 OperationType);
	void WarnIfUnstableAutomaticId();

	uint32 RegisteredObjectId = 0;
	/** Registered with the manager (named bObjectRegistered: UActorComponent has its own bRegistered). */
	bool bObjectRegistered = false;
	bool bWarnedUnstableId = false;
	bool bRegistrationFailedLogged = false;
	double NextRegisterAttemptTime = 0.0;

	/** Owner seen by this component (updated by ownership events). */
	int32 TrackedOwner = 0;
	/** Latest snapshot of another client, kept so that it can be applied once when the object is released. */
	bool bHasLastSnapshot = false;
	FVector LastSnapshotLocation = FVector::ZeroVector;
	FQuat LastSnapshotRotation = FQuat::Identity;
	bool bApplyLatestSnapshotOnce = false;
};
