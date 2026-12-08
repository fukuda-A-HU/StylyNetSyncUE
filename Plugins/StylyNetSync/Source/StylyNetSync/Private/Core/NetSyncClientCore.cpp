// NetSyncClientCore.cpp
// Part of the STYLY-NetSync Unreal Engine port. Ported from STYLY-NetSync (Apache-2.0):
// NetSyncManager.cs, ConnectionManager.cs, MessageProcessor.cs, RPCManager.cs,
// NetworkVariableManager.cs, ObjectSyncManager.cs, TransformSyncManager.cs.
// See NetSyncClientCore.h for the overview and the threading model.

#include "NetSyncClientCore.h"

#include "NetSyncJson.h"

#include <algorithm>
#include <cstring>

namespace StylyNetSync
{
namespace Core
{
namespace
{

// Mirrors of the Unity constants (ConnectionManager.cs / NetworkVariableManager.cs / TransformSyncManager.cs).
constexpr size_t CoreCtrlOutboxMax = 256;
constexpr double CoreCtrlTtlSeconds = 5.0;
constexpr int CoreCtrlDrainBatch = 64;
constexpr int CoreControlSendHwm = 1024;
constexpr int CoreControlReceiveHwm = 1024;
constexpr int CoreTransformSendHwm = 2;
constexpr int CoreSubReceiveHwm = 256;
constexpr int CoreMaxControlReceivePerPump = 256;
constexpr int CoreMaxGlobalVars = 100;
constexpr int CoreMaxClientVars = 100;
constexpr int CoreMaxVarNameLength = 64;
constexpr int CoreMaxVarValueLength = 1024;
constexpr double CoreNvDebounceInterval = 0.1;
constexpr double CoreHeartbeatInterval = 1.0;
constexpr double CoreStealthHeartbeatInterval = 1.0;
constexpr float CoreMinSendRate = 0.5f;
constexpr float CoreMaxSendRate = 60.0f;
constexpr char CoreSystemRpcPrefix[] = "@system:";

// Length in UTF-16 code units of a UTF-8 string (what C# string.Length counts).
size_t CoreUtf16Length(const std::string& Text)
{
	size_t Count = 0;
	for (const char C : Text)
	{
		const unsigned char U = static_cast<unsigned char>(C);
		if ((U & 0xC0u) == 0x80u)
		{
			continue; // continuation byte
		}
		Count += (U >= 0xF0u) ? 2u : 1u;
	}
	return Count;
}

bool CoreTopicEquals(const Net::Frame& Topic, const std::string& Expected)
{
	return Topic.size() == Expected.size() && (Expected.empty() || std::memcmp(Topic.data(), Expected.data(), Expected.size()) == 0);
}

Net::Multipart CoreMakeMessage(const std::string& RoomId, const std::vector<uint8_t>& Payload)
{
	Net::Multipart Parts(2);
	Parts[0].assign(RoomId.begin(), RoomId.end());
	Parts[1] = Payload;
	return Parts;
}

std::string CoreVersionString(int Major, int Minor, int Patch)
{
	return std::to_string(Major) + "." + std::to_string(Minor) + "." + std::to_string(Patch);
}

} // namespace

// ===========================================================================================
// Construction / logging / lifecycle
// ===========================================================================================

NetSyncClientCore::NetSyncClientCore(Net::StreamSocketFactory InSocketFactory) : SocketFactory(std::move(InSocketFactory))
{
	MovingFloors.SetWarnCallback([this](const std::string& Message) { LogMessage(Net::LogWarning, Message); });
}

NetSyncClientCore::~NetSyncClientCore()
{
	Stop();
}

void NetSyncClientCore::SetLogCallback(Net::LogCallback Callback)
{
	std::lock_guard<std::mutex> Lock(LogMutex);
	LogCallbackFn = std::move(Callback);
}

void NetSyncClientCore::LogMessage(int Level, const std::string& Text) const
{
	Net::LogCallback Callback;
	{
		std::lock_guard<std::mutex> Lock(LogMutex);
		Callback = LogCallbackFn;
	}
	if (Callback)
	{
		Callback(Level, Text);
	}
}

bool NetSyncClientCore::Start(const NetSyncClientConfig& InConfig)
{
	if (InConfig.RoomId.empty() || InConfig.DeviceId.empty())
	{
		LogMessage(Net::LogError, "[NetSyncCore] Start failed: RoomId and DeviceId must not be empty");
		return false;
	}
	{
		std::lock_guard<std::mutex> Lock(SharedMutex);
		if (bRunning)
		{
			return false;
		}
		Config = InConfig;
		Config.TransformSendRate = (std::min)((std::max)(Config.TransformSendRate, CoreMinSendRate), CoreMaxSendRate);
		bRunning = true;
		// Offline mode never creates sockets: the pump sees a disabled network.
		bNetworkEnabled = !Config.bOfflineMode;
		ClearOutgoingLocked();
		BumpEpochLocked();
	}
	{
		std::lock_guard<std::mutex> Lock(InboundMutex);
		Inbound.clear();
	}

	// Reset the game thread state.
	bOfflineConnectPending = Config.bOfflineMode;
	OfflineLoopback.clear();
	MovingFloors.ClearClientStates(true);
	ClientNo = 0;
	bConnected = false;
	bHasInvokedReady = false;
	bVersionChecked = false;
	bVersionHalted = false;
	SendRate = Config.TransformSendRate;
	ClientNoToDeviceId.clear();
	DeviceIdToClientNo.clear();
	ClientNoToStealth.clear();
	PendingClients.clear();
	KnownConnected.clear();
	bHasLastPoseSignature = false;
	LastPoseSignature = 0;
	LastPoseSentTime = -1.0e9;
	LastPoseAttemptTime = -1.0e9;
	LocalPoseSeq = 0;
	LastStealthHeartbeat = -1.0e9;
	GlobalVariables.clear();
	ClientVariables.clear();
	ClearNvPendingSends();
	bHasInitialSync = false;
	ConnectionEstablishedTime = -1.0;
	PendingSelfClientVariables.clear();
	bPendingClearMyClientVariables = false;
	bHasClearedClientVariablesOnStart = false;
	PendingOutRpc.clear();
	RpcHits.clear();
	RpcLimitValue = Config.RpcLimit;
	RpcWindow = (std::max)(0.01, Config.RpcWindowSeconds);
	RpcWarnCooldown = (std::max)(0.0, Config.RpcWarnCooldownSeconds);
	RpcLastWarnAt = -999.0;
	for (std::map<uint32_t, ObjectInfo>::iterator It = Objects.begin(); It != Objects.end(); ++It)
	{
		It->second = ObjectInfo();
	}

	Stats.MessagesReceived = 0;
	Stats.DecodeErrors = 0;
	Stats.RoomPoseFramesReceived = 0;
	Stats.RoomPoseFramesDropped = 0;
	Stats.RoomPosesDelivered = 0;
	Stats.PosesSent = 0;
	Stats.ControlSent = 0;
	Stats.ControlQueueDrops = 0;
	Stats.ControlExpired = 0;
	Stats.WouldBlockCount = 0;
	Stats.ForcedReconnects = 0;
	Stats.RpcRateLimited = 0;

	StealthMode.store(Config.bStealthMode);
	ControlReady.store(false);
	RunningFlag.store(true);
	LogMessage(Net::LogInfo, "[NetSyncCore] Started: room=" + Config.RoomId + " server=" + Config.ServerHost + " ports=" +
		std::to_string(Config.ControlPort) + "/" + std::to_string(Config.TransformPort) + "/" + std::to_string(Config.PubPort) +
		(Config.bStealthMode ? " (stealth)" : "") + (Config.bOfflineMode ? " (offline)" : ""));
	return true;
}

void NetSyncClientCore::Stop()
{
	{
		std::lock_guard<std::mutex> Lock(SharedMutex);
		bRunning = false;
		bNetworkEnabled = false;
		ClearOutgoingLocked();
		BumpEpochLocked();
	}
	RunningFlag.store(false);
	ControlReady.store(false);
	{
		std::lock_guard<std::mutex> PumpLock(PumpMutex);
		DestroySockets();
		ResetPumpState();
		PumpEpoch = DesiredEpoch.load();
	}
	{
		std::lock_guard<std::mutex> Lock(InboundMutex);
		Inbound.clear();
	}
	bConnected = false;
	bOfflineConnectPending = false;
	OfflineLoopback.clear();
}

bool NetSyncClientCore::IsRunning() const
{
	return RunningFlag.load();
}

std::string NetSyncClientCore::GetRoomId() const
{
	std::lock_guard<std::mutex> Lock(SharedMutex);
	return Config.RoomId;
}

NetSyncStats NetSyncClientCore::GetStats() const
{
	NetSyncStats Result;
	Result.MessagesReceived = Stats.MessagesReceived.load();
	Result.DecodeErrors = Stats.DecodeErrors.load();
	Result.RoomPoseFramesReceived = Stats.RoomPoseFramesReceived.load();
	Result.RoomPoseFramesDropped = Stats.RoomPoseFramesDropped.load();
	Result.RoomPosesDelivered = Stats.RoomPosesDelivered.load();
	Result.PosesSent = Stats.PosesSent.load();
	Result.ControlSent = Stats.ControlSent.load();
	Result.ControlQueueDrops = Stats.ControlQueueDrops.load();
	Result.ControlExpired = Stats.ControlExpired.load();
	Result.WouldBlockCount = Stats.WouldBlockCount.load();
	Result.ForcedReconnects = Stats.ForcedReconnects.load();
	Result.RpcRateLimited = Stats.RpcRateLimited.load();
	return Result;
}

// ===========================================================================================
// Shared queues (thread safe)
// ===========================================================================================

void NetSyncClientCore::BumpEpochLocked()
{
	DesiredEpoch.fetch_add(1u);
}

void NetSyncClientCore::ClearOutgoingLocked()
{
	CtrlOutbox.clear();
	LatestTransform.reset();
	LatestObjects.clear();
}

bool NetSyncClientCore::EnqueueControl(std::vector<uint8_t>&& Payload)
{
	if (!RunningFlag.load() || !ControlReady.load())
	{
		return false;
	}
	bool bFull = false;
	{
		std::lock_guard<std::mutex> Lock(SharedMutex);
		if (!bRunning || !bNetworkEnabled)
		{
			return false;
		}
		if (CtrlOutbox.size() >= CoreCtrlOutboxMax)
		{
			bFull = true;
		}
		else
		{
			OutPacket Packet;
			Packet.RoomId = Config.RoomId;
			Packet.Payload = std::move(Payload);
			Packet.EnqueuedAt = Now();
			CtrlOutbox.push_back(std::move(Packet));
			return true;
		}
	}
	if (bFull)
	{
		++Stats.ControlQueueDrops;
		const double Time = Now();
		if (Time - CtrlFullWarnTime.load() > 5.0)
		{
			CtrlFullWarnTime.store(Time);
			// Logged outside the lock: the callback must not run while SharedMutex is held.
			LogMessage(Net::LogWarning, "[NetSyncCore] Control outbox full (" + std::to_string(CoreCtrlOutboxMax) + "), dropping message");
		}
	}
	return false;
}

void NetSyncClientCore::SetLatestTransform(std::vector<uint8_t>&& Payload)
{
	std::lock_guard<std::mutex> Lock(SharedMutex);
	if (!bRunning || !bNetworkEnabled)
	{
		return;
	}
	OutPacket Packet;
	Packet.RoomId = Config.RoomId;
	Packet.Payload = std::move(Payload);
	Packet.EnqueuedAt = Now();
	LatestTransform = std::move(Packet);
}

void NetSyncClientCore::SetLatestObjectTransform(uint32_t ObjectId, std::vector<uint8_t>&& Payload)
{
	if (ObjectId == 0u)
	{
		return;
	}
	std::lock_guard<std::mutex> Lock(SharedMutex);
	if (!bRunning || !bNetworkEnabled)
	{
		return;
	}
	OutPacket Packet;
	Packet.RoomId = Config.RoomId;
	Packet.Payload = std::move(Payload);
	Packet.EnqueuedAt = Now();
	LatestObjects[ObjectId] = std::move(Packet);
}

void NetSyncClientCore::PushInbound(InboundItem&& Item)
{
	std::lock_guard<std::mutex> Lock(InboundMutex);
	if (Item.Kind == InboundKind::RoomPose || Item.Kind == InboundKind::RoomObjects)
	{
		// Latest-wins: replace a not yet processed snapshot of the same kind in place.
		for (InboundItem& Existing : Inbound)
		{
			if (Existing.Kind == Item.Kind && Existing.Epoch == Item.Epoch)
			{
				Existing = std::move(Item);
				if (Existing.Kind == InboundKind::RoomPose)
				{
					++Stats.RoomPoseFramesDropped;
				}
				return;
			}
		}
	}
	Inbound.push_back(std::move(Item));
}

// ===========================================================================================
// Network thread
// ===========================================================================================

void NetSyncClientCore::DestroySockets()
{
	if (ControlSocket)
	{
		ControlSocket->Close();
	}
	if (TransformSocket)
	{
		TransformSocket->Close();
	}
	if (SubSocket)
	{
		SubSocket->Close();
	}
	ControlSocket.reset();
	TransformSocket.reset();
	SubSocket.reset();
}

void NetSyncClientCore::ResetPumpState()
{
	LastHelloGeneration = 0xFFFFFFFFu;
	bSessionActive = false;
	bPumpAllReady = false;
	PendingControl.reset();
	LastInboundTime = 0.0;
	ControlReady.store(false);
}

void NetSyncClientCore::RebuildSockets()
{
	Net::ZmtpOptions ControlOptions;
	ControlOptions.SendHwm = static_cast<size_t>(CoreControlSendHwm);
	ControlOptions.ReceiveHwm = static_cast<size_t>(CoreControlReceiveHwm);
	ControlOptions.ClearSendQueueOnDisconnect = true;

	Net::ZmtpOptions TransformOptions;
	TransformOptions.SendHwm = static_cast<size_t>(CoreTransformSendHwm);
	TransformOptions.ReceiveHwm = 16;
	TransformOptions.ClearSendQueueOnDisconnect = true;

	// Unity uses a receive HWM of 2 for SUB with ZeroMQ drop semantics. ZmtpSocket applies back pressure
	// to TCP instead, so a larger HWM is used and "latest wins" is done in ReceiveIncoming.
	Net::ZmtpOptions SubOptions;
	SubOptions.SendHwm = 16;
	SubOptions.ReceiveHwm = static_cast<size_t>(CoreSubReceiveHwm);
	SubOptions.ClearSendQueueOnDisconnect = true;

	ControlSocket.reset(new Net::ZmtpSocket(Net::ZmtpSocketType::Dealer, SocketFactory, ControlOptions));
	TransformSocket.reset(new Net::ZmtpSocket(Net::ZmtpSocketType::Dealer, SocketFactory, TransformOptions));
	SubSocket.reset(new Net::ZmtpSocket(Net::ZmtpSocketType::Sub, SocketFactory, SubOptions));
	ControlSocket->SetLogCallback([this](int Level, const std::string& Text) { LogMessage(Level, "[zmtp/control] " + Text); });
	TransformSocket->SetLogCallback([this](int Level, const std::string& Text) { LogMessage(Level, "[zmtp/transform] " + Text); });
	SubSocket->SetLogCallback([this](int Level, const std::string& Text) { LogMessage(Level, "[zmtp/sub] " + Text); });

	PumpRoomTopic = PumpConfig.RoomId;
	PumpObjectTopic = PumpConfig.RoomId + std::string("\0obj", 4);
	SubSocket->Subscribe(PumpRoomTopic);
	ControlSocket->Connect(PumpConfig.ServerHost, PumpConfig.ControlPort);
	TransformSocket->Connect(PumpConfig.ServerHost, PumpConfig.TransformPort);
	SubSocket->Connect(PumpConfig.ServerHost, PumpConfig.PubPort);
}

bool NetSyncClientCore::SendHelloFromPump()
{
	std::vector<uint8_t> Bytes;
	Wire::SerializeClientHello(Bytes, PumpConfig.DeviceId, StealthMode.load());
	return ControlSocket->SendMultipart(CoreMakeMessage(PumpRoomTopic, Bytes));
}

bool NetSyncClientCore::PumpNetwork(double NowSeconds)
{
	std::lock_guard<std::mutex> PumpLock(PumpMutex);
	PumpNow = NowSeconds;
	CurrentTime.store(NowSeconds);

	const uint32_t Epoch = DesiredEpoch.load();
	if (Epoch != PumpEpoch)
	{
		bool bRun = false;
		bool bEnabled = false;
		{
			std::lock_guard<std::mutex> Lock(SharedMutex);
			bRun = bRunning;
			bEnabled = bNetworkEnabled;
			PumpConfig = Config;
		}
		DestroySockets();
		ResetPumpState();
		PumpEpoch = Epoch;
		if (bRun && bEnabled)
		{
			RebuildSockets();
		}
	}
	if (!ControlSocket || !TransformSocket || !SubSocket)
	{
		return false;
	}

	bool bDidWork = false;
	ControlSocket->Poll();
	TransformSocket->Poll();
	SubSocket->Poll();

	const bool bControlReady = ControlSocket->IsReady();
	ControlReady.store(bControlReady);

	// Session tracking: one session per control connection (HELLO is re-sent after every re-handshake).
	if (bSessionActive && (!bControlReady || ControlSocket->Generation() != LastHelloGeneration))
	{
		bSessionActive = false;
		PendingControl.reset();
		{
			std::lock_guard<std::mutex> Lock(SharedMutex);
			LatestTransform.reset();
			LatestObjects.clear();
		}
		{
			std::lock_guard<std::mutex> Lock(InboundMutex);
			// Room snapshots of the dead session must not be applied to the next one.
			for (std::deque<InboundItem>::iterator It = Inbound.begin(); It != Inbound.end();)
			{
				if (It->Kind == InboundKind::RoomPose || It->Kind == InboundKind::RoomObjects)
				{
					It = Inbound.erase(It);
				}
				else
				{
					++It;
				}
			}
		}
		InboundItem Lost;
		Lost.Kind = InboundKind::SessionLost;
		Lost.Epoch = PumpEpoch;
		Lost.ReceiveTime = NowSeconds;
		PushInbound(std::move(Lost));
		LastInboundTime = 0.0;
		bDidWork = true;
	}
	if (!bSessionActive && bControlReady)
	{
		if (SendHelloFromPump())
		{
			bSessionActive = true;
			LastHelloGeneration = ControlSocket->Generation();
			InboundItem Started;
			Started.Kind = InboundKind::SessionStarted;
			Started.Epoch = PumpEpoch;
			Started.ReceiveTime = NowSeconds;
			PushInbound(std::move(Started));
			LogMessage(Net::LogInfo, "[NetSyncCore] HELLO sent (control generation " + std::to_string(LastHelloGeneration) + ")");
			bDidWork = true;
		}
	}

	const bool bAllReady = bControlReady && TransformSocket->IsReady() && SubSocket->IsReady();
	if (bAllReady != bPumpAllReady)
	{
		bPumpAllReady = bAllReady;
		if (!bAllReady)
		{
			std::lock_guard<std::mutex> Lock(SharedMutex);
			LatestTransform.reset();
			LatestObjects.clear();
		}
		InboundItem Changed;
		Changed.Kind = InboundKind::ConnectionChanged;
		Changed.Epoch = PumpEpoch;
		Changed.ReceiveTime = NowSeconds;
		Changed.bFlag = bAllReady;
		PushInbound(std::move(Changed));
		bDidWork = true;
	}

	if (FlushOutgoing())
	{
		bDidWork = true;
	}
	// Write what was just queued without waiting for the next pass.
	ControlSocket->Poll();
	TransformSocket->Poll();
	SubSocket->Poll();

	if (ReceiveIncoming(NowSeconds))
	{
		bDidWork = true;
	}
	HandleSilence(NowSeconds);
	return bDidWork;
}

bool NetSyncClientCore::FlushOutgoing()
{
	if (!bSessionActive)
	{
		return false;
	}
	bool bDidWork = false;

	// 1. Control lane first (RPC, variables, ownership, hello): FIFO with TTL.
	int Sent = 0;
	while (Sent < CoreCtrlDrainBatch)
	{
		if (!PendingControl)
		{
			std::lock_guard<std::mutex> Lock(SharedMutex);
			if (CtrlOutbox.empty())
			{
				break;
			}
			PendingControl = std::move(CtrlOutbox.front());
			CtrlOutbox.pop_front();
		}
		if (PumpNow - PendingControl->EnqueuedAt > CoreCtrlTtlSeconds)
		{
			++Stats.ControlExpired;
			LogMessage(Net::LogWarning, "[NetSyncCore] Control packet expired (TTL exceeded)");
			PendingControl.reset();
			continue;
		}
		if (PendingControl->RoomId != PumpRoomTopic)
		{
			PendingControl.reset(); // Queued for a previous room.
			continue;
		}
		if (ControlSocket->SendMultipart(CoreMakeMessage(PendingControl->RoomId, PendingControl->Payload)))
		{
			PendingControl.reset();
			++Sent;
			++Stats.ControlSent;
			bDidWork = true;
		}
		else
		{
			++Stats.WouldBlockCount;
			break;
		}
	}

	// 2. Transform lane: latest avatar pose, then latest pose of each owned object (latest-wins slots).
	if (TransformSocket->IsReady())
	{
		std::optional<OutPacket> Packet;
		std::map<uint32_t, OutPacket> ObjectPackets;
		{
			std::lock_guard<std::mutex> Lock(SharedMutex);
			if (LatestTransform)
			{
				Packet = std::move(LatestTransform);
				LatestTransform.reset();
			}
			ObjectPackets.swap(LatestObjects);
		}
		if (Packet)
		{
			if (Packet->RoomId != PumpRoomTopic)
			{
				// Stale room, drop.
			}
			else if (TransformSocket->SendMultipart(CoreMakeMessage(Packet->RoomId, Packet->Payload)))
			{
				bDidWork = true;
			}
			else
			{
				++Stats.WouldBlockCount;
				std::lock_guard<std::mutex> Lock(SharedMutex);
				if (!LatestTransform)
				{
					LatestTransform = std::move(Packet);
				}
			}
		}
		for (std::map<uint32_t, OutPacket>::iterator It = ObjectPackets.begin(); It != ObjectPackets.end(); ++It)
		{
			if (It->second.RoomId != PumpRoomTopic)
			{
				continue;
			}
			if (TransformSocket->SendMultipart(CoreMakeMessage(It->second.RoomId, It->second.Payload)))
			{
				bDidWork = true;
				continue;
			}
			// Back pressure: keep this and all remaining packets unless a newer one replaced them.
			++Stats.WouldBlockCount;
			std::lock_guard<std::mutex> Lock(SharedMutex);
			for (; It != ObjectPackets.end(); ++It)
			{
				if (LatestObjects.find(It->first) == LatestObjects.end())
				{
					LatestObjects[It->first] = std::move(It->second);
				}
			}
			break;
		}
	}
	return bDidWork;
}

bool NetSyncClientCore::ReceiveIncoming(double NowSeconds)
{
	bool bDidWork = false;

	// SUB: keep only the latest avatar payload and the latest object payload (Unity ConnectionManager).
	Net::Multipart Parts;
	Net::Frame LastAvatar;
	Net::Frame LastObject;
	bool bGotAvatar = false;
	bool bGotObject = false;
	uint64_t AvatarFrames = 0;
	while (SubSocket->TryReceiveMultipart(Parts))
	{
		bDidWork = true;
		if (Parts.size() < 2)
		{
			continue;
		}
		// Strict routing: avatar = exactly the room id, object = exactly room id + "\0obj".
		if (CoreTopicEquals(Parts[0], PumpRoomTopic))
		{
			LastAvatar = std::move(Parts[1]);
			bGotAvatar = true;
			++AvatarFrames;
		}
		else if (CoreTopicEquals(Parts[0], PumpObjectTopic))
		{
			LastObject = std::move(Parts[1]);
			bGotObject = true;
		}
	}
	if (bGotAvatar)
	{
		Stats.RoomPoseFramesReceived += AvatarFrames;
		if (AvatarFrames > 1)
		{
			Stats.RoomPoseFramesDropped += AvatarFrames - 1;
		}
		HandleDecodedPayload(LastAvatar.data(), LastAvatar.size(), NowSeconds);
	}
	if (bGotObject)
	{
		HandleDecodedPayload(LastObject.data(), LastObject.size(), NowSeconds);
	}

	// Control DEALER: [roomId, payload]; only our room.
	int Count = 0;
	while (Count < CoreMaxControlReceivePerPump && ControlSocket->TryReceiveMultipart(Parts))
	{
		++Count;
		bDidWork = true;
		if (Parts.size() < 2)
		{
			continue;
		}
		if (CoreTopicEquals(Parts[0], PumpRoomTopic))
		{
			HandleDecodedPayload(Parts[1].data(), Parts[1].size(), NowSeconds);
		}
	}

	if (bDidWork)
	{
		LastInboundTime = NowSeconds;
	}
	return bDidWork;
}

void NetSyncClientCore::HandleDecodedPayload(const uint8_t* Data, size_t Size, double NowSeconds)
{
	InboundItem Item;
	std::string ErrorText;
	if (!Wire::Deserialize(Data, Size, Item.Msg, &ErrorText))
	{
		++Stats.DecodeErrors;
		LogMessage(Net::LogWarning, "[NetSyncCore] Message decode error: " + ErrorText);
		return;
	}
	if (PumpConfig.bLogNetworkTraffic)
	{
		LogMessage(Net::LogDebug, "[NetSyncCore] rx message type " + std::to_string(static_cast<int>(Item.Msg.MessageType)));
	}
	switch (Item.Msg.Kind)
	{
	case Wire::MessageKind::RoomPose:
		Item.Kind = InboundKind::RoomPose;
		break;
	case Wire::MessageKind::Rpc:
		Item.Kind = InboundKind::Rpc;
		if (!DecodeJsonStringArray(Item.Msg.Rpc.ArgumentsJson, Item.RpcArgs))
		{
			++Stats.DecodeErrors;
			LogMessage(Net::LogWarning, "[NetSyncCore] RPC arguments are not a JSON string array, dropped: " + Item.Msg.Rpc.FunctionName);
			return;
		}
		break;
	case Wire::MessageKind::DeviceIdMapping:
		Item.Kind = InboundKind::DeviceIdMapping;
		break;
	case Wire::MessageKind::GlobalVarSync:
		Item.Kind = InboundKind::GlobalVarSync;
		break;
	case Wire::MessageKind::ClientVarSync:
		Item.Kind = InboundKind::ClientVarSync;
		break;
	case Wire::MessageKind::RoomObjects:
		Item.Kind = InboundKind::RoomObjects;
		break;
	case Wire::MessageKind::ObjectOwnershipChanged:
		Item.Kind = InboundKind::OwnershipChanged;
		break;
	case Wire::MessageKind::ObjectOwnershipRejected:
		Item.Kind = InboundKind::OwnershipRejected;
		break;
	default:
		return; // Client-originated message kinds are not expected here.
	}
	Item.Epoch = PumpEpoch;
	Item.ReceiveTime = NowSeconds;
	++Stats.MessagesReceived;
	PushInbound(std::move(Item));
}

void NetSyncClientCore::HandleSilence(double NowSeconds)
{
	if (PumpConfig.ServerSilenceTimeoutSeconds <= 0.0 || LastInboundTime <= 0.0)
	{
		return;
	}
	if (NowSeconds - LastInboundTime <= PumpConfig.ServerSilenceTimeoutSeconds)
	{
		return;
	}
	LogMessage(Net::LogWarning, "[NetSyncCore] Server silent for " + std::to_string(PumpConfig.ServerSilenceTimeoutSeconds) + " s, rebuilding sockets");
	++Stats.ForcedReconnects;
	if (bSessionActive)
	{
		InboundItem Lost;
		Lost.Kind = InboundKind::SessionLost;
		Lost.Epoch = PumpEpoch;
		Lost.ReceiveTime = NowSeconds;
		PushInbound(std::move(Lost));
	}
	if (bPumpAllReady)
	{
		InboundItem Changed;
		Changed.Kind = InboundKind::ConnectionChanged;
		Changed.Epoch = PumpEpoch;
		Changed.ReceiveTime = NowSeconds;
		Changed.bFlag = false;
		PushInbound(std::move(Changed));
	}
	{
		std::lock_guard<std::mutex> Lock(SharedMutex);
		LatestTransform.reset();
		LatestObjects.clear();
	}
	DestroySockets();
	ResetPumpState();
	RebuildSockets();
}

// ===========================================================================================
// Game thread: Tick and inbound processing
// ===========================================================================================

void NetSyncClientCore::Tick(double NowSeconds)
{
	CurrentTime.store(NowSeconds);
	if (!RunningFlag.load())
	{
		return;
	}
	if (bOfflineConnectPending)
	{
		OfflineConnect(NowSeconds);
	}
	DrainOfflineLoopback();
	DrainInbound(NowSeconds);
	CheckInitialSyncTimeout(NowSeconds);
	if (bPendingClearMyClientVariables && ClientNo > 0 && ClearMyClientVariablesNow())
	{
		PendingSelfClientVariables.clear();
		bPendingClearMyClientVariables = false;
		if (Config.bClearClientVariablesOnStart)
		{
			bHasClearedClientVariablesOnStart = true;
		}
	}
	TickNetworkVariables(NowSeconds);
	FlushPendingRpc(NowSeconds);
	SendStealthHeartbeat(NowSeconds);
	CheckReady();
}

void NetSyncClientCore::DrainInbound(double NowSeconds)
{
	std::deque<InboundItem> Local;
	{
		std::lock_guard<std::mutex> Lock(InboundMutex);
		Local.swap(Inbound);
	}
	for (InboundItem& Item : Local)
	{
		// Callbacks may switch rooms; drop everything that belongs to an older epoch.
		if (Item.Epoch != DesiredEpoch.load() || !RunningFlag.load())
		{
			continue;
		}
		switch (Item.Kind)
		{
		case InboundKind::SessionStarted:
			ConnectionEstablishedTime = NowSeconds;
			bVersionChecked = false;
			bHasLastPoseSignature = false;
			LastStealthHeartbeat = -1.0e9;
			break;
		case InboundKind::SessionLost:
			ResetSession();
			break;
		case InboundKind::ConnectionChanged:
			SetConnected(Item.bFlag);
			break;
		case InboundKind::RoomPose:
			ProcessRoomPose(Item);
			break;
		case InboundKind::Rpc:
			ProcessRpc(Item);
			break;
		case InboundKind::DeviceIdMapping:
			ProcessDeviceIdMapping(Item.Msg.DeviceIdMapping);
			break;
		case InboundKind::GlobalVarSync:
			ProcessGlobalVarSync(Item.Msg.GlobalVarSync);
			break;
		case InboundKind::ClientVarSync:
			ProcessClientVarSync(Item.Msg.ClientVarSync);
			break;
		case InboundKind::RoomObjects:
			ProcessRoomObjects(Item);
			break;
		case InboundKind::OwnershipChanged:
			ProcessOwnershipChanged(Item.Msg.OwnershipChanged);
			break;
		case InboundKind::OwnershipRejected:
			ProcessOwnershipRejected(Item.Msg.OwnershipRejected);
			break;
		}
	}
	AnnouncePendingClients();
}

void NetSyncClientCore::SetConnected(bool bNewConnected)
{
	if (bConnected == bNewConnected)
	{
		return;
	}
	bConnected = bNewConnected;
	if (Callbacks.OnConnectionStateChanged)
	{
		Callbacks.OnConnectionStateChanged(bNewConnected);
	}
}

void NetSyncClientCore::CheckReady()
{
	if (IsReady() && !bHasInvokedReady)
	{
		bHasInvokedReady = true;
		LogMessage(Net::LogInfo, "[NetSyncCore] Ready (connected, handshaken, network variables synced)");
		if (Callbacks.OnReady)
		{
			Callbacks.OnReady();
		}
	}
}

void NetSyncClientCore::CheckInitialSyncTimeout(double NowSeconds)
{
	if (!bHasInitialSync && ConnectionEstablishedTime >= 0.0 &&
		NowSeconds - ConnectionEstablishedTime >= Config.InitialSyncTimeoutSeconds)
	{
		bHasInitialSync = true;
		LogMessage(Net::LogInfo, "[NetSyncCore] Initial variable sync timeout - ready without variables");
	}
}

// Drops everything that belongs to the server session (control connection). Network variable values are
// kept (like Unity), only the sync / send state is reset.
void NetSyncClientCore::ResetSession()
{
	std::vector<int> Gone(KnownConnected.begin(), KnownConnected.end());
	KnownConnected.clear();
	PendingClients.clear();
	ClientNoToDeviceId.clear();
	DeviceIdToClientNo.clear();
	ClientNoToStealth.clear();
	ClientNo = 0;
	bHasInvokedReady = false;
	bVersionChecked = false;
	bHasInitialSync = false;
	ConnectionEstablishedTime = -1.0;
	ClearNvPendingSends();
	PendingSelfClientVariables.clear();
	bPendingClearMyClientVariables = false;
	bHasLastPoseSignature = false;
	for (std::map<uint32_t, ObjectInfo>::iterator It = Objects.begin(); It != Objects.end(); ++It)
	{
		It->second = ObjectInfo();
	}
	for (const int Gone1 : Gone)
	{
		MovingFloors.RemoveClient(Gone1);
		if (Callbacks.OnAvatarDisconnected)
		{
			Callbacks.OnAvatarDisconnected(Gone1);
		}
	}
}

void NetSyncClientCore::ResetRoomScopedCaches()
{
	GlobalVariables.clear();
	ClientVariables.clear();
	PendingOutRpc.clear();
	MovingFloors.ClearClientStates(true);
}

void NetSyncClientCore::HaltNetworking()
{
	{
		std::lock_guard<std::mutex> Lock(SharedMutex);
		bNetworkEnabled = false;
		ClearOutgoingLocked();
		BumpEpochLocked();
	}
	ControlReady.store(false);
	bVersionHalted = true;
	SetConnected(false);
}

void NetSyncClientCore::ProcessRoomPose(InboundItem& Item)
{
	Wire::RoomTransformData& Room = Item.Msg.RoomPose;
	std::set<int> Alive;
	std::vector<int> Connected;
	RemoteRoomPoseUpdate Update;
	Update.BroadcastTime = Room.BroadcastTime;
	Update.ReceiveTime = Item.ReceiveTime;

	for (Wire::ClientTransformData& Client : Room.Clients)
	{
		if (Client.ClientNo == ClientNo)
		{
			continue; // Skip the local avatar by client number.
		}
		Client.RelayBroadcastTime = Room.BroadcastTime;
		Alive.insert(Client.ClientNo);
		const std::unordered_map<int, std::string>::const_iterator Mapping = ClientNoToDeviceId.find(Client.ClientNo);
		if (Mapping == ClientNoToDeviceId.end())
		{
			PendingClients[Client.ClientNo] = Client; // Waiting for the device id mapping.
			continue;
		}
		Client.DeviceId = Mapping->second;
		if (KnownConnected.insert(Client.ClientNo).second)
		{
			Connected.push_back(Client.ClientNo);
		}
		PendingClients.erase(Client.ClientNo);
		Update.Clients.push_back(std::move(Client));
	}

	// Pending entries that vanished from the room never become avatars.
	for (std::map<int, Wire::ClientTransformData>::iterator It = PendingClients.begin(); It != PendingClients.end();)
	{
		if (Alive.find(It->first) == Alive.end())
		{
			It = PendingClients.erase(It);
		}
		else
		{
			++It;
		}
	}

	std::vector<int> Disconnected;
	for (const int Known : KnownConnected)
	{
		if (Alive.find(Known) == Alive.end())
		{
			Disconnected.push_back(Known);
		}
	}
	for (const int Gone : Disconnected)
	{
		KnownConnected.erase(Gone);
		MovingFloors.RemoveClient(Gone);
	}

	++Stats.RoomPosesDelivered;
	if (Callbacks.OnAvatarConnected)
	{
		for (const int NewClient : Connected)
		{
			Callbacks.OnAvatarConnected(NewClient);
		}
	}
	if (Callbacks.OnRoomPoseUpdate)
	{
		Callbacks.OnRoomPoseUpdate(Update);
	}
	if (Callbacks.OnAvatarDisconnected)
	{
		for (const int Gone : Disconnected)
		{
			Callbacks.OnAvatarDisconnected(Gone);
		}
	}
}

void NetSyncClientCore::AnnouncePendingClients()
{
	if (PendingClients.empty())
	{
		return;
	}
	std::vector<int> Connected;
	for (std::map<int, Wire::ClientTransformData>::iterator It = PendingClients.begin(); It != PendingClients.end();)
	{
		if (ClientNoToDeviceId.find(It->first) != ClientNoToDeviceId.end())
		{
			if (KnownConnected.insert(It->first).second)
			{
				Connected.push_back(It->first);
			}
			It = PendingClients.erase(It);
		}
		else
		{
			++It;
		}
	}
	if (Callbacks.OnAvatarConnected)
	{
		for (const int NewClient : Connected)
		{
			Callbacks.OnAvatarConnected(NewClient);
		}
	}
}

void NetSyncClientCore::SetLocalClientNo(int NewClientNo)
{
	const bool bChanged = ClientNo != NewClientNo;
	ClientNo = NewClientNo;
	KnownConnected.erase(NewClientNo);
	PendingClients.erase(NewClientNo);
	if (bChanged)
	{
		LogMessage(Net::LogInfo, "[NetSyncCore] Local client number assigned: " + std::to_string(NewClientNo));
		if (Callbacks.OnLocalClientNoAssigned)
		{
			Callbacks.OnLocalClientNoAssigned(NewClientNo);
		}
	}
	FlushPendingSelfOperations();
}

void NetSyncClientCore::FlushPendingSelfOperations()
{
	if (ClientNo <= 0)
	{
		return;
	}
	if (Config.bClearClientVariablesOnStart && !bHasClearedClientVariablesOnStart)
	{
		bPendingClearMyClientVariables = true;
	}
	if (bPendingClearMyClientVariables && ClearMyClientVariablesNow())
	{
		PendingSelfClientVariables.clear();
		bPendingClearMyClientVariables = false;
		if (Config.bClearClientVariablesOnStart)
		{
			bHasClearedClientVariablesOnStart = true;
		}
	}
	if (!bPendingClearMyClientVariables)
	{
		const std::vector<std::pair<std::string, std::string>> Pending = std::move(PendingSelfClientVariables);
		PendingSelfClientVariables.clear();
		for (const std::pair<std::string, std::string>& Entry : Pending)
		{
			SetClientVariable(Entry.first, Entry.second, ClientNo);
		}
	}
}

void NetSyncClientCore::ProcessDeviceIdMapping(const Wire::DeviceIdMappingData& Data)
{
	// Version compatibility is checked on the first mapping of a session.
	if (!bVersionChecked)
	{
		bVersionChecked = true;
		if (!Wire::IsVersionCompatible(Config.ClientVersion, Data.ServerVersionMajor, Data.ServerVersionMinor, Data.ServerVersionPatch))
		{
			int ClientMajor = 0;
			int ClientMinor = 0;
			int ClientPatch = 0;
			Wire::ParseVersion(Config.ClientVersion, ClientMajor, ClientMinor, ClientPatch);
			const std::string ServerVersion = CoreVersionString(Data.ServerVersionMajor, Data.ServerVersionMinor, Data.ServerVersionPatch);
			const std::string ClientVersionText = CoreVersionString(ClientMajor, ClientMinor, ClientPatch);
			LogMessage(Net::LogError, "[NetSyncCore] Version mismatch! Server: " + ServerVersion + ", Client: " + ClientVersionText +
				". Major and minor versions must match. Disconnecting.");
			if (Callbacks.OnVersionMismatch)
			{
				Callbacks.OnVersionMismatch(ServerVersion, ClientVersionText);
			}
			HaltNetworking();
		}
	}

	ClientNoToDeviceId.clear();
	DeviceIdToClientNo.clear();
	ClientNoToStealth.clear();
	int LocalNo = 0;
	for (const Wire::DeviceIdMapping& Mapping : Data.Mappings)
	{
		ClientNoToDeviceId[Mapping.ClientNo] = Mapping.DeviceId;
		DeviceIdToClientNo[Mapping.DeviceId] = Mapping.ClientNo;
		ClientNoToStealth[Mapping.ClientNo] = Mapping.IsStealthMode;
		if (!Config.DeviceId.empty() && Mapping.DeviceId == Config.DeviceId)
		{
			LocalNo = Mapping.ClientNo;
		}
	}
	if (LocalNo != 0)
	{
		SetLocalClientNo(LocalNo);
	}
}

void NetSyncClientCore::ProcessRpc(InboundItem& Item)
{
	const Wire::RpcMessage& RpcMsg = Item.Msg.Rpc;
	DeliverRpc(RpcMsg.SenderClientNo, RpcMsg.FunctionName, Item.RpcArgs);
}

void NetSyncClientCore::DeliverRpc(int SenderClientNo, const std::string& FunctionName, const std::vector<std::string>& Args)
{
	if (FunctionName.compare(0, sizeof(CoreSystemRpcPrefix) - 1, CoreSystemRpcPrefix) == 0)
	{
		LogMessage(Net::LogDebug, "[NetSyncCore] Unknown system RPC received: " + FunctionName);
		return;
	}
	if (Callbacks.OnRpcReceived)
	{
		Callbacks.OnRpcReceived(SenderClientNo, FunctionName, Args);
	}
}

void NetSyncClientCore::ProcessGlobalVarSync(const Wire::GlobalVarSyncData& Data)
{
	bHasInitialSync = true;
	std::vector<NvEvent> Events;
	for (const Wire::NetworkVariableEntry& Entry : Data.Variables)
	{
		if (Entry.Name.empty())
		{
			continue;
		}
		// Reconcile send-side deduplication with the authoritative value (NetworkVariableManager.cs).
		const std::map<std::string, std::string>::iterator LastSent = LastSentGlobal.find(Entry.Name);
		if (LastSent != LastSentGlobal.end())
		{
			const std::map<std::string, std::string>::iterator Pending = PendingGlobal.find(Entry.Name);
			if (Pending != PendingGlobal.end() && Pending->second == LastSent->second)
			{
				PendingGlobal.erase(Pending);
				DueGlobal.erase(Entry.Name);
			}
			if (LastSent->second != Entry.Value)
			{
				LastSentGlobal.erase(LastSent);
			}
		}
		const std::map<std::string, std::string>::iterator Existing = GlobalVariables.find(Entry.Name);
		if (Existing != GlobalVariables.end() && Existing->second == Entry.Value)
		{
			continue;
		}
		NvEvent Event;
		Event.bGlobal = true;
		Event.Name = Entry.Name;
		if (Existing != GlobalVariables.end())
		{
			Event.OldValue = Existing->second;
		}
		Event.NewValue = Entry.Value;
		GlobalVariables[Entry.Name] = Entry.Value;
		Events.push_back(std::move(Event));
	}
	FireNvEvents(Events);
}

void NetSyncClientCore::ProcessClientVarSync(const Wire::ClientVarSyncData& Data)
{
	// Each included client number is a full authoritative snapshot; missing keys are removed.
	bHasInitialSync = true;
	std::vector<NvEvent> Events;
	for (const Wire::ClientVariables& Snapshot : Data.Clients)
	{
		const int Cno = Snapshot.ClientNo;
		const std::map<std::string, std::string> Old = ClientVariables[Cno];
		std::map<std::string, std::string> Next;
		for (const Wire::NetworkVariableEntry& Entry : Snapshot.Variables)
		{
			if (!Entry.Name.empty())
			{
				Next[Entry.Name] = Entry.Value;
			}
		}
		ClientVariables[Cno] = Next;

		for (const std::pair<const std::string, std::string>& OldEntry : Old)
		{
			if (Next.find(OldEntry.first) != Next.end())
			{
				continue;
			}
			const ClientVarKey Key(Cno, OldEntry.first);
			const std::map<ClientVarKey, std::string>::iterator LastSent = LastSentClient.find(Key);
			if (LastSent != LastSentClient.end())
			{
				const std::map<ClientVarKey, std::string>::iterator Pending = PendingClient.find(Key);
				if (Pending != PendingClient.end() && Pending->second == LastSent->second)
				{
					PendingClient.erase(Pending);
					DueClient.erase(Key);
				}
				LastSentClient.erase(LastSent);
			}
			NvEvent Event;
			Event.bGlobal = false;
			Event.ClientNo = Cno;
			Event.Name = OldEntry.first;
			Event.OldValue = OldEntry.second;
			Events.push_back(std::move(Event));
		}
		for (const std::pair<const std::string, std::string>& NewEntry : Next)
		{
			const ClientVarKey Key(Cno, NewEntry.first);
			LastSentClient[Key] = NewEntry.second;
			const std::map<ClientVarKey, std::string>::iterator Pending = PendingClient.find(Key);
			if (Pending != PendingClient.end() && Pending->second == NewEntry.second)
			{
				PendingClient.erase(Pending);
				DueClient.erase(Key);
			}
			const std::map<std::string, std::string>::const_iterator OldIt = Old.find(NewEntry.first);
			if (OldIt == Old.end() || OldIt->second != NewEntry.second)
			{
				NvEvent Event;
				Event.bGlobal = false;
				Event.ClientNo = Cno;
				Event.Name = NewEntry.first;
				if (OldIt != Old.end())
				{
					Event.OldValue = OldIt->second;
				}
				Event.NewValue = NewEntry.second;
				Events.push_back(std::move(Event));
			}
		}
	}
	FireNvEvents(Events);
}

void NetSyncClientCore::FireNvEvents(const std::vector<NvEvent>& Events)
{
	for (const NvEvent& Event : Events)
	{
		if (Event.bGlobal)
		{
			if (Callbacks.OnGlobalVariableChanged)
			{
				Callbacks.OnGlobalVariableChanged(Event.Name, Event.OldValue, Event.NewValue);
			}
		}
		else
		{
			// NetSyncManager.OnClientVariableChangedHandler: the floor table is updated first, then the public
			// event fires (system variables are NOT hidden from it).
			if (Event.Name == MovingFloorClientVariableName)
			{
				MovingFloors.SetClientFloorId(Event.ClientNo, Event.NewValue);
			}
			if (Callbacks.OnSystemClientVariableChanged && Event.Name.compare(0, sizeof(SystemVariablePrefix) - 1, SystemVariablePrefix) == 0)
			{
				Callbacks.OnSystemClientVariableChanged(Event.ClientNo, Event.Name.substr(sizeof(SystemVariablePrefix) - 1), Event.OldValue,
					Event.NewValue);
			}
			if (Callbacks.OnClientVariableChanged)
			{
				Callbacks.OnClientVariableChanged(Event.ClientNo, Event.Name, Event.OldValue, Event.NewValue);
			}
		}
	}
}

void NetSyncClientCore::ProcessRoomObjects(const InboundItem& Item)
{
	const Wire::RoomObjectsData& Data = Item.Msg.RoomObjects;
	struct OwnerChange
	{
		uint32_t ObjectId;
		int NewOwner;
		int PreviousOwner;
	};
	std::vector<OwnerChange> Changes;
	std::vector<ObjectStateUpdate> Updates;
	for (const Wire::ObjectStateData& State : Data.Objects)
	{
		const std::map<uint32_t, ObjectInfo>::iterator It = Objects.find(State.ObjectId);
		if (It == Objects.end())
		{
			continue;
		}
		const int Previous = It->second.OwnerClientNo;
		It->second.OwnerClientNo = State.OwnerClientNo;
		if (Previous != State.OwnerClientNo)
		{
			Changes.push_back(OwnerChange{State.ObjectId, State.OwnerClientNo, Previous});
		}
		const bool bOwnedByMe = State.OwnerClientNo != 0 && State.OwnerClientNo == ClientNo;
		if (!bOwnedByMe)
		{
			ObjectStateUpdate Update;
			Update.State = State;
			Update.BroadcastTime = Data.BroadcastTime;
			Update.ReceiveTime = Item.ReceiveTime;
			Updates.push_back(std::move(Update));
		}
	}
	if (Callbacks.OnObjectOwnershipChanged)
	{
		for (const OwnerChange& Change : Changes)
		{
			Callbacks.OnObjectOwnershipChanged(Change.ObjectId, Change.NewOwner, Change.PreviousOwner);
		}
	}
	if (Callbacks.OnObjectStateUpdate)
	{
		for (const ObjectStateUpdate& Update : Updates)
		{
			Callbacks.OnObjectStateUpdate(Update);
		}
	}
}

void NetSyncClientCore::ProcessOwnershipChanged(const Wire::OwnershipChangedData& Data)
{
	const std::map<uint32_t, ObjectInfo>::iterator It = Objects.find(Data.ObjectId);
	if (It == Objects.end())
	{
		return;
	}
	It->second.OwnerClientNo = Data.NewOwnerClientNo;
	if (Callbacks.OnObjectOwnershipChanged)
	{
		Callbacks.OnObjectOwnershipChanged(Data.ObjectId, Data.NewOwnerClientNo, Data.PreviousOwnerClientNo);
	}
}

void NetSyncClientCore::ProcessOwnershipRejected(const Wire::OwnershipRejectedData& Data)
{
	LogMessage(Net::LogWarning, "[NetSyncCore] Ownership rejected: object " + std::to_string(Data.ObjectId) + " (owner=" +
		std::to_string(Data.CurrentOwnerClientNo) + ", reason=" + std::to_string(static_cast<int>(Data.ReasonCode)) + ")");
	if (Callbacks.OnObjectOwnershipRejected)
	{
		Callbacks.OnObjectOwnershipRejected(Data.ObjectId, Data.CurrentOwnerClientNo, Data.ReasonCode);
	}
}

// ===========================================================================================
// Queries
// ===========================================================================================

bool NetSyncClientCore::IsClientStealthMode(int InClientNo) const
{
	const std::unordered_map<int, bool>::const_iterator It = ClientNoToStealth.find(InClientNo);
	return It != ClientNoToStealth.end() && It->second;
}

int NetSyncClientCore::GetClientNoByDeviceId(const std::string& InDeviceId) const
{
	if (InDeviceId.empty())
	{
		return 0;
	}
	const std::unordered_map<std::string, int>::const_iterator It = DeviceIdToClientNo.find(InDeviceId);
	return It != DeviceIdToClientNo.end() ? It->second : 0;
}

std::string NetSyncClientCore::GetDeviceIdByClientNo(int InClientNo) const
{
	if (InClientNo <= 0)
	{
		return std::string();
	}
	const std::unordered_map<int, std::string>::const_iterator It = ClientNoToDeviceId.find(InClientNo);
	return It != ClientNoToDeviceId.end() ? It->second : std::string();
}

std::vector<int> NetSyncClientCore::GetAliveClients(bool bIncludeStealthClients) const
{
	std::set<int> Result;
	if (bIncludeStealthClients)
	{
		for (const std::pair<const int, std::string>& Entry : ClientNoToDeviceId)
		{
			if (Entry.first > 0)
			{
				Result.insert(Entry.first);
			}
		}
		for (const int Known : KnownConnected)
		{
			Result.insert(Known);
		}
	}
	else
	{
		for (const int Known : KnownConnected)
		{
			if (!IsClientStealthMode(Known))
			{
				Result.insert(Known);
			}
		}
	}
	if (ClientNo > 0 && (bIncludeStealthClients || !IsClientStealthMode(ClientNo)))
	{
		Result.insert(ClientNo);
	}
	return std::vector<int>(Result.begin(), Result.end());
}

// ===========================================================================================
// Room / stealth / rate
// ===========================================================================================

void NetSyncClientCore::SetRoomId(const std::string& NewRoomId)
{
	if (NewRoomId.empty())
	{
		return;
	}
	{
		std::lock_guard<std::mutex> Lock(SharedMutex);
		if (!bRunning)
		{
			Config.RoomId = NewRoomId;
			return;
		}
		if (Config.RoomId == NewRoomId)
		{
			return;
		}
		Config.RoomId = NewRoomId;
		bNetworkEnabled = !Config.bOfflineMode;
		ClearOutgoingLocked();
		BumpEpochLocked();
	}
	ControlReady.store(false);
	{
		std::lock_guard<std::mutex> Lock(InboundMutex);
		Inbound.clear();
	}
	LogMessage(Net::LogInfo, "[NetSyncCore] Switching room to '" + NewRoomId + "'");
	bVersionHalted = false;
	ResetRoomScopedCaches();
	SetConnected(false);
	ResetSession();
	if (Config.bOfflineMode)
	{
		// Unity: Disconnect + StartNetworking connects again immediately.
		bOfflineConnectPending = true;
	}
}

void NetSyncClientCore::SetTransformSendRate(float Hz)
{
	SendRate = (std::min)((std::max)(Hz, CoreMinSendRate), CoreMaxSendRate);
}

bool NetSyncClientCore::EnqueueHello(bool bStealth)
{
	std::vector<uint8_t> Bytes;
	Wire::SerializeClientHello(Bytes, Config.DeviceId, bStealth);
	return EnqueueControl(std::move(Bytes));
}

void NetSyncClientCore::SetStealthMode(bool bStealth)
{
	if (StealthMode.exchange(bStealth) == bStealth)
	{
		return;
	}
	if (RunningFlag.load() && EnqueueHello(bStealth))
	{
		LastStealthHeartbeat = Now();
	}
}

void NetSyncClientCore::SendStealthHeartbeat(double NowSeconds)
{
	if (!StealthMode.load() || !ControlReady.load())
	{
		return;
	}
	if (NowSeconds - LastStealthHeartbeat >= CoreStealthHeartbeatInterval && EnqueueHello(true))
	{
		LastStealthHeartbeat = NowSeconds;
	}
}

// ===========================================================================================
// Local pose
// ===========================================================================================

bool NetSyncClientCore::UpdateLocalPose(const Wire::ClientTransformData& Pose, double NowSeconds)
{
	if (!RunningFlag.load() || StealthMode.load() || !bConnected)
	{
		return false;
	}
	// SendRate is an upper bound; the attempt time advances even when the pose is suppressed.
	if (NowSeconds - LastPoseAttemptTime < 1.0 / static_cast<double>(SendRate))
	{
		return false;
	}
	LastPoseAttemptTime = NowSeconds;

	Wire::ClientTransformData Data = Pose;
	const uint64_t Signature = Wire::ComputePoseSignature(Data);
	if (bHasLastPoseSignature && Signature == LastPoseSignature && NowSeconds - LastPoseSentTime < CoreHeartbeatInterval)
	{
		return true; // Unchanged: only the 1 Hz heartbeat is sent.
	}
	++LocalPoseSeq;
	Data.PoseSeq = LocalPoseSeq;
	Data.DeviceId = Config.DeviceId;
	std::vector<uint8_t> Bytes;
	Wire::SerializeClientPose(Bytes, Data);
	SetLatestTransform(std::move(Bytes));
	bHasLastPoseSignature = true;
	LastPoseSignature = Signature;
	LastPoseSentTime = NowSeconds;
	++Stats.PosesSent;
	return true;
}

// ===========================================================================================
// RPC
// ===========================================================================================

void NetSyncClientCore::ConfigureRpcLimit(int InRpcLimit, double WindowSeconds, double WarnCooldownSeconds)
{
	RpcLimitValue = (std::max)(0, InRpcLimit);
	RpcWindow = (std::max)(0.01, WindowSeconds);
	RpcWarnCooldown = (std::max)(0.0, WarnCooldownSeconds);
}

void NetSyncClientCore::Rpc(const std::string& FunctionName, const std::vector<std::string>& Args)
{
	SendRpcInternal(FunctionName, Args, std::vector<int>());
}

void NetSyncClientCore::RpcTo(const std::string& FunctionName, const std::vector<std::string>& Args, int TargetClientNo)
{
	SendRpcInternal(FunctionName, Args, std::vector<int>(1, TargetClientNo));
}

void NetSyncClientCore::RpcTo(const std::string& FunctionName, const std::vector<std::string>& Args, const std::vector<int>& TargetClientNos)
{
	SendRpcInternal(FunctionName, Args, TargetClientNos);
}

void NetSyncClientCore::SendRpcInternal(const std::string& FunctionName, const std::vector<std::string>& Args, const std::vector<int>& Targets)
{
	if (!RunningFlag.load())
	{
		return;
	}
	if (!IsReady() || !PendingOutRpc.empty())
	{
		// Not ready yet (or older RPCs are still waiting): queue to keep the order.
		PendingRpc Pending;
		Pending.FunctionName = FunctionName;
		Pending.Args = Args;
		Pending.Targets = Targets;
		Pending.EnqueuedAt = Now();
		PendingOutRpc.push_back(std::move(Pending));
		while (PendingOutRpc.size() > static_cast<size_t>((std::max)(1, Config.MaxPendingRpc)))
		{
			LogMessage(Net::LogWarning, "[NetSync/RPC] Pending queue overflow: dropped '" + PendingOutRpc.front().FunctionName + "'");
			PendingOutRpc.pop_front();
		}
		return;
	}
	TrySendRpcNow(FunctionName, Args, Targets);
}

bool NetSyncClientCore::TryConsumeRpcQuota(double Time, double& OutRetryAfter, int& OutCount)
{
	if (RpcLimitValue <= 0)
	{
		OutRetryAfter = 0.0;
		OutCount = 0;
		return true;
	}
	while (!RpcHits.empty() && Time - RpcHits.front() > RpcWindow)
	{
		RpcHits.pop_front();
	}
	if (static_cast<int>(RpcHits.size()) >= RpcLimitValue)
	{
		OutRetryAfter = (std::max)(0.0, RpcWindow - (Time - RpcHits.front()));
		OutCount = static_cast<int>(RpcHits.size());
		return false;
	}
	RpcHits.push_back(Time);
	OutRetryAfter = 0.0;
	OutCount = static_cast<int>(RpcHits.size());
	return true;
}

bool NetSyncClientCore::TrySendRpcNow(const std::string& FunctionName, const std::vector<std::string>& Args, const std::vector<int>& Targets)
{
	const double Time = Now();
	double RetryAfter = 0.0;
	int Count = 0;
	if (!TryConsumeRpcQuota(Time, RetryAfter, Count))
	{
		++Stats.RpcRateLimited;
		if (Time - RpcLastWarnAt >= RpcWarnCooldown)
		{
			LogMessage(Net::LogWarning, "[NetSync/RPC] Rate limited: dropped '" + FunctionName + "' (count=" + std::to_string(Count) + "/" +
				std::to_string(RpcLimitValue) + " in " + std::to_string(RpcWindow) + "s). Retry in ~" + std::to_string(RetryAfter) + "s.");
			RpcLastWarnAt = Time;
		}
		return false;
	}
	if (Config.bOfflineMode)
	{
		// RPCManager.TrySendNow offline branch: loop back to self, never serialised.
		if (Targets.empty() || std::find(Targets.begin(), Targets.end(), ClientNo) != Targets.end())
		{
			LoopbackRpc Loopback;
			Loopback.SenderClientNo = ClientNo;
			Loopback.FunctionName = FunctionName;
			Loopback.Args = Args;
			OfflineLoopback.push_back(std::move(Loopback));
		}
		return true;
	}
	Wire::RpcMessage Message;
	Message.SenderClientNo = ClientNo;
	Message.DeviceId = Config.DeviceId;
	Message.TargetClientNos = Targets;
	Message.FunctionName = FunctionName;
	Message.ArgumentsJson = EncodeJsonStringArray(Args);
	std::vector<uint8_t> Bytes;
	std::string ErrorText;
	if (!Wire::SerializeRpcMessage(Bytes, Message, &ErrorText))
	{
		LogMessage(Net::LogWarning, "[NetSync/RPC] Failed to send RPC '" + FunctionName + "': " + ErrorText);
		return false;
	}
	return EnqueueControl(std::move(Bytes));
}

void NetSyncClientCore::FlushPendingRpc(double NowSeconds)
{
	if (!IsReady())
	{
		return;
	}
	int SentThisTick = 0;
	while (SentThisTick < Config.MaxRpcFlushPerTick && !PendingOutRpc.empty())
	{
		PendingRpc& Item = PendingOutRpc.front();
		if (Item.EnqueuedAt < 0.0)
		{
			Item.EnqueuedAt = NowSeconds; // queued before the first Tick: the TTL starts now
		}
		if (NowSeconds - Item.EnqueuedAt > Config.RpcTtlSeconds)
		{
			LogMessage(Net::LogWarning, "[NetSync/RPC] Dropped expired pending RPC '" + Item.FunctionName + "'");
			PendingOutRpc.pop_front();
			continue;
		}
		if (!TrySendRpcNow(Item.FunctionName, Item.Args, Item.Targets))
		{
			break; // Rate limited or back pressure: keep it, retry next tick.
		}
		PendingOutRpc.pop_front();
		++SentThisTick;
	}
}

// ===========================================================================================
// Network variables
// ===========================================================================================

bool NetSyncClientCore::ValidateVariableName(const std::string& Name) const
{
	if (Name.empty() || CoreUtf16Length(Name) > static_cast<size_t>(CoreMaxVarNameLength))
	{
		LogMessage(Net::LogWarning, "Invalid variable name: must be 1-" + std::to_string(CoreMaxVarNameLength) + " characters");
		return false;
	}
	return true;
}

bool NetSyncClientCore::ValidateVariableValue(const std::string& Value) const
{
	if (CoreUtf16Length(Value) > static_cast<size_t>(CoreMaxVarValueLength))
	{
		LogMessage(Net::LogWarning, "Invalid variable value: must be 0-" + std::to_string(CoreMaxVarValueLength) + " characters");
		return false;
	}
	return true;
}

void NetSyncClientCore::ClearNvPendingSends()
{
	LastSentGlobal.clear();
	LastSentClient.clear();
	NextAllowedGlobal.clear();
	NextAllowedClient.clear();
	PendingGlobal.clear();
	DueGlobal.clear();
	PendingClient.clear();
	DueClient.clear();
}

bool NetSyncClientCore::TrySendGlobalNow(const std::string& Name, const std::string& Value)
{
	Wire::GlobalVarSetData Data;
	Data.SenderClientNo = static_cast<uint16_t>(ClientNo);
	Data.DeviceId = Config.DeviceId;
	Data.VariableName = Name;
	Data.VariableValue = Value;
	std::vector<uint8_t> Bytes;
	Wire::SerializeGlobalVarSet(Bytes, Data);
	if (!EnqueueControl(std::move(Bytes)))
	{
		return false;
	}
	LastSentGlobal[Name] = Value;
	return true;
}

bool NetSyncClientCore::TrySendClientNow(int TargetClientNo, const std::string& Name, const std::string& Value)
{
	Wire::ClientVarSetData Data;
	Data.SenderClientNo = static_cast<uint16_t>(ClientNo);
	Data.DeviceId = Config.DeviceId;
	Data.TargetClientNo = static_cast<uint16_t>(TargetClientNo);
	Data.VariableName = Name;
	Data.VariableValue = Value;
	std::vector<uint8_t> Bytes;
	Wire::SerializeClientVarSet(Bytes, Data);
	if (!EnqueueControl(std::move(Bytes)))
	{
		return false;
	}
	LastSentClient[ClientVarKey(TargetClientNo, Name)] = Value;
	return true;
}

bool NetSyncClientCore::SetGlobalVariable(const std::string& Name, const std::string& Value)
{
	if (!RunningFlag.load() || !ValidateVariableName(Name) || !ValidateVariableValue(Value))
	{
		return false;
	}
	if (static_cast<int>(GlobalVariables.size()) >= CoreMaxGlobalVars && GlobalVariables.find(Name) == GlobalVariables.end())
	{
		LogMessage(Net::LogWarning, "Global variable limit (" + std::to_string(CoreMaxGlobalVars) + ") reached");
		return false;
	}

	if (Config.bOfflineMode)
	{
		// Offline: write locally and fire the event without a server round trip (only when changed).
		const std::map<std::string, std::string>::const_iterator Existing = GlobalVariables.find(Name);
		if (Existing == GlobalVariables.end() || Existing->second != Value)
		{
			NvEvent Event;
			Event.bGlobal = true;
			Event.Name = Name;
			if (Existing != GlobalVariables.end())
			{
				Event.OldValue = Existing->second;
			}
			Event.NewValue = Value;
			GlobalVariables[Name] = Value;
			FireNvEvents(std::vector<NvEvent>(1, std::move(Event)));
		}
		return true;
	}

	// Dedupe: same as the last value actually sent -> skip but report success. Also cancel a stale pending value.
	const std::map<std::string, std::string>::const_iterator LastSent = LastSentGlobal.find(Name);
	if (LastSent != LastSentGlobal.end() && LastSent->second == Value)
	{
		PendingGlobal.erase(Name);
		DueGlobal.erase(Name);
		return true;
	}

	const double Time = Now();
	const std::map<std::string, double>::const_iterator Next = NextAllowedGlobal.find(Name);
	const bool bAllowImmediate = Next == NextAllowedGlobal.end() || Time >= Next->second;
	if (bAllowImmediate)
	{
		// Leading edge: only start the cooldown if the packet was really queued.
		if (TrySendGlobalNow(Name, Value))
		{
			NextAllowedGlobal[Name] = Time + CoreNvDebounceInterval;
		}
		// Always schedule the trailing edge (latest-wins) and do not extend it later.
		PendingGlobal[Name] = Value;
		if (DueGlobal.find(Name) == DueGlobal.end())
		{
			DueGlobal[Name] = Time + CoreNvDebounceInterval;
		}
		return true;
	}
	PendingGlobal[Name] = Value;
	if (DueGlobal.find(Name) == DueGlobal.end())
	{
		DueGlobal[Name] = Next->second;
	}
	return true;
}

std::string NetSyncClientCore::GetGlobalVariable(const std::string& Name, const std::string& DefaultValue, bool* OutFound) const
{
	const std::map<std::string, std::string>::const_iterator It = GlobalVariables.find(Name);
	if (OutFound != nullptr)
	{
		*OutFound = It != GlobalVariables.end();
	}
	return It != GlobalVariables.end() ? It->second : DefaultValue;
}

bool NetSyncClientCore::SetClientVariable(const std::string& Name, const std::string& Value)
{
	if (!RunningFlag.load())
	{
		return false;
	}
	if (ClientNo <= 0)
	{
		PendingSelfClientVariables.emplace_back(Name, Value); // Late binding until the handshake.
		return true;
	}
	return SetClientVariable(Name, Value, ClientNo);
}

bool NetSyncClientCore::SetClientVariable(const std::string& Name, const std::string& Value, int TargetClientNo)
{
	if (!RunningFlag.load() || !ValidateVariableName(Name) || !ValidateVariableValue(Value))
	{
		return false;
	}
	std::map<std::string, std::string>& Vars = ClientVariables[TargetClientNo];
	if (static_cast<int>(Vars.size()) >= CoreMaxClientVars && Vars.find(Name) == Vars.end())
	{
		LogMessage(Net::LogWarning, "Client variable limit (" + std::to_string(CoreMaxClientVars) + ") reached for client " + std::to_string(TargetClientNo));
		return false;
	}

	if (Config.bOfflineMode)
	{
		// Offline: write locally and fire the event without a server round trip (only when changed).
		const std::map<std::string, std::string>::const_iterator Existing = Vars.find(Name);
		if (Existing == Vars.end() || Existing->second != Value)
		{
			NvEvent Event;
			Event.bGlobal = false;
			Event.ClientNo = TargetClientNo;
			Event.Name = Name;
			if (Existing != Vars.end())
			{
				Event.OldValue = Existing->second;
			}
			Event.NewValue = Value;
			Vars[Name] = Value;
			FireNvEvents(std::vector<NvEvent>(1, std::move(Event)));
		}
		return true;
	}

	const ClientVarKey Key(TargetClientNo, Name);
	const std::map<ClientVarKey, std::string>::const_iterator LastSent = LastSentClient.find(Key);
	if (LastSent != LastSentClient.end() && LastSent->second == Value)
	{
		PendingClient.erase(Key);
		DueClient.erase(Key);
		return true;
	}

	const double Time = Now();
	const std::map<ClientVarKey, double>::const_iterator Next = NextAllowedClient.find(Key);
	const bool bAllowImmediate = Next == NextAllowedClient.end() || Time >= Next->second;
	if (bAllowImmediate)
	{
		if (TrySendClientNow(TargetClientNo, Name, Value))
		{
			NextAllowedClient[Key] = Time + CoreNvDebounceInterval;
		}
		PendingClient[Key] = Value;
		if (DueClient.find(Key) == DueClient.end())
		{
			DueClient[Key] = Time + CoreNvDebounceInterval;
		}
		return true;
	}
	PendingClient[Key] = Value;
	if (DueClient.find(Key) == DueClient.end())
	{
		DueClient[Key] = Next->second;
	}
	return true;
}

bool NetSyncClientCore::ClearMyClientVariables()
{
	if (!RunningFlag.load())
	{
		return false;
	}
	if (ClientNo <= 0)
	{
		bPendingClearMyClientVariables = true;
		return true;
	}
	const bool bSent = ClearMyClientVariablesNow();
	if (bSent)
	{
		PendingSelfClientVariables.clear();
		bPendingClearMyClientVariables = false;
	}
	return bSent;
}

bool NetSyncClientCore::ClearMyClientVariablesNow()
{
	if (ClientNo <= 0)
	{
		return false;
	}
	if (!Config.bOfflineMode)
	{
		Wire::ClientVarClearData Data;
		Data.SenderClientNo = static_cast<uint16_t>(ClientNo);
		Data.DeviceId = Config.DeviceId;
		std::vector<uint8_t> Bytes;
		Wire::SerializeClientVarClear(Bytes, Data);
		if (!EnqueueControl(std::move(Bytes)))
		{
			return false;
		}
	}
	std::vector<NvEvent> Events;
	ClearLocalClientVariables(ClientNo, Events);
	ClearPendingClientVariables(ClientNo);
	FireNvEvents(Events);
	return true;
}

void NetSyncClientCore::ClearLocalClientVariables(int InClientNo, std::vector<NvEvent>& Events)
{
	const std::map<std::string, std::string> Old = ClientVariables[InClientNo];
	ClientVariables[InClientNo].clear();
	for (const std::pair<const std::string, std::string>& Entry : Old)
	{
		NvEvent Event;
		Event.bGlobal = false;
		Event.ClientNo = InClientNo;
		Event.Name = Entry.first;
		Event.OldValue = Entry.second;
		Events.push_back(std::move(Event));
	}
}

void NetSyncClientCore::ClearPendingClientVariables(int InClientNo)
{
	for (std::map<ClientVarKey, std::string>::iterator It = PendingClient.begin(); It != PendingClient.end();)
	{
		It = It->first.first == InClientNo ? PendingClient.erase(It) : std::next(It);
	}
	for (std::map<ClientVarKey, double>::iterator It = DueClient.begin(); It != DueClient.end();)
	{
		It = It->first.first == InClientNo ? DueClient.erase(It) : std::next(It);
	}
	for (std::map<ClientVarKey, std::string>::iterator It = LastSentClient.begin(); It != LastSentClient.end();)
	{
		It = It->first.first == InClientNo ? LastSentClient.erase(It) : std::next(It);
	}
	for (std::map<ClientVarKey, double>::iterator It = NextAllowedClient.begin(); It != NextAllowedClient.end();)
	{
		It = It->first.first == InClientNo ? NextAllowedClient.erase(It) : std::next(It);
	}
}

std::string NetSyncClientCore::GetClientVariable(const std::string& Name, const std::string& DefaultValue, bool* OutFound) const
{
	return GetClientVariable(Name, ClientNo, DefaultValue, OutFound);
}

std::string NetSyncClientCore::GetClientVariable(const std::string& Name, int InClientNo, const std::string& DefaultValue, bool* OutFound) const
{
	if (OutFound != nullptr)
	{
		*OutFound = false;
	}
	const std::map<int, std::map<std::string, std::string>>::const_iterator Client = ClientVariables.find(InClientNo);
	if (Client == ClientVariables.end())
	{
		return DefaultValue;
	}
	const std::map<std::string, std::string>::const_iterator It = Client->second.find(Name);
	if (It == Client->second.end())
	{
		return DefaultValue;
	}
	if (OutFound != nullptr)
	{
		*OutFound = true;
	}
	return It->second;
}

std::map<std::string, std::string> NetSyncClientCore::GetAllGlobalVariables() const
{
	return GlobalVariables;
}

std::map<std::string, std::string> NetSyncClientCore::GetAllClientVariables(int InClientNo) const
{
	const std::map<int, std::map<std::string, std::string>>::const_iterator It = ClientVariables.find(InClientNo);
	return It != ClientVariables.end() ? It->second : std::map<std::string, std::string>();
}

void NetSyncClientCore::TickNetworkVariables(double NowSeconds)
{
	// Trailing edge of the debounce: flush pending global variables.
	std::vector<std::pair<std::string, std::string>> GlobalsToFlush;
	for (const std::pair<const std::string, double>& Due : DueGlobal)
	{
		if (Due.second <= NowSeconds)
		{
			const std::map<std::string, std::string>::const_iterator Pending = PendingGlobal.find(Due.first);
			if (Pending != PendingGlobal.end())
			{
				GlobalsToFlush.emplace_back(Due.first, Pending->second);
			}
		}
	}
	for (const std::pair<std::string, std::string>& Item : GlobalsToFlush)
	{
		const std::map<std::string, std::string>::const_iterator Last = LastSentGlobal.find(Item.first);
		if (Last != LastSentGlobal.end() && Last->second == Item.second)
		{
			PendingGlobal.erase(Item.first);
			DueGlobal.erase(Item.first);
			continue;
		}
		if (TrySendGlobalNow(Item.first, Item.second))
		{
			PendingGlobal.erase(Item.first);
			DueGlobal.erase(Item.first);
			NextAllowedGlobal[Item.first] = NowSeconds + CoreNvDebounceInterval;
		}
		// On failure the entries stay so a later tick retries.
	}

	std::vector<std::pair<ClientVarKey, std::string>> ClientsToFlush;
	for (const std::pair<const ClientVarKey, double>& Due : DueClient)
	{
		if (Due.second <= NowSeconds)
		{
			const std::map<ClientVarKey, std::string>::const_iterator Pending = PendingClient.find(Due.first);
			if (Pending != PendingClient.end())
			{
				ClientsToFlush.emplace_back(Due.first, Pending->second);
			}
		}
	}
	for (const std::pair<ClientVarKey, std::string>& Item : ClientsToFlush)
	{
		const std::map<ClientVarKey, std::string>::const_iterator Last = LastSentClient.find(Item.first);
		if (Last != LastSentClient.end() && Last->second == Item.second)
		{
			PendingClient.erase(Item.first);
			DueClient.erase(Item.first);
			continue;
		}
		if (TrySendClientNow(Item.first.first, Item.first.second, Item.second))
		{
			PendingClient.erase(Item.first);
			DueClient.erase(Item.first);
			NextAllowedClient[Item.first] = NowSeconds + CoreNvDebounceInterval;
		}
	}
}

// ===========================================================================================
// Objects
// ===========================================================================================

void NetSyncClientCore::RegisterObject(uint32_t ObjectId)
{
	if (ObjectId == 0u)
	{
		LogMessage(Net::LogWarning, "[NetSyncCore] RegisterObject: ObjectId 0 is unassigned; ignored");
		return;
	}
	if (Objects.find(ObjectId) == Objects.end())
	{
		Objects[ObjectId] = ObjectInfo();
	}
}

void NetSyncClientCore::UnregisterObject(uint32_t ObjectId)
{
	Objects.erase(ObjectId);
}

void NetSyncClientCore::RequestObjectOwnership(uint8_t OperationType, uint32_t ObjectId)
{
	if (ObjectId == 0u || !RunningFlag.load())
	{
		return;
	}
	std::vector<uint8_t> Bytes;
	Wire::SerializeObjectOwnershipRequest(Bytes, Config.DeviceId, OperationType, ObjectId);
	EnqueueControl(std::move(Bytes));
}

int NetSyncClientCore::GetObjectOwner(uint32_t ObjectId) const
{
	const std::map<uint32_t, ObjectInfo>::const_iterator It = Objects.find(ObjectId);
	return It != Objects.end() ? It->second.OwnerClientNo : 0;
}

bool NetSyncClientCore::IsObjectOwnedByMe(uint32_t ObjectId) const
{
	const int Owner = GetObjectOwner(ObjectId);
	return Owner != 0 && Owner == ClientNo;
}

bool NetSyncClientCore::UpdateOwnedObjectPose(uint32_t ObjectId, const Wire::Vec3& Position, const Wire::Quat& Rotation, double NowSeconds)
{
	const std::map<uint32_t, ObjectInfo>::iterator It = Objects.find(ObjectId);
	if (It == Objects.end() || !RunningFlag.load())
	{
		return false;
	}
	ObjectInfo& Info = It->second;
	if (ClientNo == 0 || Info.OwnerClientNo != ClientNo)
	{
		return false;
	}
	const double Interval = 1.0 / static_cast<double>((std::max)(CoreMinSendRate, SendRate));
	if (NowSeconds - Info.LastSendTime < Interval)
	{
		return false;
	}
	// Only-on-change with a 1 Hz heartbeat.
	if (Info.bHasSendState && Position.X == Info.LastPosition.X && Position.Y == Info.LastPosition.Y &&
		Position.Z == Info.LastPosition.Z && Rotation.X == Info.LastRotation.X && Rotation.Y == Info.LastRotation.Y &&
		Rotation.Z == Info.LastRotation.Z && Rotation.W == Info.LastRotation.W && NowSeconds - Info.LastSendTime < CoreHeartbeatInterval)
	{
		return true;
	}
	++Info.PoseSeq;
	Info.LastSendTime = NowSeconds;
	Info.LastPosition = Position;
	Info.LastRotation = Rotation;
	Info.bHasSendState = true;
	std::vector<uint8_t> Bytes;
	Wire::SerializeObjectPose(Bytes, Config.DeviceId, ObjectId, Info.PoseSeq, Position, Rotation);
	SetLatestObjectTransform(ObjectId, std::move(Bytes));
	return true;
}
// ===========================================================================================
// System variables
// ===========================================================================================

namespace
{

// "@system:" + Name unless Name already starts with the prefix.
std::string CoreSystemVariableName(const std::string& Name)
{
	if (Name.compare(0, sizeof(SystemVariablePrefix) - 1, SystemVariablePrefix) == 0)
	{
		return Name;
	}
	return std::string(SystemVariablePrefix) + Name;
}

} // namespace

bool NetSyncClientCore::SetSystemClientVariable(const std::string& Name, const std::string& Value)
{
	return SetClientVariable(CoreSystemVariableName(Name), Value);
}

bool NetSyncClientCore::SetSystemClientVariable(const std::string& Name, const std::string& Value, int TargetClientNo)
{
	return SetClientVariable(CoreSystemVariableName(Name), Value, TargetClientNo);
}

std::string NetSyncClientCore::GetSystemClientVariable(const std::string& Name, const std::string& DefaultValue, bool* OutFound) const
{
	return GetClientVariable(CoreSystemVariableName(Name), ClientNo, DefaultValue, OutFound);
}

std::string NetSyncClientCore::GetSystemClientVariable(const std::string& Name, int InClientNo, const std::string& DefaultValue,
	bool* OutFound) const
{
	return GetClientVariable(CoreSystemVariableName(Name), InClientNo, DefaultValue, OutFound);
}

// ===========================================================================================
// Moving floors
// ===========================================================================================

bool NetSyncClientCore::UpdateLocalPoseFromWorld(const LocalPoseSource& Source, double NowSeconds)
{
	if (!RunningFlag.load() || StealthMode.load())
	{
		return false;
	}
	// TryGetLocalMovingFloor: false when off floor or when the local floor object is gone (then the pose
	// goes out in world space, exactly like Unity).
	MovingFloorPose Floor;
	const bool bOnFloor = MovingFloors.TryGetLocalFloor(Floor);
	Wire::ClientTransformData Pose;
	BuildLocalPoseForSend(Source, bOnFloor ? &Floor : nullptr, Pose);
	return UpdateLocalPose(Pose, NowSeconds);
}

bool NetSyncClientCore::RegisterMovingFloor(uint32_t FloorId, const void* OwnerToken, MovingFloorPoseResolver Resolver)
{
	return MovingFloors.RegisterFloor(FloorId, OwnerToken, std::move(Resolver));
}

void NetSyncClientCore::UnregisterMovingFloor(uint32_t FloorId)
{
	const bool bWasOnFloorLocally = FloorId != UnassignedMovingFloorId && MovingFloors.LocalFloorId() == FloorId;
	MovingFloors.UnregisterFloor(FloorId);
	if (bWasOnFloorLocally)
	{
		MovingFloors.LeaveLocal();
		SetClientVariable(MovingFloorClientVariableName, std::string());
	}
}

bool NetSyncClientCore::BoardLocalAvatarOnMovingFloor(uint32_t FloorId)
{
	if (!MovingFloors.BoardLocal(FloorId))
	{
		LogMessage(Net::LogWarning, "[NetSync] BoardLocalAvatarOnMovingFloor failed. Register moving floor '" + FormatMovingFloorId(FloorId) +
			"' before boarding.");
		return false;
	}
	SetClientVariable(MovingFloorClientVariableName, EncodeMovingFloorId(FloorId));
	return true;
}

bool NetSyncClientCore::BoardLocalAvatarOnMovingFloor(uint32_t FloorId, const void* OwnerToken, MovingFloorPoseResolver Resolver)
{
	if (!RegisterMovingFloor(FloorId, OwnerToken, std::move(Resolver)))
	{
		LogMessage(Net::LogWarning, "[NetSync] BoardLocalAvatarOnMovingFloor failed. floorId and floor must be valid.");
		return false;
	}
	return BoardLocalAvatarOnMovingFloor(FloorId);
}

void NetSyncClientCore::LeaveLocalAvatarFromMovingFloor()
{
	MovingFloors.LeaveLocal();
	SetClientVariable(MovingFloorClientVariableName, std::string());
}

bool NetSyncClientCore::TryGetMovingFloorForClient(int InClientNo, bool bWarnIfMissingId, MovingFloorPose& OutPose)
{
	return MovingFloors.TryGetFloorForClient(InClientNo, bWarnIfMissingId, OutPose);
}

// ===========================================================================================
// Offline mode
// ===========================================================================================

// OfflineConnectionManager.Connect + NetSyncManager.OnConnectionEstablished (offline branch).
void NetSyncClientCore::OfflineConnect(double NowSeconds)
{
	bOfflineConnectPending = false;
	ConnectionEstablishedTime = NowSeconds;
	SetConnected(true);
	// Unity: OnLocalClientNoAssigned(1) first (flushes queued self operations), then the initial sync is
	// marked complete; OnReady follows from the Ready check at the end of this Tick.
	SetLocalClientNo(1);
	bHasInitialSync = true;
	LogMessage(Net::LogInfo, "[NetSyncCore] Offline mode: client number set to 1, initial sync marked complete");
}

void NetSyncClientCore::DrainOfflineLoopback()
{
	if (OfflineLoopback.empty())
	{
		return;
	}
	// RPCs sent from inside a callback are delivered by the next Tick.
	std::deque<LoopbackRpc> Local;
	Local.swap(OfflineLoopback);
	for (const LoopbackRpc& Item : Local)
	{
		if (!RunningFlag.load())
		{
			return;
		}
		DeliverRpc(Item.SenderClientNo, Item.FunctionName, Item.Args);
	}
}

} // namespace Core
} // namespace StylyNetSync
