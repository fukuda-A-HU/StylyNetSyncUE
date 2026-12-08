// NetSyncManager.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync NetSyncManager.cs and Internal Scripts/AvatarManager.cs (Apache-2.0),
// modified: the Unity MonoBehaviour singleton becomes an Actor (one per world), UnityEvents
// become Blueprint-assignable dynamic multicast delegates, the Unity prefab based avatar spawning
// becomes "spawn RemoteAvatarClass", and all network logic lives in the engine independent core
// (Private/Core/NetSyncClientCore.h). Original: https://github.com/styly-dev/STYLY-NetSync
// (commit f9ec825, protocol v8).
//
// Human Presence (HumanPresenceManager.cs), the battery level sync (UpdateBatteryLevel), Moving Floor
// (MovingFloorManager.cs, the "Moving Floors" region and the rig carrying of NetSyncMovingFloor.cs) and the
// offline mode (_offlineMode, OfflineConnectionManager.cs) are ported. The editor server launcher of the
// original lives in the editor module (StylyNetSyncEditor). Nothing of the runtime API is left unported.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"

#include "NetSyncManager.generated.h"

// Core types are private to this module; only forward declarations are visible here.
namespace StylyNetSync
{
namespace Core
{
class NetSyncClientCore;
class NetSyncTimeEstimator;
struct ObjectStateUpdate;
} // namespace Core
namespace Wire
{
struct ClientTransformData;
} // namespace Wire
} // namespace StylyNetSync

class UNetSyncAvatarComponent;
class UNetSyncObjectComponent;
class UNetSyncMovingFloorComponent;
struct FNetSyncManagerImpl;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FNetSyncAvatarConnectedSignature, int32, ClientNo);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FNetSyncAvatarDisconnectedSignature, int32, ClientNo);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FNetSyncRpcReceivedSignature, int32, SenderClientNo, const FString&, FunctionName, const TArray<FString>&, Args);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FNetSyncGlobalVariableChangedSignature, const FString&, Name, const FString&, OldValue, const FString&, NewValue);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_FourParams(FNetSyncClientVariableChangedSignature, int32, ClientNo, const FString&, Name, const FString&, OldValue, const FString&, NewValue);
DECLARE_DYNAMIC_MULTICAST_DELEGATE(FNetSyncReadySignature);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FNetSyncVersionMismatchSignature, const FString&, ServerVersion, const FString&, ClientVersion);

/**
 * Place exactly one of these in the level (Unity: NetSyncManager). It owns the connection to the
 * STYLY NetSync server, discovers the server on the LAN when ServerAddress is empty, spawns one
 * RemoteAvatarClass actor per remote client and exposes RPC / Network Variables.
 *
 * Tick order: the manager and the avatar / object components all tick in TG_PostUpdateWork, i.e.
 * after camera, motion controller and physics updates, so the local pose that is sent reflects the
 * final pose of the frame (Unity: NetSyncManager runs at execution order -1000 but reads the avatar
 * transforms that were set by TrackedPoseDriver in the same Update; the late tick group is the UE
 * equivalent of "after tracking").
 *
 * Moving floors (Unity: NetSyncMovingFloor.LateUpdate order 5000 carries the rig, the next frame
 * NetSyncManager.Update(-1000) reads the poses, MovingFloorLateApplier order 10000 re-projects remote avatars, then
 * BodyTransformSolver 10010):
 *   1. everything that moves a floor runs in TG_PostPhysics or EARLIER (TG_PrePhysics / physics / Sequencer) - the
 *      same assumption as "user LateUpdate code ran before order 5000";
 *   2. each NetSync Moving Floor component ticks in TG_PostPhysics (after its floor actor) and carries the local XR rig
 *      by the floor's per-frame delta there. The engine updates the camera (APlayerController::UpdateCameraManager)
 *      after TG_PostPhysics and before TG_PostUpdateWork, so a rig carried any later would be drawn one frame behind the
 *      floor;
 *   3. in TG_PostUpdateWork this manager ticks first (core Tick: room poses, variables, callbacks);
 *   4. every NetSync Avatar component has a tick prerequisite on the manager, so they run after it: the local
 *      avatar reads the already carried rig and sends floor-local poses through the CURRENT floor pose, remote
 *      avatars project the interpolated floor-local poses through the CURRENT floor pose;
 *   5. after all actors ticked (FWorldDelegates::OnWorldPostActorTick) remote avatars re-project their last
 *      floor-local samples once more, for floors that were moved by a tick function of TG_PostUpdateWork or later,
 *      and run the body estimation of their NetSync Body Transform Solver again.
 */
