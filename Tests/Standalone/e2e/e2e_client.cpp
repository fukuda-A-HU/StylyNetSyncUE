// e2e_client.cpp
// Test-only driver around StylyNetSync::Core::NetSyncClientCore (not part of the plugin).
//
// The program behaves like a headless game client: a "game thread" loop calls Tick() and
// UpdateLocalPose() continuously, a second thread runs PumpNetwork() (exactly the threading model the
// Unreal layer uses). It is steered by line commands on stdin and reports events / query results on
// stdout, so run_e2e.py can orchestrate every scenario against the real STYLY server and the official
// Python client.
//
// Protocol (all strings are hex encoded UTF-8; "-" is the empty string, "~" is "no value"):
//   stdout:  EVT <name> ...   asynchronous event (callbacks of the core)
//            RES <name> ...   answer to a query command
//   stdin:   see ExecuteCommand() below.
//
// Usage: e2e_client --host H --control P --transform P --pub P --room R --device ID
//                   [--stealth 0|1] [--rate HZ] [--version V] [--silence SEC] [--verbose] [--no-autopose]
//                   [--offline 0|1]
//
// Phase 2 additions: moving floors (floorreg / floormove / floorkill / board / leave / floorstate /
// worldpose / setphys), remote pose smoothing with floor projection (smooth / getsmooth), system variables
// (getsys, EVT SYSVAR) and offline mode (--offline 1: the server options are ignored).

#include "NetSyncClientCore.h"
#include "NetSyncSmoothing.h"
#include "PosixStreamSocket.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/lsan_interface.h>
#endif

using namespace StylyNetSync;

namespace
{

double E2eNowSeconds()
{
	const std::chrono::steady_clock::time_point Now = std::chrono::steady_clock::now();
	return std::chrono::duration<double>(Now.time_since_epoch()).count();
}

std::string E2eHex(const std::string& Text)
{
	if (Text.empty())
	{
		return "-";
	}
	static const char Digits[] = "0123456789abcdef";
	std::string Out;
	for (const char C : Text)
	{
		const unsigned char U = static_cast<unsigned char>(C);
		Out.push_back(Digits[U >> 4]);
		Out.push_back(Digits[U & 0xFu]);
	}
	return Out;
}

std::string E2eHexOpt(const std::optional<std::string>& Value)
{
	return Value ? E2eHex(*Value) : std::string("~");
}

std::string E2eUnhex(const std::string& Token)
{
	if (Token == "-")
	{
		return std::string();
	}
	std::string Out;
	for (size_t Index = 0; Index + 1 < Token.size(); Index += 2)
	{
		const std::string Byte = Token.substr(Index, 2);
		Out.push_back(static_cast<char>(std::strtol(Byte.c_str(), nullptr, 16)));
	}
	return Out;
}

std::vector<std::string> E2eTokenize(const std::string& Line)
{
	std::vector<std::string> Tokens;
	std::istringstream Stream(Line);
	std::string Token;
	while (Stream >> Token)
	{
		Tokens.push_back(Token);
	}
	return Tokens;
}

float E2eFloat(const std::string& Token)
{
	return std::strtof(Token.c_str(), nullptr);
}

std::string E2eFormatTransform(const Wire::TransformData& T)
{
	char Buffer[256];
	std::snprintf(Buffer, sizeof(Buffer), "%.5f,%.5f,%.5f,%.6f,%.6f,%.6f,%.6f", static_cast<double>(T.Position.X), static_cast<double>(T.Position.Y),
		static_cast<double>(T.Position.Z), static_cast<double>(T.Rotation.X), static_cast<double>(T.Rotation.Y), static_cast<double>(T.Rotation.Z),
		static_cast<double>(T.Rotation.W));
	return Buffer;
}

void E2eEmit(const std::string& Line)
{
	std::fputs(Line.c_str(), stdout);
	std::fputc('\n', stdout);
	std::fflush(stdout);
}

struct ObjectHold
{
	bool bActive = false;
	Wire::Vec3 Base;
	bool bMove = true;
};

// A moving floor of this client (the test script moves it with "floormove").
struct FloorNode
{
	Core::MovingFloorPose Pose;
	bool bGone = false;
};

Core::MovingFloorPose E2eReadFloorPose(const std::vector<std::string>& T, size_t First)
{
	Core::MovingFloorPose Pose;
	Pose.Position = Wire::Vec3(E2eFloat(T[First]), E2eFloat(T[First + 1]), E2eFloat(T[First + 2]));
	Pose.Rotation = Wire::Quat(E2eFloat(T[First + 3]), E2eFloat(T[First + 4]), E2eFloat(T[First + 5]), E2eFloat(T[First + 6]));
	return Pose;
}

class Agent
{
public:
	Agent() : Sync(Net::MakePosixStreamSocketFactory()) {}

