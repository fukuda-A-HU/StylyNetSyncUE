// offline_unit_test.cpp
// Unit tests of NetSyncClientConfig::bOfflineMode (Unity NetSyncManager._offlineMode). Expected behaviour is taken
// from the original sources:
//   NetSyncManager.cs:917   OfflineConnectionManager instead of ConnectionManager
//   NetSyncManager.cs:970   OnConnectionEstablished: OnLocalClientNoAssigned(1), initial sync complete, Ready check
//   NetSyncManager.cs:1220  StartNetworking: Connect("", 0, 0, 0, room), no discovery
//   NetworkVariableManager.cs:139 / :254  Set*Variable: write locally, fire the event when the value changed
//   RPCManager.cs:104       TrySendNow: loop back to self for broadcast / targets containing our client number
//   OfflineConnectionManager.cs  every send is accepted and dropped, Connect fires OnConnectionEstablished once
// No server, no sockets: the socket factory handed to the core must never be called.

#include "NetSyncClientCore.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace StylyNetSync;
using namespace StylyNetSync::Core;

namespace
{

int GFailures = 0;
int GChecks = 0;

#define CHECK(Cond)                                                                                                   \
	do                                                                                                                \
	{                                                                                                                 \
		++GChecks;                                                                                                    \
		if (!(Cond))                                                                                                  \
		{                                                                                                             \
			++GFailures;                                                                                              \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #Cond);                                               \
		}                                                                                                             \
	} while (0)

struct Harness
{
	int FactoryCalls = 0;
	NetSyncClientCore Core;
	std::vector<std::string> Events;
	std::vector<std::string> Warnings;
	double Now = 0.0;
	// Optional behaviour hooks.
	std::function<void(int, const std::string&)> OnRpcHook;

	Harness()
		: Core([this]() -> std::unique_ptr<Net::IStreamSocket> {
			  ++FactoryCalls;
			  return nullptr;
		  })
	{
		Core.SetLogCallback([this](int Level, const std::string& Text) {
			if (Level >= Net::LogWarning)
			{
				Warnings.push_back(Text);
			}
		});
		NetSyncCallbacks& Cb = Core.Callbacks;
		Cb.OnReady = [this]() { Events.push_back("READY"); };
		Cb.OnConnectionStateChanged = [this](bool bConnected) { Events.push_back(bConnected ? "CONN1" : "CONN0"); };
		Cb.OnLocalClientNoAssigned = [this](int No) { Events.push_back("LOCALNO" + std::to_string(No)); };
		Cb.OnAvatarConnected = [this](int No) { Events.push_back("AV+" + std::to_string(No)); };
		Cb.OnAvatarDisconnected = [this](int No) { Events.push_back("AV-" + std::to_string(No)); };
		Cb.OnRpcReceived = [this](int Sender, const std::string& Function, const std::vector<std::string>& Args) {
			std::string Line = "RPC" + std::to_string(Sender) + ":" + Function;
			for (const std::string& Arg : Args)
			{
				Line += ":" + Arg;
			}
			Events.push_back(Line);
			if (OnRpcHook)
			{
				OnRpcHook(Sender, Function);
			}
		};
		Cb.OnGlobalVariableChanged = [this](const std::string& Name, const std::optional<std::string>& Old, const std::optional<std::string>& New) {
			Events.push_back("G:" + Name + ":" + (Old ? *Old : "~") + ":" + (New ? *New : "~"));
		};
		Cb.OnClientVariableChanged = [this](int No, const std::string& Name, const std::optional<std::string>& Old, const std::optional<std::string>& New) {
			Events.push_back("C" + std::to_string(No) + ":" + Name + ":" + (Old ? *Old : "~") + ":" + (New ? *New : "~"));
		};
		Cb.OnObjectOwnershipChanged = [this](uint32_t Id, int New, int Old) {
			Events.push_back("OWN:" + std::to_string(Id) + ":" + std::to_string(New) + ":" + std::to_string(Old));
		};
	}