UCLASS(BlueprintType, Blueprintable, ClassGroup = (NetSync), meta = (DisplayName = "NetSync Manager"))
class STYLYNETSYNC_API ANetSyncManager : public AActor
{
	GENERATED_BODY()

public:
	ANetSyncManager();

	// ----- Info (read only) -----

	/** Device identifier sent to the server (persisted GUID; PIE instances get a "-pieN" suffix). */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	FString DeviceId;

	/** Server assigned client number. 0 until the handshake completed. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Transient, Category = "NetSync|Info")
	int32 ClientNo = 0;

	// ----- Connection settings -----

	/** Room to join. Clients in the same room see each other. Change at runtime with SetRoomId. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Connection")
	FString RoomId = TEXT("default_room");

	/** Server IP address or host name (e.g. 192.168.1.100). Leave empty to auto-discover the server on the local network. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Connection")
	FString ServerAddress;

	/**
	 * Offline mode (Unity: Offline Mode): test without a server. No discovery, no sockets and no network thread; the
	 * manager "connects" on its first tick as client number 1 and Ready fires at once. RPCs loop back to this client
	 * only, network variables are stored locally (their events fire immediately), no remote clients exist and object
	 * ownership requests have no effect. Read when the connection starts; changing it later has no effect.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Connection")
	bool bOfflineMode = false;

	// ----- Avatar settings -----

	/**
	 * Actor class spawned for every remote client. It must contain a NetSyncAvatarComponent.
	 * Leave empty to not spawn remote avatars. Defaults to ANetSyncDefaultRemoteAvatar.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Avatar")
	TSubclassOf<AActor> RemoteAvatarClass;

	/**
	 * Join as an invisible observer: no avatar is sent or shown to other clients. A client without a local
	 * NetSyncAvatarComponent is ALWAYS a stealth client as well (Unity: no local avatar prefab means stealth
	 * mode); otherwise it would send neither poses nor a HELLO heartbeat and the server would drop it after
	 * 5 s. At startup the manager waits about one second for a local avatar to appear before it connects.
	 * In offline mode there is no server, so only this flag decides (no automatic stealth, no waiting).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Avatar")
	bool bStealthMode = false;

	// ----- Human Presence -----

	/**
	 * Actor class spawned at the PHYSICAL pose (real-world position, yaw only) of every remote client, e.g. a
	 * simple body marker that shows where the person really stands, independent of virtual locomotion. Leave
	 * empty to disable the feature (like the Unity manager without a Human Presence prefab). Use
	 * ANetSyncDefaultHumanPresence for an asset free cylinder. Spawned actors are hidden until the first pose
	 * is applied. Stealth clients and this client get none.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Human Presence")
	TSubclassOf<AActor> HumanPresenceClass;

	// ----- Advanced -----

	/** Transform sync frequency in Hz (sends per second). Higher is smoother but costs bandwidth. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Advanced", meta = (ClampMin = "0.5", ClampMax = "60.0", UIMin = "0.5", UIMax = "60.0"))
	float TransformSendRate = 10.0f;

	/** UDP port used for server discovery. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Advanced", meta = (ClampMin = "1", ClampMax = "65535"))
	int32 ServerDiscoveryPort = 49999;

	/**
	 * Publish the battery level of this device as the client variable "BatteryLevel" right after the connection is
	 * ready and every 60 seconds ("0.85" style, 2 decimals; "N/A" when the platform has no battery information).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Advanced")
	bool bSyncBatteryLevel = true;

	/** Clear this client's network variables once after the first connection. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Advanced")
	bool bClearClientVariablesOnStart = false;

	// ----- Debug -----

	/** Emit the Debug level messages of the networking core to the log (category LogStylyNetSync). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Debug")
	bool bEnableDebugLogs = false;

	/** Log every received message type (very verbose). Applied when the connection starts. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "NetSync|Debug")
	bool bLogNetworkTraffic = false;

	// ----- Events -----

	/** A remote avatar connected. Parameter: client number. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncAvatarConnectedSignature OnAvatarConnected;

	/** A remote avatar disconnected. Parameter: client number. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncAvatarDisconnectedSignature OnAvatarDisconnected;

	/** An RPC was received (also the RPCs this client broadcast itself). */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncRpcReceivedSignature OnRPCReceived;

