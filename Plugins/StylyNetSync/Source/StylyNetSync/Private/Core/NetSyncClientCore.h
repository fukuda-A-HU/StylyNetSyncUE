// NetSyncClientCore.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync (Apache-2.0), modified: Unity / NetMQ / Newtonsoft dependencies removed,
// logic merged into one engine-independent facade:
//   NetSyncManager.cs        public API, state, events, Ready judgement, room switching, stealth
//   ConnectionManager.cs     network loop, priority send queues (control > transform), latest-wins slots
//   MessageProcessor.cs      topic routing, device id mapping, remote client connect / disconnect detection
//   RPCManager.cs            RPC send (rate limit, pending queue, TTL) and receive
//   NetworkVariableManager.cs Global / Client network variables (debounce, dedupe, limits, initial sync)
//   ObjectSyncManager.cs     object ownership requests, owned-object pose send, room object state receive
//   TransformSyncManager.cs  local pose send policy (SendRate cap, only-on-change, 1 Hz heartbeat)
// Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825, protocol v8).
//
// Engine independent (std only, no exceptions / RTTI). Coordinates stay in Unity space (meters, Y-up,
// left-handed); conversion to Unreal space belongs to the UE layer.
//
// ============================================================================================
// HOW THE UE LAYER USES THIS CLASS
// ============================================================================================
//
//   NetSyncClientCore Core(MyStreamSocketFactory);       // Net::StreamSocketFactory (FSocket based)
//   Core.Callbacks.OnReady = [...]; ...                  // assign callbacks BEFORE Start()
//   Core.SetLogCallback([](int Level, const std::string& Message) { ... });
//   Core.Start(Config);                                  // game thread
//   // Network thread (FRunnable), loop until stopped:
//   //     const bool bDidWork = Core.PumpNetwork(NowSeconds());  if (!bDidWork) sleep ~1 ms;
//   // Game thread, every frame:
//   //     Core.Tick(NowSeconds());                       // all callbacks fire inside this call
//   //     Core.UpdateLocalPose(PoseFromAvatar, NowSeconds());
//   Core.Stop();                                         // game thread (stop / join the pump thread too)
//
// THREADING MODEL
//   * The class owns no thread. It has exactly two entry points that do work:
//       PumpNetwork(Now)  - NETWORK thread only. Drives the three ZMTP sockets (Poll), flushes the send
//                           queues in priority order (control before transform), drains the receive
//                           side (latest-wins for room poses / room objects) and decodes messages into a
//                           thread-safe inbound queue. Never calls any user callback except the log callback.
//       Tick(Now)         - GAME thread only. Processes the inbound queue, updates all state and
//                           invokes EVERY Callbacks.* function on the calling (game) thread.
//   * Every other public method is GAME-THREAD ONLY unless documented otherwise. The send-side APIs
//     (Rpc*, Set*Variable, UpdateLocalPose, ownership requests, ...) only enqueue into thread-safe queues,
//     the network thread performs the actual socket I/O.
//   * The log callback may be invoked from BOTH threads (it must be thread safe; UE_LOG is).
//   * Time: PumpNetwork and Tick must be given the SAME monotonic clock, in seconds
//     (e.g. FPlatformTime::Seconds()). Send-side APIs stamp their work with the most recent value seen.
//
// LIFECYCLE / CONNECTION MODEL
//   * Three sockets: control DEALER, transform DEALER, SUB (all connect side, auto reconnect).
//   * HELLO (MSG_CLIENT_HELLO, carries the device id and the stealth flag) is sent first on the control lane
//     every time the control connection (re)handshakes. The server answers with a device id mapping that
//     gives us our clientNo. When the control connection drops, the whole session is reset (see
//     Callbacks.OnAvatarDisconnected, OnConnectionStateChanged) and rebuilt after the reconnect.
//   * "Ready" (Callbacks.OnReady, IsReady()) = all sockets connected AND clientNo assigned AND the first
//     network variable sync received (or InitialSyncTimeoutSeconds elapsed after the session started).
//   * Server silence: if nothing was received for ServerSilenceTimeoutSeconds after the first message of a
//     session, the sockets are torn down and rebuilt (the ZMTP layer has no heartbeats).
//   * Remote client connect / disconnect follow Unity: a client is "connected" once it appears in a room
//     pose AND its device id mapping is known; it is "disconnected" when a later room pose omits it. The
//     server drops idle clients after its client timeout (5 s by default), and stealth clients never appear
//     in room poses.
//
// OFFLINE MODE (NetSyncClientConfig::bOfflineMode, Unity NetSyncManager._offlineMode)
//   * No sockets are ever created (PumpNetwork does nothing, you may skip the pump thread). The first
//     Tick() "connects": OnConnectionStateChanged(true), clientNo 1 (OnLocalClientNoAssigned(1), which also
//     flushes queued self operations), network variable initial sync complete, then OnReady (same Tick).
//     IsReady() is false until that first Tick, like Unity where the connection starts in Update.
//   * RPCs go through the normal pre-Ready queue and rate limiter, then loop back to this client only
//     (broadcast, or a target list containing our clientNo; other targets are dropped) and are delivered by
//     the next Tick as OnRpcReceived with sender = our clientNo. "@system:" RPCs stay internal.
//   * Network variables are written locally without any server round trip: Set*Variable stores the value and
//     fires OnGlobalVariableChanged / OnClientVariableChanged SYNCHRONOUSLY on the calling (game) thread, only
//     when the value changed; Set on any clientNo works (there is no server to refuse); no debounce.
//     ClearMyClientVariables clears locally and fires the removal events.
//   * Poses are accepted and discarded, no remote clients exist, object ownership requests have no effect
//     (objects stay unowned), SetRoomId re-"connects" on the next Tick (fresh Ready / clientNo events).
//
// SYSTEM VARIABLES AND MOVING FLOORS
//   Client variables whose name starts with "@system:" are the framework's own channel (Unity
//   NetSyncManager.PrefixForSystem). Unity treats them like any other client variable: they can be set
//   through the public SetClientVariable, they count towards the 100 variable limit, and they are delivered to
//   the public OnClientVariableChanged event as well. The core keeps that behaviour and adds
//   Callbacks.OnSystemClientVariableChanged (fired first, for "@system:" names only) plus
//   Set/GetSystemClientVariable helpers. "@system:movingFloor" additionally feeds the moving floor table;
//   see NetSyncMovingFloor.h and the Moving floor section of the class below.