	bool Run(int Argc, char** Argv);

private:
	void InstallCallbacks();
	void GameLoop();
	void ExecuteCommand(const std::string& Line);
	void StartReader();
	Wire::ClientTransformData CurrentPoseAt(double Now) const;
	Core::LocalPoseSource MakeSource(double Now) const;
	void TickInterpolators(double Now);

	Core::NetSyncClientCore Sync;
	Core::NetSyncClientConfig Config;
	bool bVerbose = false;
	bool bAutoPose = true;

	std::atomic<bool> bQuit{false};
	std::mutex CommandMutex;
	std::deque<std::string> Commands;

	Wire::ClientTransformData BasePose;
	bool bMoving = false;
	double MoveUntil = 0.0;
	std::map<int, Wire::ClientTransformData> RemotePoses;
	std::map<uint32_t, Core::ObjectStateUpdate> ObjectStates;
	std::map<uint32_t, ObjectHold> Holds;
	uint64_t PoseUpdateCount = 0;
	uint64_t LoopCount = 0;
	int ReadyCount = 0;
	bool bPoseUpdatesPrinted = false;

	// Moving floors / world pose sending / remote smoothing (phase 2).
	std::map<uint32_t, FloorNode> Floors;
	bool bWorldPose = false;
	Wire::TransformData PhysicalLocal;
	bool bSmooth = false;
	Core::NetSyncTimeEstimator Estimator;
	Core::NetSyncSmoothingSettings SmoothSettings;
	std::map<int, std::unique_ptr<Core::RemotePoseInterpolator>> Interpolators;
};

Core::LocalPoseSource Agent::MakeSource(double Now) const
{
	const Wire::ClientTransformData Pose = CurrentPoseAt(Now);
	Core::LocalPoseSource Source;
	Source.bHasHead = (Pose.Flags & Wire::PoseFlags::HeadValid) != 0;
	Source.bRightValid = (Pose.Flags & Wire::PoseFlags::RightValid) != 0;
	Source.bLeftValid = (Pose.Flags & Wire::PoseFlags::LeftValid) != 0;
	Source.Head = Pose.Head;
	Source.RightHand = Pose.RightHand;
	Source.LeftHand = Pose.LeftHand;
	for (const Wire::TransformData& Virtual : Pose.Virtuals)
	{
		Core::LocalPoseSource::VirtualSlot Slot;
		Slot.World = Virtual;
		Source.Virtuals.push_back(Slot);
	}
	Source.Physical = PhysicalLocal;
	Source.XrOriginDeltaPosition = Pose.XrOriginDeltaPosition;
	Source.XrOriginDeltaYaw = Pose.XrOriginDeltaYaw;
	return Source;
}

// What the UE layer does for every remote avatar each frame: resolve the sender's floor, tick, late reapply.
void Agent::TickInterpolators(double Now)
{
	for (std::map<int, std::unique_ptr<Core::RemotePoseInterpolator>>::iterator It = Interpolators.begin(); It != Interpolators.end(); ++It)
	{
		Core::RemotePoseInterpolator& Interp = *It->second;
		if (!Interp.HasAnySnapshot())
		{
			continue;
		}
		Core::MovingFloorPose Floor;
		const bool bHaveFloor = Interp.IsMovingFloorLocal() && Sync.TryGetMovingFloorForClient(It->first, true, Floor);
		Interp.Tick(0.016f, Now, bHaveFloor ? &Floor : nullptr);
		if (bHaveFloor)
		{
			Core::MovingFloorPose Late;
			if (Sync.TryGetMovingFloorForClient(It->first, false, Late))
			{
				Interp.ReapplyLatestMovingFloor(Late);
			}
		}
	}
}

Wire::ClientTransformData Agent::CurrentPoseAt(double Now) const
{
	Wire::ClientTransformData Pose = BasePose;
	if (bMoving && Now < MoveUntil)
	{
		// Double precision: the steady clock value is large, float would collapse the phase to plateaus.
		const double Phase = std::fmod(Now, 1.0) * 6.283185307179586;
		Pose.Head.Position.X += static_cast<float>(0.5 * std::sin(Phase));
		Pose.Head.Position.Z += static_cast<float>(0.5 * std::cos(Phase));
	}
	return Pose;
}

void Agent::InstallCallbacks()
{
	Core::NetSyncCallbacks& Cb = Sync.Callbacks;
	Cb.OnReady = [this]() {
		++ReadyCount;
		E2eEmit("EVT READY " + std::to_string(ReadyCount));
	};
	Cb.OnConnectionStateChanged = [](bool bConnected) { E2eEmit(std::string("EVT CONN ") + (bConnected ? "1" : "0")); };
	Cb.OnAvatarConnected = [](int ClientNo) { E2eEmit("EVT AVATAR+ " + std::to_string(ClientNo)); };
	Cb.OnAvatarDisconnected = [this](int ClientNo) {
		RemotePoses.erase(ClientNo);
		Interpolators.erase(ClientNo);
		E2eEmit("EVT AVATAR- " + std::to_string(ClientNo));
	};
	Cb.OnLocalClientNoAssigned = [](int ClientNo) { E2eEmit("EVT LOCALNO " + std::to_string(ClientNo)); };
	Cb.OnVersionMismatch = [](const std::string& ServerVersion, const std::string& ClientVersion) {
		E2eEmit("EVT VERSION " + ServerVersion + " " + ClientVersion);
	};
	Cb.OnRpcReceived = [](int Sender, const std::string& FunctionName, const std::vector<std::string>& Args) {
		std::string Line = "EVT RPC " + std::to_string(Sender) + " " + E2eHex(FunctionName) + " " + std::to_string(Args.size());
		for (const std::string& Arg : Args)
		{
			Line += " " + E2eHex(Arg);
		}
		E2eEmit(Line);
	};
	Cb.OnGlobalVariableChanged = [](const std::string& Name, const std::optional<std::string>& OldValue, const std::optional<std::string>& NewValue) {
		E2eEmit("EVT GVAR " + E2eHex(Name) + " " + E2eHexOpt(OldValue) + " " + E2eHexOpt(NewValue));
	};
	Cb.OnClientVariableChanged = [](int ClientNo, const std::string& Name, const std::optional<std::string>& OldValue,
									 const std::optional<std::string>& NewValue) {
		E2eEmit("EVT CVAR " + std::to_string(ClientNo) + " " + E2eHex(Name) + " " + E2eHexOpt(OldValue) + " " + E2eHexOpt(NewValue));
	};
	Cb.OnObjectOwnershipChanged = [](uint32_t ObjectId, int NewOwner, int PreviousOwner) {
		E2eEmit("EVT OWNER " + std::to_string(ObjectId) + " " + std::to_string(NewOwner) + " " + std::to_string(PreviousOwner));
	};
	Cb.OnObjectOwnershipRejected = [](uint32_t ObjectId, int CurrentOwner, uint8_t Reason) {
		E2eEmit("EVT REJECT " + std::to_string(ObjectId) + " " + std::to_string(CurrentOwner) + " " + std::to_string(static_cast<int>(Reason)));
	};
	Cb.OnObjectStateUpdate = [this](const Core::ObjectStateUpdate& Update) { ObjectStates[Update.State.ObjectId] = Update; };
	Cb.OnSystemClientVariableChanged = [](int ClientNo, const std::string& Name, const std::optional<std::string>& OldValue,
										   const std::optional<std::string>& NewValue) {
		E2eEmit("EVT SYSVAR " + std::to_string(ClientNo) + " " + E2eHex(Name) + " " + E2eHexOpt(OldValue) + " " + E2eHexOpt(NewValue));
	};
	Cb.OnRoomPoseUpdate = [this](const Core::RemoteRoomPoseUpdate& Update) {
		++PoseUpdateCount;
		if (bSmooth)
		{
			Estimator.OnRoomBroadcast(Update.BroadcastTime, Update.ReceiveTime);
		}
		for (const Wire::ClientTransformData& Remote : Update.Clients)
		{
			RemotePoses[Remote.ClientNo] = Remote;
			if (bSmooth)
			{
				std::unique_ptr<Core::RemotePoseInterpolator>& Interp = Interpolators[Remote.ClientNo];
				if (!Interp)
				{
					Interp.reset(new Core::RemotePoseInterpolator());
					Interp->InitializeForAvatar(&Estimator, SmoothSettings, Config.TransformSendRate, 8);
				}
				Interp->AddSnapshot(Remote, Update.ReceiveTime);
			}
		}
	};
}

void Agent::StartReader()
{
	std::thread Reader([this]() {
		std::string Line;
		int C = 0;
		while ((C = std::fgetc(stdin)) != EOF)
		{
			if (C == '\n')
			{
				std::lock_guard<std::mutex> Lock(CommandMutex);
				Commands.push_back(Line);
				Line.clear();
			}
			else
			{
				Line.push_back(static_cast<char>(C));
			}
		}
		std::lock_guard<std::mutex> Lock(CommandMutex);
		Commands.push_back("quit");
	});
	Reader.detach();
}

void Agent::GameLoop()
{
	while (!bQuit.load())
	{
		std::vector<std::string> Pending;
		{
			std::lock_guard<std::mutex> Lock(CommandMutex);
			while (!Commands.empty())
			{
				Pending.push_back(Commands.front());
				Commands.pop_front();
			}
		}
		for (const std::string& Line : Pending)
		{
			ExecuteCommand(Line);
		}
		const double Now = E2eNowSeconds();
		++LoopCount;
		Sync.Tick(Now);
		if (bAutoPose)
		{
			if (bWorldPose)
			{
				Sync.UpdateLocalPoseFromWorld(MakeSource(Now), Now);
			}
			else
			{
				Sync.UpdateLocalPose(CurrentPoseAt(Now), Now);
			}
		}
		if (bSmooth)
		{
			TickInterpolators(Now);
		}
		for (std::map<uint32_t, ObjectHold>::iterator It = Holds.begin(); It != Holds.end(); ++It)
		{
			if (!It->second.bActive)
			{
				continue;
			}
			Wire::Vec3 Position = It->second.Base;
			if (It->second.bMove)
			{
				Position.X += static_cast<float>(0.3 * std::sin(std::fmod(Now, 2.0) * 3.0));
			}
			Sync.UpdateOwnedObjectPose(It->first, Position, Wire::Quat(), Now);
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
}

void Agent::ExecuteCommand(const std::string& Line)
{
	const std::vector<std::string> T = E2eTokenize(Line);
	if (T.empty())
	{
		return;
	}
	const std::string& Cmd = T[0];
	auto Arg = [&T](size_t Index) -> std::string { return Index < T.size() ? T[Index] : std::string(); };

	if (Cmd == "quit")
	{
		bQuit.store(true);
	}
	else if (Cmd == "ping")
	{
		E2eEmit("RES ping");
	}
	else if (Cmd == "setpose")
	{
		// setpose flags head7 right7 left7 delta4 nvirt virt7*n
		if (T.size() < 1 + 1 + 7 + 7 + 7 + 4 + 1)
		{
			E2eEmit("RES setpose bad-args");
			return;
		}
		size_t I = 1;
		Wire::ClientTransformData Pose;
		Pose.Flags = static_cast<uint8_t>(std::atoi(T[I++].c_str()));
		auto ReadTransform = [&](Wire::TransformData& Out) {
			Out.Position = Wire::Vec3(E2eFloat(T[I]), E2eFloat(T[I + 1]), E2eFloat(T[I + 2]));
			Out.Rotation = Wire::Quat(E2eFloat(T[I + 3]), E2eFloat(T[I + 4]), E2eFloat(T[I + 5]), E2eFloat(T[I + 6]));
			I += 7;
		};
		ReadTransform(Pose.Head);
		ReadTransform(Pose.RightHand);
		ReadTransform(Pose.LeftHand);
		Pose.XrOriginDeltaPosition = Wire::Vec3(E2eFloat(T[I]), E2eFloat(T[I + 1]), E2eFloat(T[I + 2]));
		Pose.XrOriginDeltaYaw = E2eFloat(T[I + 3]);
		I += 4;
		const size_t VirtualCount = static_cast<size_t>(std::atoi(T[I++].c_str()));
		for (size_t V = 0; V < VirtualCount && I + 7 <= T.size(); ++V)
		{
			Wire::TransformData Virtual;
			ReadTransform(Virtual);
			Pose.Virtuals.push_back(Virtual);
		}
		BasePose = Pose;
		E2eEmit("RES setpose ok");
	}
	else if (Cmd == "autopose")
	{
		bAutoPose = Arg(1) != "0";
		E2eEmit("RES autopose ok");
	}
	else if (Cmd == "moving")
	{
		bMoving = true;
		MoveUntil = E2eNowSeconds() + static_cast<double>(E2eFloat(Arg(1)));
		E2eEmit("RES moving ok");
	}
	else if (Cmd == "rate")
	{
		Sync.SetTransformSendRate(E2eFloat(Arg(1)));
		E2eEmit("RES rate ok");
	}
	else if (Cmd == "rpc")
	{
		// rpc fn targets(csv|-) nargs args...
		const std::string Function = E2eUnhex(Arg(1));
		std::vector<int> Targets;
		if (Arg(2) != "-")
		{
			std::istringstream Csv(Arg(2));
			std::string Part;
			while (std::getline(Csv, Part, ','))
			{
				Targets.push_back(std::atoi(Part.c_str()));
			}
		}
		const size_t Count = static_cast<size_t>(std::atoi(Arg(3).c_str()));
		std::vector<std::string> Args;
		for (size_t Index = 0; Index < Count; ++Index)
		{
			Args.push_back(E2eUnhex(Arg(4 + Index)));
		}
		Sync.RpcTo(Function, Args, Targets);
		E2eEmit("RES rpc queued");
	}
	else if (Cmd == "rpcburst")
	{
		// rpcburst fn count : sends <count> broadcast RPCs back to back (argument = index)
		const std::string Function = E2eUnhex(Arg(1));
		const int Count = std::atoi(Arg(2).c_str());
		for (int Index = 0; Index < Count; ++Index)
		{
			Sync.Rpc(Function, std::vector<std::string>(1, std::to_string(Index)));
		}
		E2eEmit("RES rpcburst queued");
	}
	else if (Cmd == "rpclimit")
	{
		Sync.ConfigureRpcLimit(std::atoi(Arg(1).c_str()), static_cast<double>(E2eFloat(Arg(2))));
		E2eEmit("RES rpclimit ok");
	}
	else if (Cmd == "setglobal")
	{
		const bool bOk = Sync.SetGlobalVariable(E2eUnhex(Arg(1)), E2eUnhex(Arg(2)));
		E2eEmit(std::string("RES setglobal ") + (bOk ? "ok" : "fail"));
	}
	else if (Cmd == "setclient")
	{
		bool bOk = false;
		if (T.size() >= 4)
		{
			bOk = Sync.SetClientVariable(E2eUnhex(Arg(1)), E2eUnhex(Arg(2)), std::atoi(Arg(3).c_str()));
		}
		else
		{
			bOk = Sync.SetClientVariable(E2eUnhex(Arg(1)), E2eUnhex(Arg(2)));
		}
		E2eEmit(std::string("RES setclient ") + (bOk ? "ok" : "fail"));
	}
	else if (Cmd == "bigset")
	{
		// bigset prefix count : sets <count> global variables prefix_000 .. and reports how many were accepted
		const std::string Prefix = E2eUnhex(Arg(1));
		const int Count = std::atoi(Arg(2).c_str());
		int Accepted = 0;
		for (int Index = 0; Index < Count; ++Index)
		{
			char Suffix[16];
			std::snprintf(Suffix, sizeof(Suffix), "_%03d", Index);
			if (Sync.SetGlobalVariable(Prefix + Suffix, "v"))
			{
				++Accepted;
			}
		}
		E2eEmit("RES bigset " + std::to_string(Accepted));
	}
	else if (Cmd == "clearclient")
	{
		const bool bOk = Sync.ClearMyClientVariables();
		E2eEmit(std::string("RES clearclient ") + (bOk ? "ok" : "fail"));
	}
	else if (Cmd == "stealth")
	{
		Sync.SetStealthMode(Arg(1) != "0");
		E2eEmit("RES stealth ok");
	}
	else if (Cmd == "room")
	{
		Sync.SetRoomId(E2eUnhex(Arg(1)));
		E2eEmit("RES room ok");
	}
	else if (Cmd == "objreg")
	{
		Sync.RegisterObject(static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0)));
		E2eEmit("RES objreg ok");
	}
	else if (Cmd == "objreq")
	{
		Sync.RequestOwnership(static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0)));
		E2eEmit("RES objreq queued");
	}
	else if (Cmd == "objrel")
	{
		Sync.ReleaseOwnership(static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0)));
		E2eEmit("RES objrel queued");
	}
	else if (Cmd == "objhold")
	{
		// objhold id on|off move(0|1) x y z
		const uint32_t Id = static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0));
		ObjectHold& Hold = Holds[Id];
		Hold.bActive = Arg(2) == "on";
		Hold.bMove = Arg(3) != "0";
		Hold.Base = Wire::Vec3(E2eFloat(Arg(4)), E2eFloat(Arg(5)), E2eFloat(Arg(6)));
		E2eEmit("RES objhold ok");
	}
	else if (Cmd == "state")
	{
		std::string Alive;
		for (const int No : Sync.GetAliveClients(false))
		{
			Alive += (Alive.empty() ? "" : ",") + std::to_string(No);
		}
		std::string AliveAll;
		for (const int No : Sync.GetAliveClients(true))
		{
			AliveAll += (AliveAll.empty() ? "" : ",") + std::to_string(No);
		}
		E2eEmit("RES state clientNo=" + std::to_string(Sync.GetClientNo()) + " ready=" + (Sync.IsReady() ? "1" : "0") +
			" connected=" + (Sync.HasServerConnection() ? "1" : "0") + " nvsync=" + (Sync.HasNetworkVariablesSync() ? "1" : "0") +
			" stealth=" + (Sync.IsStealthMode() ? "1" : "0") + " halted=" + (Sync.IsHaltedByVersionMismatch() ? "1" : "0") +
			" alive=" + (Alive.empty() ? "-" : Alive) + " aliveall=" + (AliveAll.empty() ? "-" : AliveAll) +
			" offline=" + (Sync.IsOfflineMode() ? "1" : "0") +
			" room=" + E2eHex(Sync.GetRoomId()) + " device=" + E2eHex(Sync.GetDeviceId()) +
			" gcount=" + std::to_string(Sync.GetAllGlobalVariables().size()) + " readycount=" + std::to_string(ReadyCount));
	}
	else if (Cmd == "stats")
	{
		const Core::NetSyncStats S = Sync.GetStats();
		E2eEmit("RES stats msgs=" + std::to_string(S.MessagesReceived) + " decodeerr=" + std::to_string(S.DecodeErrors) +
			" poseframes=" + std::to_string(S.RoomPoseFramesReceived) + " posedropped=" + std::to_string(S.RoomPoseFramesDropped) +
			" posedelivered=" + std::to_string(S.RoomPosesDelivered) + " posessent=" + std::to_string(S.PosesSent) +
			" ctrlsent=" + std::to_string(S.ControlSent) + " ctrlqdrop=" + std::to_string(S.ControlQueueDrops) +
			" ctrlexpired=" + std::to_string(S.ControlExpired) + " wouldblock=" + std::to_string(S.WouldBlockCount) +
			" forced=" + std::to_string(S.ForcedReconnects) + " rpclimited=" + std::to_string(S.RpcRateLimited) +
			" cpu=" + std::to_string(static_cast<double>(std::clock()) / static_cast<double>(CLOCKS_PER_SEC)) +
			" remotes=" + std::to_string(RemotePoses.size()) + " poseupdates=" + std::to_string(PoseUpdateCount) + " loops=" + std::to_string(LoopCount));
	}
	else if (Cmd == "getpose")
	{
		const int No = std::atoi(Arg(1).c_str());
		const std::map<int, Wire::ClientTransformData>::const_iterator It = RemotePoses.find(No);
		if (It == RemotePoses.end())
		{
			E2eEmit("RES pose " + std::to_string(No) + " none");
			return;
		}
		const Wire::ClientTransformData& P = It->second;
		std::string Virtuals;
		for (const Wire::TransformData& V : P.Virtuals)
		{
			Virtuals += (Virtuals.empty() ? "" : ";") + E2eFormatTransform(V);
		}
		E2eEmit("RES pose " + std::to_string(No) + " flags=" + std::to_string(static_cast<int>(P.Flags)) + " seq=" + std::to_string(P.PoseSeq) +
			" device=" + E2eHex(P.DeviceId) + " head=" + E2eFormatTransform(P.Head) + " right=" + E2eFormatTransform(P.RightHand) +
			" left=" + E2eFormatTransform(P.LeftHand) + " phys=" + E2eFormatTransform(P.Physical) + " virt=" + (Virtuals.empty() ? "-" : Virtuals));
	}
	else if (Cmd == "getglobal")
	{
		bool bFound = false;
		const std::string Value = Sync.GetGlobalVariable(E2eUnhex(Arg(1)), std::string(), &bFound);
		E2eEmit(std::string("RES getglobal ") + (bFound ? "1 " : "0 ") + E2eHex(Value));
	}
	else if (Cmd == "getclient")
	{
		bool bFound = false;
		const std::string Value = Sync.GetClientVariable(E2eUnhex(Arg(1)), std::atoi(Arg(2).c_str()), std::string(), &bFound);
		E2eEmit(std::string("RES getclient ") + (bFound ? "1 " : "0 ") + E2eHex(Value));
	}
	else if (Cmd == "devof")
	{
		E2eEmit("RES devof " + E2eHex(Sync.GetDeviceIdByClientNo(std::atoi(Arg(1).c_str()))));
	}
	else if (Cmd == "noof")
	{
		E2eEmit("RES noof " + std::to_string(Sync.GetClientNoByDeviceId(E2eUnhex(Arg(1)))));
	}
	else if (Cmd == "stealthof")
	{
		E2eEmit(std::string("RES stealthof ") + (Sync.IsClientStealthMode(std::atoi(Arg(1).c_str())) ? "1" : "0"));
	}
	else if (Cmd == "floorreg")
	{
		// floorreg id px py pz qx qy qz qw : registers (or re-registers) a floor owned by this agent
		const uint32_t Id = static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0));
		FloorNode& Node = Floors[Id];
		Node.Pose = E2eReadFloorPose(T, 2);
		Node.bGone = false;
		FloorNode* Owner = &Node;
		const bool bOk = Sync.RegisterMovingFloor(Id, Owner, [Owner](Core::MovingFloorPose& Out) {
			if (Owner->bGone)
			{
				return false;
			}
			Out = Owner->Pose;
			return true;
		});
		E2eEmit(std::string("RES floorreg ") + (bOk ? "ok" : "fail"));
	}
	else if (Cmd == "floormove")
	{
		// floormove id px py pz qx qy qz qw
		const uint32_t Id = static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0));
		const std::map<uint32_t, FloorNode>::iterator It = Floors.find(Id);
		if (It == Floors.end())
		{
			E2eEmit("RES floormove unknown");
			return;
		}
		It->second.Pose = E2eReadFloorPose(T, 2);
		E2eEmit("RES floormove ok");
	}
	else if (Cmd == "floorkill")
	{
		const uint32_t Id = static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0));
		const std::map<uint32_t, FloorNode>::iterator It = Floors.find(Id);
		if (It != Floors.end())
		{
			It->second.bGone = true;
		}
		E2eEmit("RES floorkill ok");
	}
	else if (Cmd == "board")
	{
		const uint32_t Id = static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0));
		E2eEmit(std::string("RES board ") + (Sync.BoardLocalAvatarOnMovingFloor(Id) ? "ok" : "fail"));
	}
	else if (Cmd == "leave")
	{
		Sync.LeaveLocalAvatarFromMovingFloor();
		E2eEmit("RES leave ok");
	}
	else if (Cmd == "floorstate")
	{
		bool bFound = false;
		const std::string Var = Sync.GetSystemClientVariable("movingFloor", std::string(), &bFound);
		E2eEmit("RES floorstate local=" + std::to_string(Sync.GetLocalMovingFloorId()) + " on=" + (Sync.IsLocalAvatarOnMovingFloor() ? "1" : "0") +
			" var=" + (bFound ? E2eHex(Var) : std::string("~")));
	}
	else if (Cmd == "floorof")
	{
		E2eEmit("RES floorof " + std::to_string(Sync.GetMovingFloorIdForClient(std::atoi(Arg(1).c_str()))));
	}
	else if (Cmd == "worldpose")
	{
		// worldpose on|off : send BasePose as a WORLD pose through UpdateLocalPoseFromWorld (floor localisation)
		bWorldPose = Arg(1) != "off" && Arg(1) != "0";
		E2eEmit("RES worldpose ok");
	}
	else if (Cmd == "setphys")
	{
		// setphys x y z yawDegrees : rig-local physical pose used by the world pose path on a floor
		PhysicalLocal.Position = Wire::Vec3(E2eFloat(Arg(1)), E2eFloat(Arg(2)), E2eFloat(Arg(3)));
		PhysicalLocal.Rotation = Wire::QuaternionFromYawDegrees(E2eFloat(Arg(4)));
		E2eEmit("RES setphys ok");
	}
	else if (Cmd == "smooth")
	{
		bSmooth = Arg(1) != "off" && Arg(1) != "0";
		if (!bSmooth)
		{
			Interpolators.clear();
		}
		E2eEmit("RES smooth ok");
	}
	else if (Cmd == "getsmooth")
	{
		const int No = std::atoi(Arg(1).c_str());
		const std::map<int, std::unique_ptr<Core::RemotePoseInterpolator>>::const_iterator It = Interpolators.find(No);
		if (It == Interpolators.end() || !It->second->HasAnySnapshot())
		{
			E2eEmit("RES smoothed " + std::to_string(No) + " none");
			return;
		}
		const Core::RemotePoseOutput& O = It->second->Output();
		auto Td = [](const Core::PoseSampleData& S) {
			Wire::TransformData Out;
			Out.Position = S.Position;
			Out.Rotation = S.Rotation;
			return E2eFormatTransform(Out);
		};
		E2eEmit("RES smoothed " + std::to_string(No) + " floorlocal=" + (O.MovingFloorLocal ? "1" : "0") + " applied=" + (O.Applied ? "1" : "0") +
			" held=" + (O.bFloorHeld ? "1" : "0") + " head=" + Td(O.Head.Pose) + " headlocal=" + Td(O.Head.LocalPose) + " right=" + Td(O.RightHand.Pose) +
			" phys=" + Td(O.Physical.Pose) + " presence=" + (O.bHumanPresenceBound ? Td(O.HumanPresence) : std::string("-")));
	}
	else if (Cmd == "getsys")
	{
		// getsys name clientNo
		bool bFound = false;
		const std::string Value = Sync.GetSystemClientVariable(E2eUnhex(Arg(1)), std::atoi(Arg(2).c_str()), std::string(), &bFound);
		E2eEmit(std::string("RES getsys ") + (bFound ? "1 " : "0 ") + E2eHex(Value));
	}
	else if (Cmd == "getobj")
	{
		const uint32_t Id = static_cast<uint32_t>(std::strtoul(Arg(1).c_str(), nullptr, 0));
		const std::map<uint32_t, Core::ObjectStateUpdate>::const_iterator It = ObjectStates.find(Id);
		std::string State = "none";
		if (It != ObjectStates.end())
		{
			char Buffer[256];
			std::snprintf(Buffer, sizeof(Buffer), "seq=%u pos=%.4f,%.4f,%.4f owner=%d", static_cast<unsigned>(It->second.State.PoseSeq),
				static_cast<double>(It->second.State.Position.X), static_cast<double>(It->second.State.Position.Y),
				static_cast<double>(It->second.State.Position.Z), It->second.State.OwnerClientNo);
			State = Buffer;
		}
		E2eEmit("RES obj " + std::to_string(Id) + " owner=" + std::to_string(Sync.GetObjectOwner(Id)) + " mine=" +
			(Sync.IsObjectOwnedByMe(Id) ? "1" : "0") + " " + State);
	}
	else
	{
		E2eEmit("RES unknown-command " + Cmd);
	}
}