	/** A global network variable changed. OldValue is empty for a new variable, NewValue is empty after removal. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncGlobalVariableChangedSignature OnGlobalVariableChanged;

	/** A client network variable changed. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncClientVariableChangedSignature OnClientVariableChanged;

	/** Connected, handshaken and network variables synchronized. Fires again after a reconnect. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncReadySignature OnReady;

	/** Server and client protocol versions are incompatible. Networking stops. */
	UPROPERTY(BlueprintAssignable, Category = "NetSync|Events")
	FNetSyncVersionMismatchSignature OnVersionMismatch;

	// ----- Static access -----

	/** Returns the NetSync manager of the world of WorldContextObject, or null. */
	UFUNCTION(BlueprintPure, Category = "NetSync", meta = (WorldContext = "WorldContextObject", DisplayName = "Get NetSync Manager"))
	static ANetSyncManager* GetNetSyncManager(const UObject* WorldContextObject);

	// ----- Status -----

	/** Connected, handshaken and network variables synchronized. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	bool IsReady() const;

	/** True when running in offline mode (no server connection is made, see Offline Mode). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	bool IsOfflineMode() const;

	/** All three sockets are connected. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	bool HasServerConnection() const;

	/** The server has assigned a client number. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	bool HasHandshake() const;

	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	int32 GetClientNo() const;

	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	FString GetDeviceId() const;

	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	FString GetRoomId() const;

	/** Client (protocol) version string of this plugin, e.g. "0.17.5". */
	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	FString GetVersion() const;

	/** True when this client is connected as a stealth client (invisible to others). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Status")
	bool IsStealthMode() const;

	/** Runtime switch of stealth mode (also overrides the automatic "no local avatar" rule when set to true). */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Status")
	void SetStealthMode(bool bNewStealth);

	/** Hard room switch: drops room scoped state and remote avatars and reconnects with the new room. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Connection")
	void SetRoomId(const FString& NewRoomId);

	/** Changes the pose send rate (clamped to 0.5 .. 60 Hz). */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Connection")
	void SetTransformSendRate(float NewSendRateHz);

	// ----- RPC -----

	/** Broadcast an RPC to every client in the room (including this one). */
	UFUNCTION(BlueprintCallable, Category = "NetSync|RPC")
	void Rpc(const FString& FunctionName, const TArray<FString>& Args);

	/** Send an RPC to one client. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|RPC")
	void RpcToClient(const FString& FunctionName, const TArray<FString>& Args, int32 TargetClientNo);

	/** Send an RPC to several clients. An empty list broadcasts. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|RPC")
	void RpcToClients(const FString& FunctionName, const TArray<FString>& Args, const TArray<int32>& TargetClientNos);

	/** Configure the client side RPC rate limit. RpcLimitCount <= 0 disables limiting. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|RPC")
	void ConfigureRpcLimit(int32 RpcLimitCount, float WindowSeconds = 1.0f, float WarnCooldownSeconds = 0.5f);

	// ----- Network variables -----

	/** Set a global network variable (name 1..64 and value 0..1024 characters). Returns false when rejected. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	bool SetGlobalVariable(const FString& Name, const FString& Value);

	UFUNCTION(BlueprintPure, Category = "NetSync|Variables")
	FString GetGlobalVariable(const FString& Name, const FString& DefaultValue) const;

	/** Set a variable of THIS client. Queued until the handshake when the client number is not known yet. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	bool SetClientVariable(const FString& Name, const FString& Value);

	/** Set a variable of the given client (Unity: SetClientVariable(name, value, targetClientNo)). */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	bool SetClientVariableForClient(const FString& Name, const FString& Value, int32 TargetClientNo);