#pragma once

#include "NetSyncMovingFloor.h"
#include "NetSyncStreamSocket.h"
#include "NetSyncWire.h"
#include "Zmtp.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace StylyNetSync
{
namespace Core
{

// ---------------------------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------------------------

struct NetSyncClientConfig
{
	// Server endpoint. Pass an IP literal when possible (name resolution may block, see IStreamSocket).
	std::string ServerHost = "127.0.0.1";
	uint16_t ControlPort = 5555;   // server ROUTER for control (RPC, NV, hello, ownership)
	uint16_t TransformPort = 5557; // server ROUTER for pose uplink
	uint16_t PubPort = 5556;       // server PUB (room poses, room objects)

	std::string RoomId = "default_room";
	// Stable device id (Unity: DeviceIdResolver). Must not be empty.
	std::string DeviceId;
	// Stealth mode: no avatar, invisible to other clients (Unity: no local avatar prefab).
	bool bStealthMode = false;

	// Pose send rate upper bound in Hz (clamped to 0.5 .. 60). Idle heartbeat is 1 Hz regardless.
	float TransformSendRate = 10.0f;

	// Version string compared to the server version in the first device id mapping.
	// Unity reads it from com.styly.styly-netsync.version.txt.
	std::string ClientVersion = "0.17.5";

	// After the first received message of a session, this much silence forces a socket rebuild.
	// 0 disables. (Python client default: 30 s.)
	double ServerSilenceTimeoutSeconds = 30.0;

	// Network variable initial sync fallback for rooms without variables (Unity: 2.0 s).
	double InitialSyncTimeoutSeconds = 2.0;

	// RPC rate limiter (ConfigureRpcLimit defaults). RpcLimit <= 0 disables limiting.
	int RpcLimit = 30;
	double RpcWindowSeconds = 1.0;
	double RpcWarnCooldownSeconds = 0.5;
	// Outgoing RPCs issued before Ready wait here (oldest dropped beyond the cap, dropped after the TTL).
	int MaxPendingRpc = 100;
	double RpcTtlSeconds = 5.0;
	int MaxRpcFlushPerTick = 10;

	// Clear this client's variables once after the first handshake (Unity inspector option).
	bool bClearClientVariablesOnStart = false;

	// Log every received message type at Debug level.
	bool bLogNetworkTraffic = false;

	// Offline mode (Unity "Offline Mode" option): never touch the network, behave as a one client room.
	// ServerHost / ports are ignored. See the OFFLINE MODE notes at the top of this file.
	bool bOfflineMode = false;
};

// ---------------------------------------------------------------------------------------------
// Event payloads
// ---------------------------------------------------------------------------------------------

// Latest room pose as delivered to the UE layer (remote clients only, local client excluded).
struct RemoteRoomPoseUpdate
{
	// Server monotonic seconds when the room broadcast was produced (RoomTransformData::BroadcastTime).
	double BroadcastTime = 0.0;
	// Local time (the pump's clock) when the room broadcast was received from the socket.
	double ReceiveTime = 0.0;
	// Only clients that are announced as connected (device id mapping known). Each entry has DeviceId
	// filled from the mapping, ClientNo, PoseTime / PoseSeq / Flags (incl. MovingFloorLocal), absolute
	// Head / hands / virtuals, the reconstructed Physical pose, XrOriginDelta and
	// RelayBroadcastTime = BroadcastTime. Stealth clients never appear here.
	std::vector<Wire::ClientTransformData> Clients;
};

// Latest state of one registered network object that is NOT owned by the local client.
// Feed Position / Rotation to the object smoothing as a snapshot (PoseTime = server time).
struct ObjectStateUpdate
{
	Wire::ObjectStateData State;  // ObjectId, OwnerClientNo (0 = unowned), PoseSeq, PoseTime, Position, Rotation
	double BroadcastTime = 0.0;   // Server time of the room objects broadcast.
	double ReceiveTime = 0.0;     // Local time when the broadcast was received.
};

// ---------------------------------------------------------------------------------------------
// Callbacks (all invoked on the thread that calls Tick). Assign before Start(); leave unset to ignore.
// ---------------------------------------------------------------------------------------------

struct NetSyncCallbacks
{
	// A remote client became visible (Unity OnAvatarConnected). Not fired for stealth clients.
	std::function<void(int ClientNo)> OnAvatarConnected;
	// A remote client disappeared from the room poses (or the session was lost: fired for all known remotes).
	std::function<void(int ClientNo)> OnAvatarDisconnected;
	// Remote RPC (also delivers RPCs this client broadcast itself: the server echoes broadcasts to all).
	// Function names starting with "@system:" are internal and not delivered.
	std::function<void(int SenderClientNo, const std::string& FunctionName, const std::vector<std::string>& Args)> OnRpcReceived;
	// Global variable changed. OldValue is empty (nullopt) for a new variable.
	std::function<void(const std::string& Name, const std::optional<std::string>& OldValue,
		const std::optional<std::string>& NewValue)>
		OnGlobalVariableChanged;
	// Client variable changed (also for removal: NewValue is nullopt; and for ClearMyClientVariables).
	std::function<void(int ClientNo, const std::string& Name, const std::optional<std::string>& OldValue,
		const std::optional<std::string>& NewValue)>
		OnClientVariableChanged;
	// Connected + handshaken + network variables synced. Fires once per session (again after a reconnect).
	std::function<void()> OnReady;
	// Server and client versions are incompatible (major/minor differ). Strings like "0.17.5".
	// The core then stops networking (like Unity); call Stop() + Start() (or SetRoomId with a different room) to try again.
	std::function<void(const std::string& ServerVersion, const std::string& ClientVersion)> OnVersionMismatch;
	// The server assigned (or changed) this client's number.
	std::function<void(int ClientNo)> OnLocalClientNoAssigned;
	// All three sockets connected (true) / at least one is down (false).
	std::function<void(bool bConnected)> OnConnectionStateChanged;
	// New room pose (latest-wins; intermediate broadcasts may have been skipped).
	std::function<void(const RemoteRoomPoseUpdate& Update)> OnRoomPoseUpdate;
	// New state for a registered, not-locally-owned object (see ObjectStateUpdate).
	std::function<void(const ObjectStateUpdate& Update)> OnObjectStateUpdate;
	// Ownership of a registered object changed (also when the room broadcast reveals a different owner).
	std::function<void(uint32_t ObjectId, int NewOwnerClientNo, int PreviousOwnerClientNo)> OnObjectOwnershipChanged;
	// The server rejected an ownership request (e.g. releasing an object we do not own; ReasonCode 1).
	std::function<void(uint32_t ObjectId, int CurrentOwnerClientNo, uint8_t ReasonCode)> OnObjectOwnershipRejected;
	// Client variable named "@system:<Name>" changed (set / removed / cleared). Name is passed WITHOUT the
	// "@system:" prefix. Fired right before OnClientVariableChanged, which still receives the same change
	// with the full name (Unity behaviour: system variables are not hidden from the public event).
	// Use it for framework features; filter "@system:" names out of your public event if you want to hide them.
	std::function<void(int ClientNo, const std::string& Name, const std::optional<std::string>& OldValue,
		const std::optional<std::string>& NewValue)>
		OnSystemClientVariableChanged;
};

// ---------------------------------------------------------------------------------------------
// Statistics (thread safe snapshot; counters since Start)
// ---------------------------------------------------------------------------------------------

struct NetSyncStats
{
	uint64_t MessagesReceived = 0;       // decoded messages accepted into the inbound queue
	uint64_t DecodeErrors = 0;           // payloads that failed to decode / parse
	uint64_t RoomPoseFramesReceived = 0; // room pose frames read from the SUB socket
	uint64_t RoomPoseFramesDropped = 0;  // skipped by latest-wins (older frames in the same pump pass)
	uint64_t RoomPosesDelivered = 0;     // room poses processed by Tick (OnRoomPoseUpdate calls)
	uint64_t PosesSent = 0;              // local poses queued for sending
	uint64_t ControlSent = 0;            // control packets written to the socket
	uint64_t ControlQueueDrops = 0;      // control packets rejected because the outbox was full
	uint64_t ControlExpired = 0;         // control packets dropped by the 5 s TTL
	uint64_t WouldBlockCount = 0;        // send attempts refused by socket back pressure
	uint64_t ForcedReconnects = 0;       // socket rebuilds caused by server silence
	uint64_t RpcRateLimited = 0;         // RPCs dropped by the client side rate limiter
};

// ---------------------------------------------------------------------------------------------
// The facade
// ---------------------------------------------------------------------------------------------

class NetSyncClientCore
{
public:
	explicit NetSyncClientCore(Net::StreamSocketFactory InSocketFactory);
	~NetSyncClientCore();

	NetSyncClientCore(const NetSyncClientCore&) = delete;
	NetSyncClientCore& operator=(const NetSyncClientCore&) = delete;

	// Assign before Start(). Invoked on the Tick thread.
	NetSyncCallbacks Callbacks;

	// May be called before Start(); invoked from the network thread and the game thread.
	void SetLogCallback(Net::LogCallback Callback);

	// ----- Lifecycle (game thread) -----

	// Applies the config and arms the sockets (I/O starts with PumpNetwork). False when already running
	// or the config is invalid (empty room id / device id).
	bool Start(const NetSyncClientConfig& InConfig);
	// Closes the sockets and discards all queued data. No callbacks are fired. Safe while the pump runs
	// (it blocks until the current pump pass ends), but stop the pump thread afterwards.
	void Stop();
	bool IsRunning() const;

	// ----- The two work entry points -----

	// NETWORK THREAD. Returns true when it did any I/O work (sent or received something); callers
	// typically sleep ~1 ms when it returns false.
	bool PumpNetwork(double NowSeconds);
	// GAME THREAD. Processes everything received since the last call and runs periodic work
	// (variable debounce flush, RPC pending flush, stealth heartbeat, initial sync timeout, Ready).
	void Tick(double NowSeconds);

	// ----- State queries (game thread) -----

	const std::string& GetDeviceId() const { return Config.DeviceId; }
	std::string GetRoomId() const;
	// Server assigned client number, 0 until the handshake completed.
	int GetClientNo() const { return ClientNo; }
	// All three sockets connected.
	bool HasServerConnection() const { return bConnected; }
	bool HasHandshake() const { return ClientNo > 0; }
	bool HasNetworkVariablesSync() const { return bHasInitialSync; }
	// HasServerConnection && HasHandshake && HasNetworkVariablesSync.
	bool IsReady() const { return bConnected && ClientNo > 0 && bHasInitialSync; }
	bool IsStealthMode() const { return StealthMode.load(); }
	// True after a version mismatch stopped the networking.
	bool IsHaltedByVersionMismatch() const { return bVersionHalted; }
	// NetSyncManager.IsOfflineMode (the value passed to Start()).
	bool IsOfflineMode() const { return Config.bOfflineMode; }
	std::string GetClientVersion() const { return Config.ClientVersion; }
	NetSyncStats GetStats() const;

	// Unity NetSyncManager.IsClientStealthMode.
	bool IsClientStealthMode(int InClientNo) const;
	// Returns 0 when unknown (or the id is empty).
	int GetClientNoByDeviceId(const std::string& InDeviceId) const;
	// Returns an empty string when unknown (or InClientNo <= 0).
	std::string GetDeviceIdByClientNo(int InClientNo) const;
	// Unity GetAliveClients: connected remote clients (+ the local client once assigned), sorted.
	// Stealth clients are only included when bIncludeStealthClients is true.
	std::vector<int> GetAliveClients(bool bIncludeStealthClients = false) const;

	// ----- Room / stealth / rate (game thread) -----

	// Hard room switch: drops all room scoped state (peers, mapping, variables, object owners) and
	// reconnects with the new room subscription. Same / empty room ids are ignored.
	void SetRoomId(const std::string& NewRoomId);
	// Clamped to 0.5 .. 60 Hz.
	void SetTransformSendRate(float Hz);
	float GetTransformSendRate() const { return SendRate; }
	// Switches stealth mode at runtime (a HELLO with the new flag is sent immediately).
	void SetStealthMode(bool bStealth);

	// ----- Local pose (game thread) -----

	// Call every frame (or at least every few ms) with the current pose in Unity space. Applies the Unity
	// policy: at most SendRate sends per second, unchanged poses (ComputePoseSignature) are suppressed except
	// for a 1 Hz heartbeat. Fill Flags (PhysicalValid / HeadValid / RightValid / LeftValid / VirtualsValid /
	// MovingFloorLocal), Head, hands, Virtuals and XrOriginDelta*; DeviceId and PoseSeq are set here.
	// Does nothing in stealth mode (a 1 Hz stealth HELLO heartbeat is sent instead).
	// Returns true when the pose was queued or deliberately suppressed, false when it was skipped
	// (not running, stealth, not connected, rate limited).
	bool UpdateLocalPose(const Wire::ClientTransformData& Pose, double NowSeconds);
	// GAME THREAD. Same as UpdateLocalPose but starts from WORLD poses (NetSyncAvatar.GetTransformData): builds
	// the flags, applies the local moving floor (head / hands / virtuals become floor-local and MovingFloorLocal
	// is set while boarded and the floor still resolves) and sends. This is the call the UE layer should make
	// every frame; XrOriginDelta* and Physical of Source are explained at LocalPoseSource.
	bool UpdateLocalPoseFromWorld(const LocalPoseSource& Source, double NowSeconds);

	// ----- Moving floors (game thread; Unity NetSyncManager "Moving Floors" region) -----

	// RegisterMovingFloor(uint floorId, Transform floor). OwnerToken identifies the registering object (use
	// `this` of the component); Resolver writes the floor's CURRENT world pose in Unity space and returns false
	// once the floor is gone. See NetSyncMovingFloor.h for why the floor pose is pulled through a resolver.
	// False for id 0 / null token / empty resolver / a different owner already holding a live floor with that id.
	bool RegisterMovingFloor(uint32_t FloorId, const void* OwnerToken, MovingFloorPoseResolver Resolver);
	// Unregisters the floor; when the local avatar is on it, it is taken off (@system:movingFloor := "").
	void UnregisterMovingFloor(uint32_t FloorId);
	// LocalMovingFloorId: floor carrying the local avatar, 0 when off floor.
	uint32_t GetLocalMovingFloorId() const { return MovingFloors.LocalFloorId(); }
	// IsLocalAvatarOnMovingFloor / IsLocalAvatarOnMovingFloorId.
	bool IsLocalAvatarOnMovingFloor() const { return MovingFloors.HasLocalFloor(); }
	bool IsLocalAvatarOnMovingFloorId(uint32_t FloorId) const
	{
		return FloorId != UnassignedMovingFloorId && MovingFloors.HasLocalFloor() && MovingFloors.LocalFloorId() == FloorId;
	}
	// BoardLocalAvatarOnMovingFloor(floorId): the floor must be registered (else false + warning). Sets the
	// variable "@system:movingFloor" to "0x%08X"; from then on UpdateLocalPoseFromWorld sends floor-local poses.
	// Like Unity the variable is sent through SetClientVariable (debounced, queued until the handshake).
	bool BoardLocalAvatarOnMovingFloor(uint32_t FloorId);
	// Register + board in one call (Unity BoardLocalAvatarOnMovingFloor(uint, Transform)).
	bool BoardLocalAvatarOnMovingFloor(uint32_t FloorId, const void* OwnerToken, MovingFloorPoseResolver Resolver);
	// LeaveLocalAvatarFromMovingFloor: back to world space poses, @system:movingFloor := "".
	void LeaveLocalAvatarFromMovingFloor();
	// TryGetMovingFloorForClient: the CURRENT pose of the floor client ClientNo stands on (floor id taken from
	// that client's @system:movingFloor variable, also valid for the local client). False while the client has
	// no floor id or the floor is not registered here; with bWarnIfMissingId one warning per (client, floor)
	// is logged. Call it every frame for a remote whose interpolator IsMovingFloorLocal().
	bool TryGetMovingFloorForClient(int InClientNo, bool bWarnIfMissingId, MovingFloorPose& OutPose);
	// The floor id of a client (0 = none), straight from the table.
	uint32_t GetMovingFloorIdForClient(int InClientNo) const { return MovingFloors.GetClientFloorId(InClientNo); }
	// TryGetLocalMovingFloor: pose of the floor under the local avatar (false when off floor / floor gone).
	bool TryGetLocalMovingFloor(MovingFloorPose& OutPose) const { return MovingFloors.TryGetLocalFloor(OutPose); }

	// ----- RPC (game thread) -----

	// Broadcast to all clients in the room (including the sender).
	void Rpc(const std::string& FunctionName, const std::vector<std::string>& Args);
	void RpcTo(const std::string& FunctionName, const std::vector<std::string>& Args, int TargetClientNo);
	// Empty target list = broadcast.
	void RpcTo(const std::string& FunctionName, const std::vector<std::string>& Args, const std::vector<int>& TargetClientNos);
	// RpcLimit <= 0 disables limiting. Applies immediately.
	void ConfigureRpcLimit(int RpcLimit, double WindowSeconds = 1.0, double WarnCooldownSeconds = 0.5);

	// ----- Network variables (game thread) -----
	// Names are 1..64 and values 0..1024 UTF-16 code units, at most 100 variables (Unity limits).

	bool SetGlobalVariable(const std::string& Name, const std::string& Value);
	// Returns DefaultValue when unset (and before the first sync). OutFound is optional.
	std::string GetGlobalVariable(const std::string& Name, const std::string& DefaultValue = std::string(),
		bool* OutFound = nullptr) const;
	// Sets a variable of THIS client. Before the handshake it is queued and sent once clientNo is known.
	bool SetClientVariable(const std::string& Name, const std::string& Value);
	bool SetClientVariable(const std::string& Name, const std::string& Value, int TargetClientNo);
	// Clears every variable owned by this client on the server (queued until the handshake if needed).
	bool ClearMyClientVariables();
	std::string GetClientVariable(const std::string& Name, const std::string& DefaultValue = std::string(),
		bool* OutFound = nullptr) const;
	std::string GetClientVariable(const std::string& Name, int InClientNo, const std::string& DefaultValue = std::string(),
		bool* OutFound = nullptr) const;
	std::map<std::string, std::string> GetAllGlobalVariables() const;
	std::map<std::string, std::string> GetAllClientVariables(int InClientNo) const;

	// System variables: client variables named "@system:<Name>". Name is given WITHOUT the prefix (a name that
	// already starts with "@system:" is used as is). Same rules, limits and debouncing as SetClientVariable /
	// GetClientVariable (the prefix counts towards the 64 unit name limit, the variable towards the 100 limit).
	bool SetSystemClientVariable(const std::string& Name, const std::string& Value);
	bool SetSystemClientVariable(const std::string& Name, const std::string& Value, int TargetClientNo);
	std::string GetSystemClientVariable(const std::string& Name, const std::string& DefaultValue = std::string(),
		bool* OutFound = nullptr) const;
	std::string GetSystemClientVariable(const std::string& Name, int InClientNo, const std::string& DefaultValue = std::string(),
		bool* OutFound = nullptr) const;

	// ----- Network objects (game thread) -----

	// Objects must be registered to receive state / ownership events and to send poses (Unity: NetSyncObject).
	void RegisterObject(uint32_t ObjectId);
	void UnregisterObject(uint32_t ObjectId);
	// operationType 2 = request ownership, 1 = release (Unity RequestObjectOwnership).
	void RequestObjectOwnership(uint8_t OperationType, uint32_t ObjectId);
	void RequestOwnership(uint32_t ObjectId) { RequestObjectOwnership(2, ObjectId); }
	void ReleaseOwnership(uint32_t ObjectId) { RequestObjectOwnership(1, ObjectId); }
	// Owner client number of a registered object (0 = unowned / unknown).
	int GetObjectOwner(uint32_t ObjectId) const;
	bool IsObjectOwnedByMe(uint32_t ObjectId) const;
	// Call every frame for each locally owned object. Same policy as UpdateLocalPose: SendRate cap,
	// only on change, 1 Hz heartbeat, per-object latest-wins. No-op unless this client owns the object.
	bool UpdateOwnedObjectPose(uint32_t ObjectId, const Wire::Vec3& Position, const Wire::Quat& Rotation, double NowSeconds);

private:
	// ----- inbound queue -----
	enum class InboundKind : uint8_t
	{
		SessionStarted,
		SessionLost,
		ConnectionChanged,
		RoomPose,
		Rpc,
		DeviceIdMapping,
		GlobalVarSync,
		ClientVarSync,
		RoomObjects,
		OwnershipChanged,
		OwnershipRejected
	};

	struct InboundItem
	{
		InboundKind Kind = InboundKind::RoomPose;
		uint32_t Epoch = 0;
		double ReceiveTime = 0.0;
		bool bFlag = false; // ConnectionChanged: connected
		Wire::DecodedMessage Msg;
		std::vector<std::string> RpcArgs;
	};

	struct OutPacket
	{
		std::string RoomId;
		std::vector<uint8_t> Payload;
		double EnqueuedAt = 0.0;
	};

	struct PendingRpc
	{
		std::string FunctionName;
		std::vector<std::string> Args;
		std::vector<int> Targets;
		double EnqueuedAt = 0.0;
	};

	struct LoopbackRpc
	{
		int SenderClientNo = 0;
		std::string FunctionName;
		std::vector<std::string> Args;
	};

	struct ObjectInfo
	{
		int OwnerClientNo = 0;
		bool bHasSendState = false;
		double LastSendTime = -1.0e9;
		uint16_t PoseSeq = 0;
		Wire::Vec3 LastPosition;
		Wire::Quat LastRotation;
	};

	struct NvEvent
	{
		bool bGlobal = true;
		int ClientNo = 0;
		std::string Name;
		std::optional<std::string> OldValue;
		std::optional<std::string> NewValue;
	};

	using ClientVarKey = std::pair<int, std::string>;

	// ----- network thread -----
	void RebuildSockets();
	void DestroySockets();
	void ResetPumpState();
	void PushInbound(InboundItem&& Item);
	bool SendHelloFromPump();
	bool FlushOutgoing();
	bool ReceiveIncoming(double NowSeconds);
	void HandleDecodedPayload(const uint8_t* Data, size_t Size, double NowSeconds);
	void HandleSilence(double NowSeconds);
	void LogMessage(int Level, const std::string& Text) const;

	// ----- send queues (thread safe) -----
	bool EnqueueControl(std::vector<uint8_t>&& Payload);
	void SetLatestTransform(std::vector<uint8_t>&& Payload);
	void SetLatestObjectTransform(uint32_t ObjectId, std::vector<uint8_t>&& Payload);
	void ClearOutgoingLocked();
	void BumpEpochLocked();

	// ----- game thread: inbound processing -----
	void DrainInbound(double NowSeconds);
	void ProcessRoomPose(InboundItem& Item);
	void ProcessDeviceIdMapping(const Wire::DeviceIdMappingData& Data);
	void ProcessRpc(InboundItem& Item);
	void ProcessGlobalVarSync(const Wire::GlobalVarSyncData& Data);
	void ProcessClientVarSync(const Wire::ClientVarSyncData& Data);
	void ProcessRoomObjects(const InboundItem& Item);
	void ProcessOwnershipChanged(const Wire::OwnershipChangedData& Data);
	void ProcessOwnershipRejected(const Wire::OwnershipRejectedData& Data);
	void AnnouncePendingClients();
	void ResetSession();
	void ResetRoomScopedCaches();
	void HaltNetworking();
	void SetConnected(bool bNewConnected);
	void CheckReady();
	void SetLocalClientNo(int NewClientNo);
	void FlushPendingSelfOperations();

	// ----- game thread: network variables -----
	bool ValidateVariableName(const std::string& Name) const;
	bool ValidateVariableValue(const std::string& Value) const;
	bool TrySendGlobalNow(const std::string& Name, const std::string& Value);
	bool TrySendClientNow(int TargetClientNo, const std::string& Name, const std::string& Value);
	void TickNetworkVariables(double NowSeconds);
	void ClearNvPendingSends();
	void ClearLocalClientVariables(int InClientNo, std::vector<NvEvent>& Events);
	void ClearPendingClientVariables(int InClientNo);
	void FireNvEvents(const std::vector<NvEvent>& Events);
	bool ClearMyClientVariablesNow();
	void CheckInitialSyncTimeout(double NowSeconds);

	// ----- game thread: RPC -----
	void SendRpcInternal(const std::string& FunctionName, const std::vector<std::string>& Args, const std::vector<int>& Targets);
	bool TrySendRpcNow(const std::string& FunctionName, const std::vector<std::string>& Args, const std::vector<int>& Targets);
	bool TryConsumeRpcQuota(double Now, double& OutRetryAfter, int& OutCount);
	void FlushPendingRpc(double NowSeconds);

	// ----- game thread: offline mode -----
	void OfflineConnect(double NowSeconds);
	void DrainOfflineLoopback();
	void DeliverRpc(int SenderClientNo, const std::string& FunctionName, const std::vector<std::string>& Args);

	// ----- game thread: misc -----
	void SendStealthHeartbeat(double NowSeconds);
	bool EnqueueHello(bool bStealth);
	double Now() const { return CurrentTime.load(); }

	// ===== configuration / shared state =====
	Net::StreamSocketFactory SocketFactory;
	NetSyncClientConfig Config; // written under SharedMutex (Start / SetRoomId)

	mutable std::mutex LogMutex;
	Net::LogCallback LogCallbackFn;

	// Shared between the game thread and the network thread.
	mutable std::mutex SharedMutex;
	bool bRunning = false;
	bool bNetworkEnabled = false;
	std::deque<OutPacket> CtrlOutbox;
	std::optional<OutPacket> LatestTransform;
	std::map<uint32_t, OutPacket> LatestObjects;
	std::atomic<uint32_t> DesiredEpoch{0};
	// -1 until the first Tick / PumpNetwork reported a time (stamps taken before that are re-stamped on use).
	std::atomic<double> CurrentTime{-1.0};
	std::atomic<bool> ControlReady{false};
	std::atomic<bool> StealthMode{false};
	std::atomic<bool> RunningFlag{false};
	std::atomic<double> CtrlFullWarnTime{-1.0e9};

	// Inbound queue (network thread -> game thread).
	mutable std::mutex InboundMutex;
	std::deque<InboundItem> Inbound;

	// Statistics (atomics, so both threads can update).
	struct AtomicStats
	{
		std::atomic<uint64_t> MessagesReceived{0};
		std::atomic<uint64_t> DecodeErrors{0};
		std::atomic<uint64_t> RoomPoseFramesReceived{0};
		std::atomic<uint64_t> RoomPoseFramesDropped{0};
		std::atomic<uint64_t> RoomPosesDelivered{0};
		std::atomic<uint64_t> PosesSent{0};
		std::atomic<uint64_t> ControlSent{0};
		std::atomic<uint64_t> ControlQueueDrops{0};
		std::atomic<uint64_t> ControlExpired{0};
		std::atomic<uint64_t> WouldBlockCount{0};
		std::atomic<uint64_t> ForcedReconnects{0};
		std::atomic<uint64_t> RpcRateLimited{0};
	};
	AtomicStats Stats;

	// ===== network thread private (guarded by PumpMutex) =====
	std::mutex PumpMutex;
	std::unique_ptr<Net::ZmtpSocket> ControlSocket;
	std::unique_ptr<Net::ZmtpSocket> TransformSocket;
	std::unique_ptr<Net::ZmtpSocket> SubSocket;
	uint32_t PumpEpoch = 0xFFFFFFFFu;
	NetSyncClientConfig PumpConfig;
	std::string PumpRoomTopic;
	std::string PumpObjectTopic;
	uint32_t LastHelloGeneration = 0xFFFFFFFFu;
	bool bSessionActive = false;
	bool bPumpAllReady = false;
	std::optional<OutPacket> PendingControl;
	double PumpNow = 0.0;
	double LastInboundTime = 0.0; // 0 = not armed

	// ===== game thread state =====
	int ClientNo = 0;
	bool bConnected = false;
	bool bHasInvokedReady = false;
	bool bVersionChecked = false;
	bool bVersionHalted = false;
	float SendRate = 10.0f;

	std::unordered_map<int, std::string> ClientNoToDeviceId;
	std::unordered_map<std::string, int> DeviceIdToClientNo;
	std::unordered_map<int, bool> ClientNoToStealth;
	std::map<int, Wire::ClientTransformData> PendingClients; // in a room pose, device id mapping unknown yet
	std::set<int> KnownConnected;                            // announced via OnAvatarConnected

	// Local pose policy.
	bool bHasLastPoseSignature = false;
	uint64_t LastPoseSignature = 0;
	double LastPoseSentTime = -1.0e9;
	double LastPoseAttemptTime = -1.0e9;
	uint16_t LocalPoseSeq = 0;
	double LastStealthHeartbeat = -1.0e9;

	// Network variables.
	std::map<std::string, std::string> GlobalVariables;
	std::map<int, std::map<std::string, std::string>> ClientVariables;
	std::map<std::string, std::string> LastSentGlobal;
	std::map<ClientVarKey, std::string> LastSentClient;
	std::map<std::string, double> NextAllowedGlobal;
	std::map<ClientVarKey, double> NextAllowedClient;
	std::map<std::string, std::string> PendingGlobal;
	std::map<std::string, double> DueGlobal;
	std::map<ClientVarKey, std::string> PendingClient;
	std::map<ClientVarKey, double> DueClient;
	bool bHasInitialSync = false;
	double ConnectionEstablishedTime = -1.0;
	std::vector<std::pair<std::string, std::string>> PendingSelfClientVariables;
	bool bPendingClearMyClientVariables = false;
	bool bHasClearedClientVariablesOnStart = false;

	// RPC.
	std::deque<PendingRpc> PendingOutRpc;
	std::deque<double> RpcHits;
	int RpcLimitValue = 30;
	double RpcWindow = 1.0;
	double RpcWarnCooldown = 0.5;
	double RpcLastWarnAt = -999.0;

	// Objects.
	std::map<uint32_t, ObjectInfo> Objects;

	// Moving floors (game thread only).
	MovingFloorRegistry MovingFloors;

	// Offline mode (game thread only).
	bool bOfflineConnectPending = false;
	std::deque<LoopbackRpc> OfflineLoopback;
};

} // namespace Core
} // namespace StylyNetSync
