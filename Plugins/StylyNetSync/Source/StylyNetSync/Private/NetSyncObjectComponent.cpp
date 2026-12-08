// NetSyncObjectComponent.cpp
// Part of the STYLY-NetSync Unreal Engine port.
// Ported from STYLY-NetSync NetSyncObject.cs, ObjectSyncManager.cs and NetSyncObjectIdAssigner.cs
// (Apache-2.0), modified for Unreal Engine (see the header).
#include "NetSyncObjectComponent.h"

#include "NetSyncManager.h"
#include "StylyNetSyncLog.h"

#include "Core/NetSyncClientCore.h"
#include "Core/NetSyncSmoothing.h"
#include "Core/NetSyncWire.h"
#include "UE/NetSyncCoordinatesInternal.h"

#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"

namespace
{
	/**
	 * Removes EVERY PIE world prefix "UEDPIE_<n>_" so that every PIE instance (and a packaged game) hashes the same path.
	 * (The prefix can appear more than once, e.g. in the package name and again in a sub-level name.)
	 */
	FString ObjectComponentStripPiePrefix(const FString& InPath)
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

	/**
	 * Heuristic: actors streamed in by World Partition or placed in a Level Instance live in generated cell
	 * levels / instanced levels whose path can differ between PIE and a packaged game.
	 */
	bool ObjectComponentPathLooksPartitioned(const FString& Path)
	{
		return Path.Contains(TEXT("_Generated_")) || Path.Contains(TEXT("_MainGrid")) || Path.Contains(TEXT("WorldPartition")) || Path.Contains(TEXT("LevelInstance"));
	}

	constexpr double ObjectComponentRegisterRetrySeconds = 5.0;

	/** FNV-1a 32 bit over UTF-16 code units, low byte then high byte (same scheme as NetSyncObjectIdAssigner.cs). 0 is reserved. */
	uint32 ObjectComponentHashToNonZero(const FString& Text)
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

UNetSyncObjectComponent::UNetSyncObjectComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	// Owned objects keep sending (heartbeat) while the game is paused.
	PrimaryComponentTick.bTickEvenWhenPaused = true;
	// After physics / gameplay moved the actor this frame (see ANetSyncManager).
	PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
}

// ---------------------------------------------------------------------------------------------
// Object id
// ---------------------------------------------------------------------------------------------

int32 UNetSyncObjectComponent::ComputeAutomaticObjectId() const
{
	const FString Path = ObjectComponentStripPiePrefix(GetPathName());
	return static_cast<int32>(ObjectComponentHashToNonZero(Path));
}

uint32 UNetSyncObjectComponent::ResolveObjectId() const
{
	if (bManualObjectId)
	{
		if (ManualObjectId != 0)
		{
			return static_cast<uint32>(ManualObjectId);
		}
		UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncObject on '%s' has Manual Object Id enabled but the id is 0; falling back to the automatic id until a non-zero id is entered"), *GetNameSafe(GetOwner()));
	}
	return static_cast<uint32>(ComputeAutomaticObjectId());
}

FString UNetSyncObjectComponent::GetObjectIdHex() const
{
	return FString::Printf(TEXT("0x%08X"), static_cast<uint32>(ObjectId));
}

// ---------------------------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------------------------

void UNetSyncObjectComponent::BeginPlay()
{
	Super::BeginPlay();

	if (!bManualObjectId && GetOwner() != nullptr && !bWarnedUnstableId)
	{
		if (!GetOwner()->IsNameStableForNetworking())
		{
			// Names of runtime spawned actors differ between clients, so the automatic id would not match.
			bWarnedUnstableId = true;
			UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncObject on '%s' belongs to an actor without a stable name (spawned at runtime?). Enable Manual Object Id and use the same id on every client"), *GetNameSafe(GetOwner()));
		}
		else if (ObjectComponentPathLooksPartitioned(GetPathName()))
		{
			bWarnedUnstableId = true;
			UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncObject on '%s' seems to be in a World Partition cell or a Level Instance: the automatic object id can differ between PIE and a packaged game. Manual Object Id is recommended"), *GetNameSafe(GetOwner()));
		}
	}

	Manager = ANetSyncManager::GetNetSyncManager(this);
	EnsureRegistered();
}

void UNetSyncObjectComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (ANetSyncManager* Mgr = Manager.Get())
	{
		if (bObjectRegistered)
		{
			Mgr->UnregisterObjectInternal(this, RegisteredObjectId);
		}
	}
	bObjectRegistered = false;
	RegisteredObjectId = 0;
	Manager.Reset();
	ReleaseInterpolator();
	ResetSyncStateInternal();

	Super::EndPlay(EndPlayReason);
}

void UNetSyncObjectComponent::BeginDestroy()
{
	ReleaseInterpolator();
	Super::BeginDestroy();
}

void UNetSyncObjectComponent::ReleaseInterpolator()
{
	delete Interpolator;
	Interpolator = nullptr;
	InterpolatorEstimator = nullptr;
}

void UNetSyncObjectComponent::OnManagerShutdownInternal()
{
	ReleaseInterpolator();
	ResetSyncStateInternal();
	Manager.Reset();
	bObjectRegistered = false;
	RegisteredObjectId = 0;
}

void UNetSyncObjectComponent::ResetSyncStateInternal()
{
	// Room switch / session loss: the server's pose times belong to another stream and the owners are forgotten.
	if (Interpolator != nullptr)
	{
		Interpolator->Clear();
		Interpolator->ResetObjectStream();
	}
	bHasLastSnapshot = false;
	bApplyLatestSnapshotOnce = false;
	TrackedOwner = 0;
	OwnerClientNo = 0;
}

bool UNetSyncObjectComponent::EnsureRegistered()
{
	if (bObjectRegistered)
	{
		if (Manager.IsValid())
		{
			return true;
		}
		// The manager is gone (destroyed / world teardown): register again with a future manager.
		bObjectRegistered = false;
		RegisteredObjectId = 0;
		ReleaseInterpolator();
		ResetSyncStateInternal();
	}

	const double Now = FPlatformTime::Seconds();
	if (Now < NextRegisterAttemptTime)
	{
		return false;
	}
	if (!Manager.IsValid())
	{
		Manager = ANetSyncManager::GetNetSyncManager(this);
	}
	ANetSyncManager* Mgr = Manager.Get();
	if (Mgr == nullptr)
	{
		return false;
	}

	const uint32 Id = ResolveObjectId();
	if (!Mgr->RegisterObjectInternal(this, Id))
	{
		// Retry later (the colliding component may go away); log only once.
		NextRegisterAttemptTime = Now + ObjectComponentRegisterRetrySeconds;
		if (!bRegistrationFailedLogged)
		{
			bRegistrationFailedLogged = true;
			UE_LOG(LogStylyNetSync, Warning, TEXT("NetSyncObject on '%s' could not register object id 0x%08X; it does not participate in sync (retrying every %.0f s)"), *GetNameSafe(GetOwner()), Id, ObjectComponentRegisterRetrySeconds);
		}
		return false;
	}

	bObjectRegistered = true;
	RegisteredObjectId = Id;
	ObjectId = static_cast<int32>(Id);
	return true;
}

void UNetSyncObjectComponent::EnsureInterpolator(StylyNetSync::Core::NetSyncClientCore* Core)
{
	ANetSyncManager* Mgr = Manager.Get();
	StylyNetSync::Core::NetSyncTimeEstimator* Estimator = Mgr != nullptr ? Mgr->GetTimeEstimatorInternal() : nullptr;
	if (Estimator == nullptr)
	{
		ReleaseInterpolator();
		return;
	}
	if (Interpolator != nullptr && InterpolatorEstimator == Estimator)
	{
		return;
	}
	ReleaseInterpolator();
	Interpolator = new StylyNetSync::Core::RemotePoseInterpolator();
	InterpolatorEstimator = Estimator;
	// Default smoothing settings equal the Unity defaults (single objects use the Physical channel settings).
	Interpolator->InitializeForSingle(Estimator, StylyNetSync::Core::NetSyncSmoothingSettings(), Core->GetTransformSendRate());
}

// ---------------------------------------------------------------------------------------------
// Ownership API
// ---------------------------------------------------------------------------------------------