	/** Clears every variable owned by this client. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	bool ClearMyClientVariables();

	/** Get a variable of THIS client. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Variables")
	FString GetClientVariable(const FString& Name, const FString& DefaultValue) const;

	/** Get a variable of the given client (Unity: GetClientVariable(name, clientNo, defaultValue)). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Variables")
	FString GetClientVariableForClient(const FString& Name, int32 TargetClientNo, const FString& DefaultValue) const;

	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	TMap<FString, FString> GetAllGlobalVariables() const;

	UFUNCTION(BlueprintCallable, Category = "NetSync|Variables")
	TMap<FString, FString> GetAllClientVariables(int32 TargetClientNo) const;

	// ----- Clients -----

	/** True when the client is in stealth mode (no visible avatar). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Clients")
	bool IsClientStealthMode(int32 TargetClientNo) const;

	/** Client number for a device id, 0 when unknown. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Clients")
	int32 GetClientNoByDeviceId(const FString& InDeviceId) const;

	/** Device id for a client number, empty when unknown. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Clients")
	FString GetDeviceIdByClientNo(int32 TargetClientNo) const;

	/** Connected remote clients plus this client (once assigned). Stealth clients only when requested. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Clients")
	TArray<int32> GetAliveClients(bool bIncludeStealthClients = false) const;

	// ----- Moving floors (Unity: NetSyncManager "Moving Floors" region) -----
	// A moving floor is a scene-stable object that every client knows under the same non-zero id. While the local avatar
	// is boarded it sends floor-local poses, and remote avatars standing on a floor are projected through this client's copy
	// of it. Usually a NetSync Moving Floor component does the registration; these functions are for code that manages
	// floors itself. Ids are the unsigned 32-bit ids reinterpreted as int32 (ids >= 0x80000000 are negative).

	/** Floor id carrying the local avatar, 0 when off floor (Unity: LocalMovingFloorId). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	int32 GetLocalMovingFloorId() const;

	/** True when the local avatar is sending poses in a moving floor's local space (Unity: IsLocalAvatarOnMovingFloor). */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	bool IsLocalAvatarOnMovingFloor() const;

	/** True when the local avatar is on the given moving floor id. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	bool IsLocalAvatarOnMovingFloorId(int32 FloorId) const;

	/**
	 * Register a scene-stable moving floor. FloorComponent's world transform (cm, scale included) is the floor space. The same
	 * id must resolve to the corresponding component on every client. False for id 0, a null / destroyed component or an id
	 * that is already registered to another component.
	 */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	bool RegisterMovingFloor(int32 FloorId, USceneComponent* FloorComponent);

	/** Remove a registered moving floor. A local avatar that is on it is taken off. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	void UnregisterMovingFloor(int32 FloorId);

	/**
	 * Board the local avatar onto an already registered moving floor: its poses are sent in the floor's local space from now on.
	 * False (with a warning) when the floor is not registered. This does NOT move the XR rig; the NetSync Moving Floor component's
	 * BoardLocalAvatar does that. Before the connection exists the boarding is kept and applied when it starts.
	 */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	bool BoardLocalAvatarOnMovingFloor(int32 FloorId);

	/** Register FloorComponent under FloorId and board the local avatar onto it (Unity: BoardLocalAvatarOnMovingFloor(uint, Transform)). */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	bool BoardLocalAvatarOnMovingFloorWithComponent(int32 FloorId, USceneComponent* FloorComponent);

	/** Leave the current moving floor and resume world space pose sync. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	void LeaveLocalAvatarFromMovingFloor();

	/** Floor id a client stands on according to its "@system:movingFloor" variable (0 = none or unknown). Also valid for this client. */
	UFUNCTION(BlueprintPure, Category = "NetSync|Moving Floor")
	int32 GetMovingFloorIdForClient(int32 TargetClientNo) const;

	/**
	 * The current world transform (UE space, scale included) of the floor a client stands on (Unity: TryGetMovingFloorForClient).
	 * False while the client has no floor id or the floor is not registered here; with bWarnIfMissingId one warning per
	 * client / floor is logged.
	 */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Moving Floor")
	bool TryGetMovingFloorForClient(int32 TargetClientNo, bool bWarnIfMissingId, FTransform& OutFloorTransform);