	NetSyncClientConfig Config() const
	{
		NetSyncClientConfig C;
		C.DeviceId = "offline-test-device";
		C.RoomId = "offline_room";
		C.bOfflineMode = true;
		return C;
	}

	bool Start() { return Core.Start(Config()); }

	void Tick()
	{
		Now += 0.016;
		Core.Tick(Now);
	}

	int Count(const std::string& Prefix) const
	{
		int N = 0;
		for (const std::string& E : Events)
		{
			if (E.compare(0, Prefix.size(), Prefix) == 0)
			{
				++N;
			}
		}
		return N;
	}

	bool Has(const std::string& Event) const
	{
		for (const std::string& E : Events)
		{
			if (E == Event)
			{
				return true;
			}
		}
		return false;
	}
};

void TestConnectSequence()
{
	Harness H;
	CHECK(H.Start());
	CHECK(H.Core.IsOfflineMode() && H.Core.IsRunning());
	// Nothing happens before the first Tick: no connection, no clientNo, not Ready, no callbacks.
	CHECK(!H.Core.IsReady() && !H.Core.HasServerConnection() && H.Core.GetClientNo() == 0 && !H.Core.HasHandshake());
	CHECK(H.Events.empty());

	// The network pump has nothing to do and never builds a socket.
	for (int I = 0; I < 5; ++I)
	{
		CHECK(!H.Core.PumpNetwork(H.Now + I));
	}
	H.Tick();
	CHECK(!H.Core.PumpNetwork(H.Now));
	CHECK(H.FactoryCalls == 0);

	// First Tick: connection, client number 1, initial sync, then OnReady (once), in this order.
	CHECK(H.Events.size() == 3);
	CHECK(H.Events.size() == 3 && H.Events[0] == "CONN1" && H.Events[1] == "LOCALNO1" && H.Events[2] == "READY");
	CHECK(H.Core.IsReady() && H.Core.HasServerConnection() && H.Core.HasHandshake() && H.Core.HasNetworkVariablesSync());
	CHECK(H.Core.GetClientNo() == 1);
	CHECK(H.Core.GetRoomId() == "offline_room" && H.Core.GetDeviceId() == "offline-test-device");
	CHECK(H.Core.GetAliveClients(false) == std::vector<int>(1, 1));
	CHECK(H.Core.GetAliveClients(true) == std::vector<int>(1, 1));
	for (int I = 0; I < 10; ++I)
	{
		H.Tick();
	}
	CHECK(H.Events.size() == 3); // nothing else ever happens
	CHECK(H.Core.GetStats().MessagesReceived == 0 && H.Core.GetStats().ControlSent == 0);
	CHECK(H.FactoryCalls == 0);

	// Stop / Start again: a fresh offline session.
	H.Core.Stop();
	CHECK(!H.Core.IsRunning() && !H.Core.IsReady());
	H.Events.clear();
	CHECK(H.Start());
	H.Tick();
	CHECK(H.Events.size() == 3 && H.Events[2] == "READY" && H.Core.GetClientNo() == 1);
	H.Core.Stop();
	CHECK(H.FactoryCalls == 0);

}

void TestRpc()
{
	Harness H;
	CHECK(H.Start());
	// RPCs issued before Ready wait in the pending queue (RPCManager.SendTo) and are flushed once Ready.
	H.Core.Rpc("early", std::vector<std::string>(1, "x"));
	CHECK(H.Count("RPC") == 0);
	H.Tick(); // connects, becomes Ready, flushes (loops back)
	H.Tick(); // delivery
	CHECK(H.Has("RPC1:early:x"));
	CHECK(H.Count("RPC") == 1);

	H.Events.clear();
	// Broadcast: delivered to ourselves with sender == our client number, arguments unchanged.
	H.Core.Rpc("hello", std::vector<std::string>{"a", "b c", ""});
	CHECK(H.Count("RPC") == 0); // delivered by the next Tick, not synchronously
	H.Tick();
	CHECK(H.Events.size() == 1 && H.Events[0] == "RPC1:hello:a:b c:");

	H.Events.clear();
	// Targeted: delivered only when the list contains our client number (once), dropped otherwise.
	H.Core.RpcTo("only_me", std::vector<std::string>(), 1);
	H.Core.RpcTo("only_other", std::vector<std::string>(), 2);
	H.Core.RpcTo("both", std::vector<std::string>(), std::vector<int>{2, 1, 3});
	H.Core.RpcTo("empty_list_is_broadcast", std::vector<std::string>(), std::vector<int>());
	H.Tick();
	CHECK(H.Events.size() == 3);
	CHECK(H.Has("RPC1:only_me") && H.Has("RPC1:both") && H.Has("RPC1:empty_list_is_broadcast") && !H.Has("RPC1:only_other"));

	H.Events.clear();
	// System RPCs are internal and never delivered to the public callback.
	H.Core.Rpc("@system:internal", std::vector<std::string>());
	H.Tick();
	CHECK(H.Events.empty());

	// An RPC sent from inside a callback is delivered by the next Tick.
	H.OnRpcHook = [&H](int, const std::string& Function) {
		if (Function == "ping")
		{
			H.Core.Rpc("pong", std::vector<std::string>());
		}
	};
	H.Core.Rpc("ping", std::vector<std::string>());
	H.Tick();
	CHECK(H.Events.size() == 1 && H.Events[0] == "RPC1:ping");
	H.Tick();
	CHECK(H.Events.size() == 2 && H.Events[1] == "RPC1:pong");
	H.OnRpcHook = nullptr;

	// The rate limiter still applies before the loop back: 3 per second, the rest is dropped.
	H.Events.clear();
	H.Now += 5.0;
	H.Tick();
	H.Core.ConfigureRpcLimit(3, 1.0, 0.0);
	for (int I = 0; I < 6; ++I)
	{
		H.Core.Rpc("burst", std::vector<std::string>(1, std::to_string(I)));
	}
	H.Tick();
	CHECK(H.Count("RPC1:burst") == 3);
	CHECK(H.Core.GetStats().RpcRateLimited == 3);
	H.Core.ConfigureRpcLimit(0, 1.0, 0.0); // disabled
	H.Events.clear();
	for (int I = 0; I < 40; ++I)
	{
		H.Core.Rpc("free", std::vector<std::string>());
	}
	for (int I = 0; I < 6; ++I)
	{
		H.Tick();
	}
	CHECK(H.Count("RPC1:free") == 40);
	CHECK(H.FactoryCalls == 0);
	H.Core.Stop();
}

void TestNetworkVariables()
{
	Harness H;
	CHECK(H.Start());
	// A client variable set before the connection waits for the client number and is applied during the
	// connect (before OnReady).
	CHECK(H.Core.SetClientVariable("early", "e"));
	CHECK(H.Events.empty());
	H.Tick();
	CHECK(H.Events.size() == 4);
	CHECK(H.Events.size() == 4 && H.Events[0] == "CONN1" && H.Events[1] == "LOCALNO1" && H.Events[2] == "C1:early:~:e" && H.Events[3] == "READY");
	CHECK(H.Core.GetClientVariable("early") == "e");
	H.Events.clear();

	// Global variables: stored and announced synchronously, only when the value changed.
	CHECK(H.Core.SetGlobalVariable("score", "1"));
	CHECK(H.Events.size() == 1 && H.Events[0] == "G:score:~:1"); // fired inside the call, no Tick needed
	CHECK(H.Core.SetGlobalVariable("score", "1"));
	CHECK(H.Events.size() == 1);
	CHECK(H.Core.SetGlobalVariable("score", "2"));
	CHECK(H.Events.size() == 2 && H.Events[1] == "G:score:1:2");
	CHECK(H.Core.SetGlobalVariable("empty", ""));
	CHECK(H.Events.size() == 3 && H.Events[2] == "G:empty:~:"); // new variable with an empty value is a change
	bool bFound = false;
	CHECK(H.Core.GetGlobalVariable("score", "d", &bFound) == "2" && bFound);
	CHECK(H.Core.GetGlobalVariable("nope", "d", &bFound) == "d" && !bFound);
	CHECK(H.Core.GetAllGlobalVariables().size() == 2);

	// Own and foreign client variables (there is no server that could refuse a foreign number).
	H.Events.clear();
	CHECK(H.Core.SetClientVariable("mine", "m"));
	CHECK(H.Core.SetClientVariable("theirs", "t", 5));
	CHECK(H.Core.SetClientVariable("theirs", "t", 5)); // unchanged: no event
	CHECK(H.Events.size() == 2 && H.Events[0] == "C1:mine:~:m" && H.Events[1] == "C5:theirs:~:t");
	CHECK(H.Core.GetClientVariable("mine") == "m" && H.Core.GetClientVariable("mine", 1) == "m");
	CHECK(H.Core.GetClientVariable("theirs", 5) == "t" && H.Core.GetClientVariable("theirs", 1, "none") == "none");
	CHECK(H.Core.GetAllClientVariables(1).size() == 2 && H.Core.GetAllClientVariables(5).size() == 1);

	// Validation (names 1..64, values 0..1024 UTF-16 units) and the 100 variable limits are unchanged.
	CHECK(!H.Core.SetGlobalVariable("", "x"));
	CHECK(!H.Core.SetGlobalVariable(std::string(65, 'n'), "x"));
	CHECK(!H.Core.SetGlobalVariable("big", std::string(1025, 'v')));
	CHECK(H.Core.SetGlobalVariable("big", std::string(1024, 'v')));
	int GlobalAccepted = 0;
	for (int I = 0; I < 120; ++I)
	{
		if (H.Core.SetGlobalVariable("g" + std::to_string(I), "1"))
		{
			++GlobalAccepted;
		}
	}
	CHECK(GlobalAccepted == 100 - 3); // score, empty, big already exist
	CHECK(H.Core.SetGlobalVariable("score", "3")); // existing names can still change at the limit
	CHECK(H.Core.GetAllGlobalVariables().size() == 100);

	// ClearMyClientVariables: local clear + one removal event per variable (new value null); accepted offline.
	H.Events.clear();
	CHECK(H.Core.ClearMyClientVariables());
	CHECK(H.Events.size() == 2 && H.Has("C1:early:e:~") && H.Has("C1:mine:m:~"));
	CHECK(H.Core.GetAllClientVariables(1).empty());
	CHECK(H.Core.GetAllClientVariables(5).size() == 1); // other clients are untouched
	CHECK(H.Core.GetStats().ControlSent == 0 && H.FactoryCalls == 0);

	// Clear-on-start also works without a server.
	{
		Harness Clear;
		NetSyncClientConfig C = Clear.Config();
		C.bClearClientVariablesOnStart = true;
		CHECK(Clear.Core.Start(C));
		CHECK(Clear.Core.SetClientVariable("queued", "q"));
		Clear.Tick();
		// The clear runs first (during the connect), the queued variable is applied afterwards or dropped
		// together with the clear exactly like the online core (FlushPendingSelfOperations).
		CHECK(Clear.Core.IsReady());
		Clear.Core.Stop();
	}
	H.Core.Stop();
}

void TestObjectsPosesStealth()
{
	Harness H;
	CHECK(H.Start());
	H.Tick();
	H.Events.clear();

	// Ownership requests are accepted and dropped (OfflineConnectionManager.TryEnqueueControl): nothing changes.
	H.Core.RegisterObject(42);
	H.Core.RequestOwnership(42);
	H.Tick();
	H.Core.ReleaseOwnership(42);
	H.Tick();
	CHECK(H.Core.GetObjectOwner(42) == 0 && !H.Core.IsObjectOwnedByMe(42));
	CHECK(H.Events.empty());
	CHECK(!H.Core.UpdateOwnedObjectPose(42, Wire::Vec3(), Wire::Quat(), H.Now));

	// Local poses are accepted (the send policy runs) and dropped.
	Wire::ClientTransformData Pose;
	Pose.Flags = Wire::PoseFlags::PhysicalValid | Wire::PoseFlags::HeadValid;
	Pose.Head.Position = Wire::Vec3(0.0f, 1.6f, 0.0f);
	CHECK(H.Core.UpdateLocalPose(Pose, H.Now + 1.0));
	CHECK(H.Core.GetStats().PosesSent == 1);
	Pose.Head.Position.X = 1.0f;
	CHECK(H.Core.UpdateLocalPose(Pose, H.Now + 2.0));
	CHECK(H.Core.GetStats().PosesSent == 2);

	// No remote clients ever appear.
	for (int I = 0; I < 5; ++I)
	{
		H.Tick();
	}
	CHECK(H.Count("AV") == 0 && H.Core.GetClientNoByDeviceId("someone") == 0 && H.Core.GetDeviceIdByClientNo(2).empty());
	H.Core.Stop();

	// Stealth: configured flag is kept, no poses are produced, still ready as client 1.
	Harness S;
	NetSyncClientConfig C = S.Config();
	C.bStealthMode = true;
	CHECK(S.Core.Start(C));
	S.Tick();
	CHECK(S.Core.IsReady() && S.Core.IsStealthMode() && S.Core.GetClientNo() == 1);
	CHECK(!S.Core.UpdateLocalPose(Pose, S.Now + 1.0));
	// Unity: the local client is only excluded when its stealth flag is known from a server mapping.
	CHECK(S.Core.GetAliveClients(false) == std::vector<int>(1, 1));
	CHECK(S.FactoryCalls == 0);
	S.Core.Stop();
}

void TestRoomSwitch()
{
	Harness H;
	CHECK(H.Start());
	H.Tick();
	CHECK(H.Core.SetGlobalVariable("g", "1"));
	CHECK(H.Core.SetClientVariable("c", "1"));
	H.Events.clear();

	// SetRoomId: hard reconnect. Room scoped state is cleared; the connection is re-established on the next
	// Tick (Unity: Disconnect + StartNetworking -> OnConnectionEstablished -> clientNo 1 again).
	H.Core.SetRoomId("other_room");
	CHECK(H.Core.GetRoomId() == "other_room");
	CHECK(!H.Core.IsReady() && !H.Core.HasServerConnection() && H.Core.GetClientNo() == 0);
	CHECK(H.Core.GetAllGlobalVariables().empty() && H.Core.GetAllClientVariables(1).empty());
	CHECK(H.Events.size() == 1 && H.Events[0] == "CONN0");
	H.Tick();
	CHECK(H.Events.size() == 4 && H.Events[1] == "CONN1" && H.Events[2] == "LOCALNO1" && H.Events[3] == "READY");
	CHECK(H.Core.IsReady() && H.Core.GetClientNo() == 1);
	CHECK(H.FactoryCalls == 0);
	// The same room id is ignored.
	H.Events.clear();
	H.Core.SetRoomId("other_room");
	H.Tick();
	CHECK(H.Events.empty());
	// Variables work in the new room.
	CHECK(H.Core.SetGlobalVariable("g", "2"));
	CHECK(H.Events.size() == 1 && H.Events[0] == "G:g:~:2");
	H.Core.Stop();

	// Calls on a stopped core fail / do nothing.
	CHECK(!H.Core.SetGlobalVariable("x", "1") && !H.Core.SetClientVariable("x", "1") && !H.Core.ClearMyClientVariables());
}

} // namespace

int main()
{
	TestConnectSequence();
	TestRpc();
	TestNetworkVariables();
	TestObjectsPosesStealth();
	TestRoomSwitch();
	std::printf("%d checks, %d failures\n", GChecks, GFailures);
	if (GFailures == 0)
	{
		std::printf("OFFLINE UNIT TESTS PASSED\n");
		return 0;
	}
	return 1;
}