void UNetSyncObjectComponent::SubmitOwnershipRequest(uint8 OperationType)
{
	ANetSyncManager* Mgr = EnsureRegistered() ? Manager.Get() : nullptr;
	if (Mgr != nullptr && Mgr->QueueOwnershipRequestInternal(RegisteredObjectId, OperationType))
	{
		return; // sent now, or kept until the connection is Ready
	}

	// Could not even be queued: do not drop it silently.
	const int32 Reason = Mgr == nullptr ? LocalReasonNoManager : LocalReasonQueueFull;
	UE_LOG(LogStylyNetSync, Warning, TEXT("Ownership %s request of '%s' could not be sent (%s)"), OperationType == 2 ? TEXT("acquire") : TEXT("release"),
		*GetNameSafe(GetOwner()), Mgr == nullptr ? TEXT("no active NetSync manager / object not registered") : TEXT("too many requests are waiting for the connection"));
	OnOwnershipRejected.Broadcast(OwnerClientNo, Reason);
}

void UNetSyncObjectComponent::RequestOwnership()
{
	SubmitOwnershipRequest(2);
}

void UNetSyncObjectComponent::ReleaseOwnership()
{
	SubmitOwnershipRequest(1);
}

bool UNetSyncObjectComponent::IsOwnedByMe() const
{
	const ANetSyncManager* Mgr = Manager.Get();
	const StylyNetSync::Core::NetSyncClientCore* Core = Mgr != nullptr ? Mgr->GetCoreInternal() : nullptr;
	return bObjectRegistered && Core != nullptr && Core->IsObjectOwnedByMe(RegisteredObjectId);
}

int32 UNetSyncObjectComponent::GetOwnerClientNo() const
{
	const ANetSyncManager* Mgr = Manager.Get();
	const StylyNetSync::Core::NetSyncClientCore* Core = Mgr != nullptr ? Mgr->GetCoreInternal() : nullptr;
	return (bObjectRegistered && Core != nullptr) ? Core->GetObjectOwner(RegisteredObjectId) : 0;
}

void UNetSyncObjectComponent::HandleOwnerTransition(int32 NewOwner, int32 PreviousOwner)
{
	TrackedOwner = NewOwner;

	const ANetSyncManager* Mgr = Manager.Get();
	const StylyNetSync::Core::NetSyncClientCore* Core = Mgr != nullptr ? Mgr->GetCoreInternal() : nullptr;
	const int32 MyClientNo = Core != nullptr ? Core->GetClientNo() : 0;

	// Poses are ordered by the server's PoseTime (AddObjectSnapshot), not by the per owner PoseSeq, so a change between
	// two remote owners keeps the buffer: the new owner's poses continue the old ones (the server re-broadcasts the
	// previous owner's last pose first; it is dropped as a duplicate). The buffer is only cleared when my role changes
	// (I become the owner / stop being the owner) or when the stream is interrupted (release, or taking over a
	// released object), because then the buffered poses are not a continuation of the new owner's.
	const bool bWasMine = MyClientNo != 0 && PreviousOwner == MyClientNo;
	const bool bIsMine = MyClientNo != 0 && NewOwner == MyClientNo;
	const bool bStreamInterrupted = NewOwner == 0 || PreviousOwner == 0;
	if (Interpolator != nullptr && (bWasMine != bIsMine || bStreamInterrupted))
	{
		Interpolator->Clear();
	}

	const bool bReleasedByRemote = NewOwner == 0 && PreviousOwner != 0 && PreviousOwner != MyClientNo;
	if (bReleasedByRemote)
	{
		// Release: apply the latest snapshot once (the released pose), then stop driving the actor.
		bApplyLatestSnapshotOnce = true;
	}
	else
	{
		bHasLastSnapshot = false;
		bApplyLatestSnapshotOnce = false;
	}
}

void UNetSyncObjectComponent::HandleOwnershipChangedInternal(int32 NewOwnerClientNo, int32 PreviousOwnerClientNo)
{
	HandleOwnerTransition(NewOwnerClientNo, PreviousOwnerClientNo);
	OwnerClientNo = NewOwnerClientNo;
	OnOwnershipChanged.Broadcast(NewOwnerClientNo, PreviousOwnerClientNo);
}

void UNetSyncObjectComponent::HandleOwnershipRejectedInternal(int32 CurrentOwnerClientNo, int32 InReasonCode)
{
	OnOwnershipRejected.Broadcast(CurrentOwnerClientNo, InReasonCode);
}