bool Agent::Run(int Argc, char** Argv)
{
	Config.DeviceId = "e2e-cpp-device";
	for (int Index = 1; Index < Argc; ++Index)
	{
		const std::string Option = Argv[Index];
		auto Next = [&]() -> std::string { return Index + 1 < Argc ? std::string(Argv[++Index]) : std::string(); };
		if (Option == "--host")
		{
			Config.ServerHost = Next();
		}
		else if (Option == "--control")
		{
			Config.ControlPort = static_cast<uint16_t>(std::atoi(Next().c_str()));
		}
		else if (Option == "--transform")
		{
			Config.TransformPort = static_cast<uint16_t>(std::atoi(Next().c_str()));
		}
		else if (Option == "--pub")
		{
			Config.PubPort = static_cast<uint16_t>(std::atoi(Next().c_str()));
		}
		else if (Option == "--room")
		{
			Config.RoomId = Next();
		}
		else if (Option == "--device")
		{
			Config.DeviceId = Next();
		}
		else if (Option == "--stealth")
		{
			Config.bStealthMode = Next() != "0";
		}
		else if (Option == "--rate")
		{
			Config.TransformSendRate = E2eFloat(Next());
		}
		else if (Option == "--version")
		{
			Config.ClientVersion = Next();
		}
		else if (Option == "--silence")
		{
			Config.ServerSilenceTimeoutSeconds = static_cast<double>(E2eFloat(Next()));
		}
		else if (Option == "--verbose")
		{
			bVerbose = true;
		}
		else if (Option == "--no-autopose")
		{
			bAutoPose = false;
		}
		else if (Option == "--offline")
		{
			Config.bOfflineMode = Next() != "0";
		}
		else
		{
			std::fprintf(stderr, "unknown option %s\n", Option.c_str());
			return false;
		}
	}

	Sync.SetLogCallback([this](int Level, const std::string& Message) {
		if (Level >= Net::LogWarning || bVerbose)
		{
			std::fprintf(stderr, "[core %d] %s\n", Level, Message.c_str());
		}
	});
	InstallCallbacks();

	// Default avatar: head at 1.6 m, no hands.
	BasePose.Flags = Wire::PoseFlags::PhysicalValid | Wire::PoseFlags::HeadValid;
	BasePose.Head.Position = Wire::Vec3(0.0f, 1.6f, 0.0f);

	if (!Sync.Start(Config))
	{
		std::fprintf(stderr, "Start failed\n");
		return false;
	}
	std::atomic<bool> bStopPump{false};
	std::thread PumpThread([this, &bStopPump]() {
		while (!bStopPump.load())
		{
			if (!Sync.PumpNetwork(E2eNowSeconds()))
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
	});
	StartReader();
	E2eEmit("EVT STARTED");
	GameLoop();
	bStopPump.store(true);
	PumpThread.join();
	Sync.Stop();
	return true;
}

} // namespace

int main(int Argc, char** Argv)
{
	// Deliberately leaked and left via _Exit: the stdin reader thread is blocked in read(2) and a normal
	// exit() would wait for it. The core was already stopped inside Run().
	Agent* TheAgent = new Agent();
	const bool bOk = TheAgent->Run(Argc, Argv);
	std::fflush(stdout);
	std::fflush(stderr);
#if defined(__SANITIZE_ADDRESS__)
	__lsan_do_leak_check();
#endif
	std::_Exit(bOk ? 0 : 1);
}