	// ----- AActor interface -----
	virtual void PostInitializeComponents() override;
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Tick(float DeltaSeconds) override;
	virtual void BeginDestroy() override;

	// ----- Module internal API (used by the NetSync components; not for Blueprint / game code) -----

	/** Null before the world started or on a dedicated server. */
	StylyNetSync::Core::NetSyncClientCore* GetCoreInternal() const;
	StylyNetSync::Core::NetSyncTimeEstimator* GetTimeEstimatorInternal() const;
	/** Registers the component for client variable events (local and remote avatars). */
	void RegisterAvatarInternal(UNetSyncAvatarComponent* Avatar);
	void UnregisterAvatarInternal(UNetSyncAvatarComponent* Avatar);
	/** Claims the single local avatar slot. Returns false when another local avatar exists. */
	bool RegisterLocalAvatarInternal(UNetSyncAvatarComponent* Avatar);
	void UnregisterLocalAvatarInternal(UNetSyncAvatarComponent* Avatar);
	/**
	 * Remote avatar actors read the identity of the client they represent in BeginPlay (which runs inside
	 * SpawnActor, before the manager could call anything). Valid only while the manager spawns the actor.
	 */
	bool GetPendingRemoteInitInternal(int32& OutClientNo, FString& OutDeviceId) const;
	/**
	 * Sends an ownership request (OperationType 2 = request, 1 = release) now when the connection is Ready, otherwise
	 * keeps it and sends it once Ready. Returns false when it could not be kept (no core / queue full).
	 */
	bool QueueOwnershipRequestInternal(uint32 ObjectId, uint8 OperationType);
	/** Drops state tied to the current room / session (interpolation history of the network objects). */
	void ResetObjectSyncStatesInternal();
	/**
	 * Puts the Human Presence of a client at the given world pose immediately and drops its interpolation history (Unity:
	 * HumanPresenceManager.SetTransformImmediate, used by UpdateBoundHumanPresenceFromPhysical for senders standing on a moving
	 * floor; called by the remote avatar component). Does nothing when the client has no Human Presence.
	 */
	void SetHumanPresenceTransformImmediateInternal(int32 TargetClientNo, const FVector& Location, const FQuat& Rotation);
	/** The registered local avatar component, null when there is none (yet). */
	UNetSyncAvatarComponent* GetLocalAvatarInternal() const;
	/** Registers a moving floor component for the per-tick rig carry and the shutdown notification. */
	void RegisterMovingFloorComponentInternal(UNetSyncMovingFloorComponent* Floor);
	void UnregisterMovingFloorComponentInternal(UNetSyncMovingFloorComponent* Floor);
	/** Registers a network object. Returns false for id 0 or an id that is already used by another component. */
	bool RegisterObjectInternal(UNetSyncObjectComponent* Object, uint32 ObjectId);
	void UnregisterObjectInternal(UNetSyncObjectComponent* Object, uint32 ObjectId);

private:
	enum class EConnectState : uint8
	{
		WaitingForStart,
		Discovering,
		Running,
		Failed
	};

	void BindCoreCallbacks();
	void BeginDiscovery(double Now);
	bool CanStartCoreNow(double Now) const;
	bool StartCore(const FString& Host, int32 ControlPort, int32 TransformPort, int32 PubPort);
	bool ComputeDesiredStealth() const;
	void RefreshStealth();
	void SpawnRemoteAvatar(int32 InClientNo);
	void CleanupDestroyedRemoteAvatars();
	void FlushPendingOwnershipRequests();
	void ApplyRoomIdNow(const FString& NewRoomId);
	bool AcceptPreStartVariable(const FString& Key);
	void RemoveRemoteAvatar(int32 InClientNo);
	void DestroyAllRemoteAvatars();
	void SpawnHumanPresence(int32 InClientNo);
	void RemoveHumanPresence(int32 InClientNo);
	void DestroyAllHumanPresences();
	void TickHumanPresences(float DeltaSeconds, double Now);
	void UpdateBatteryLevel(double Now);
	/**
	 * Raises the boarding events of the floor components (boarding through the manager API or a room change). The rig
	 * carry itself runs in the tick of each floor component (TG_PostPhysics).
	 */
	void TickMovingFloors();
	/** Re-sends "@system:movingFloor" after every (re)connect while the local avatar is on a floor. */
	void ResendMovingFloorIfNeeded();
	/** FWorldDelegates::OnWorldPostActorTick: remote avatars re-project floor-local samples through the final floor poses. */
	void HandleWorldPostActorTick(UWorld* TickedWorld, ELevelTick TickType, float DeltaSeconds);
	/** Queues an operation issued before the core runs; replayed in order after Start. Returns true (accepted). */
	bool QueuePreStartOperation(TFunction<void()> Operation);
	/** Replays (and clears) the operations queued by QueuePreStartOperation. */
	void ReplayPreStartOperations();
	/**
	 * Core call depth. Every core call that can fire a callback runs inside a FNetSyncCoreCallScope: callbacks may destroy
	 * this manager (ShutdownNetwork then defers freeing the core) or call SetRoomId (kept until the outermost call ended).
	 * The deferred work runs when the depth returns to 0.
	 */
	void EnterCoreCall();
	void LeaveCoreCall();
	friend struct FNetSyncCoreCallScope;
	void ShutdownScene();
	void ShutdownNetwork();
	void DestroyImpl();