// ---------------------------------------------------------------------------------------------
// Sync
// ---------------------------------------------------------------------------------------------

void UNetSyncObjectComponent::ReceiveObjectStateInternal(const StylyNetSync::Core::ObjectStateUpdate& Update, double NowSeconds)
{
	ANetSyncManager* Mgr = Manager.Get();
	StylyNetSync::Core::NetSyncClientCore* Core = Mgr != nullptr ? Mgr->GetCoreInternal() : nullptr;
	if (Core == nullptr)
	{
		return;
	}
	const StylyNetSync::Wire::ObjectStateData& State = Update.State;

	// Keep the newest pose so that it can be applied once when the owner releases the object.
	bHasLastSnapshot = true;
	LastSnapshotLocation = FNetSyncCoordinatesInternal::FromWire(State.Position);
	LastSnapshotRotation = FNetSyncCoordinatesInternal::FromWire(State.Rotation);
	LastSnapshotRotation.Normalize();

	EnsureInterpolator(Core);
	if (Interpolator == nullptr)
	{
		return;
	}
	Interpolator->AddObjectSnapshot(State.OwnerClientNo, State.PoseTime, State.Position, State.Rotation, Update.BroadcastTime, NowSeconds);
}

void UNetSyncObjectComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	if (!EnsureRegistered())
	{
		return;
	}
	ANetSyncManager* Mgr = Manager.Get();
	StylyNetSync::Core::NetSyncClientCore* Core = Mgr != nullptr ? Mgr->GetCoreInternal() : nullptr;
	AActor* Owner = GetOwner();
	if (Core == nullptr || Owner == nullptr)
	{
		return;
	}

	const double Now = FPlatformTime::Seconds();
	const int32 CurrentOwner = Core->GetObjectOwner(RegisteredObjectId);
	if (CurrentOwner != TrackedOwner)
	{
		// Normally handled by the ownership event; this is the safety net.
		HandleOwnerTransition(CurrentOwner, TrackedOwner);
	}
	OwnerClientNo = CurrentOwner;

	if (Core->IsObjectOwnedByMe(RegisteredObjectId))
	{
		// Owner: send the actor's root pose (the core applies the send policy: SendRate cap, only on change, 1 Hz heartbeat).
		FQuat Rotation = Owner->GetActorQuat();
		Rotation.Normalize();
		Core->UpdateOwnedObjectPose(RegisteredObjectId, FNetSyncCoordinatesInternal::ToWire(Owner->GetActorLocation()),
			FNetSyncCoordinatesInternal::ToWire(Rotation), Now);
		return;
	}

	// Unowned objects are driven by local physics / gameplay, not by stale snapshots of a previous owner
	// (Unity ObjectSyncManager.TickTransformAppliers skips OwnerClientNo == 0). The one exception is the
	// moment of the release: the latest snapshot is applied once.
	if (CurrentOwner == 0)
	{
		if (bApplyLatestSnapshotOnce && bHasLastSnapshot)
		{
			bApplyLatestSnapshotOnce = false;
			Owner->SetActorLocationAndRotation(LastSnapshotLocation, LastSnapshotRotation, false, nullptr, ETeleportType::TeleportPhysics);
		}
		return;
	}

	// Skip until the first snapshot: an empty channel samples as the origin and would teleport the actor there.
	if (Interpolator == nullptr || !Interpolator->HasAnySnapshot())
	{
		return;
	}
	if (Mgr->GetTimeEstimatorInternal() != InterpolatorEstimator)
	{
		ReleaseInterpolator();
		return;
	}
	if (Interpolator->Tick(DeltaTime, Now))
	{
		const StylyNetSync::Core::RemoteChannelOutput& Single = Interpolator->Output().Single;
		if (Single.HasPose)
		{
			FQuat Rotation = FNetSyncCoordinatesInternal::FromWire(Single.Pose.Rotation);
			Rotation.Normalize();
			Owner->SetActorLocationAndRotation(FNetSyncCoordinatesInternal::FromWire(Single.Pose.Position), Rotation, false, nullptr, ETeleportType::TeleportPhysics);
		}
	}
}