	/** Engine independent state (core, discovery, network thread). Raw pointer: the types are private to the module. */
	FNetSyncManagerImpl* Impl = nullptr;

	UPROPERTY(Transient)
	TMap<int32, TObjectPtr<AActor>> RemoteAvatars;

	/** Human Presence actors per remote client (their interpolators live in FNetSyncManagerImpl). */
	UPROPERTY(Transient)
	TMap<int32, TObjectPtr<AActor>> HumanPresences;

	TMap<int32, TWeakObjectPtr<UNetSyncAvatarComponent>> RemoteAvatarComponents;
	TArray<TWeakObjectPtr<UNetSyncAvatarComponent>> AvatarComponents;
	TWeakObjectPtr<UNetSyncAvatarComponent> LocalAvatar;
	TMap<uint32, TWeakObjectPtr<UNetSyncObjectComponent>> ObjectComponents;
	TArray<TWeakObjectPtr<UNetSyncMovingFloorComponent>> MovingFloorComponents;

	TArray<TFunction<void()>> PreStartOperations;
	/** Variables queued before the core runs (keys "G:name" / "C:target:name"), to enforce the 100 variable limit early. */
	TSet<FString> PreStartVariableKeys;
	/** Ownership requests waiting for Ready (ObjectId, OperationType). */
	TArray<TPair<uint32, uint8>> PendingOwnershipRequests;
	/** Object ids whose collision was already logged (one error per id). */
	TSet<uint32> LoggedObjectIdCollisions;

	/**
	 * Floor the local avatar boarded before the core ran (the core drops its boarding state in Start()): boarded again right
	 * after Start. 0 = none.
	 */
	uint32 PendingBoardFloorId = 0;
	/** OnReady fired: "@system:movingFloor" is sent again from the next tick (Unity does not do this; UE improvement). */
	bool bMovingFloorResendDue = false;
	FDelegateHandle PostActorTickHandle;

	/** Identity handed to a remote avatar actor while it is being spawned. */
	int32 PendingRemoteClientNo = 0;
	FString PendingRemoteDeviceId;
	bool bHasPendingRemoteInit = false;

	/** SetRoomId called from inside a core callback: applied after the outermost core call returned. */
	FString PendingRoomId;
	bool bHasPendingRoomChange = false;

	EConnectState ConnectState = EConnectState::WaitingForStart;
	double BeginPlayTime = 0.0;
	double NextDiscoveryAttemptTime = 0.0;
	int32 ConfiguredRpcLimit = 30;
	double ConfiguredRpcWindow = 1.0;
	double ConfiguredRpcWarnCooldown = 0.5;
	/** Battery level sync (Unity: _batteryUpdateInterval / _lastBatteryUpdate). */
	double NextBatteryUpdateTime = 0.0;
	bool bBatteryUpdateDue = true;
	bool bIsDuplicateInstance = false;
	bool bShuttingDown = false;
	/** Nesting depth of core calls that can fire callbacks (see EnterCoreCall). */
	int32 CoreCallDepth = 0;
	bool bDeferredImplDestroy = false;
};
