// discovery_unit_test.cpp
// Deterministic unit tests of ServerDiscovery with fake sockets and a fake clock.

#include "NetSyncDiscovery.h"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace StylyNetSync;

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

const char* const GoodReply = "STYLY-NETSYNC3|5555|5557|5556|8800|TestServer";

struct Host
{
	enum class Kind
	{
		Refuse,
		Hang,
		Reply,
		Silent,
		CloseAtOnce
	};
	Kind HostKind = Kind::Refuse;
	std::vector<std::string> Chunks;
};

struct DgramState
{
	std::string BindIp;
	bool Opened = false;
	bool Closed = false;
	std::vector<std::pair<std::string, std::string>> Sent; // (destination, payload)
	std::deque<std::pair<std::string, std::string>> Inbox;  // (sender ip, payload)
};

struct FakeNet
{
	std::map<std::string, Host> Hosts;
	std::vector<std::string> ConnectOrder;
	int StreamCreated = 0;
	int OpenStreams = 0;
	int MaxOpenStreams = 0;
	std::deque<DgramState> Dgrams;
	int OpenDgrams = 0;
};

class FakeStream : public Net::IStreamSocket
{
public:
	explicit FakeStream(FakeNet& InNet) : Network(InNet) { ++Network.StreamCreated; }
	~FakeStream() override { Close(); }

	bool BeginConnect(const std::string& HostName, uint16_t, std::string&) override
	{
		Network.ConnectOrder.push_back(HostName);
		auto It = Network.Hosts.find(HostName);
		Target = It != Network.Hosts.end() ? It->second : Host();
		Open = true;
		++Network.OpenStreams;
		Network.MaxOpenStreams = (std::max)(Network.MaxOpenStreams, Network.OpenStreams);
		return true;
	}
	Net::ConnectStatus PollConnect(std::string& Error) override
	{
		if (Target.HostKind == Host::Kind::Refuse)
		{
			Error = "refused";
			return Net::ConnectStatus::Failed;
		}
		return Target.HostKind == Host::Kind::Hang ? Net::ConnectStatus::InProgress : Net::ConnectStatus::Connected;
	}
	Net::IoResult Send(const uint8_t*, size_t Size) override
	{
		Net::IoResult R;
		R.Status = Net::IoStatus::Ok;
		R.Bytes = Size;
		return R;
	}
	Net::IoResult Recv(uint8_t* Buffer, size_t Capacity) override
	{
		Net::IoResult R;
		if (Target.HostKind == Host::Kind::CloseAtOnce)
		{
			R.Status = Net::IoStatus::Closed;
			return R;
		}
		if (Target.HostKind == Host::Kind::Reply && NextChunk < Target.Chunks.size())
		{
			const std::string& Chunk = Target.Chunks[NextChunk++];
			const size_t N = (std::min)(Chunk.size(), Capacity);
			for (size_t I = 0; I < N; ++I)
			{
				Buffer[I] = static_cast<uint8_t>(Chunk[I]);
			}
			R.Status = Net::IoStatus::Ok;
			R.Bytes = N;
			return R;
		}
		R.Status = Net::IoStatus::WouldBlock;
		return R;
	}
	void Close() override
	{
		if (Open)
		{
			Open = false;
			--Network.OpenStreams;
		}
	}

private:
	FakeNet& Network;
	Host Target;
	bool Open = false;
	size_t NextChunk = 0;
};

class FakeDgram : public Net::IDatagramSocket
{
public:
	explicit FakeDgram(FakeNet& InNet) : Network(InNet)
	{
		Network.Dgrams.emplace_back();
		Index = Network.Dgrams.size() - 1;
	}
	~FakeDgram() override { Close(); }

	bool Open(const std::string& LocalIp, std::string&) override
	{
		State().BindIp = LocalIp;
		State().Opened = true;
		++Network.OpenDgrams;
		return true;
	}
	bool SendTo(const std::string& Ip, uint16_t, const uint8_t* Data, size_t Size) override
	{
		State().Sent.emplace_back(Ip, std::string(reinterpret_cast<const char*>(Data), Size));
		return true;
	}
	bool RecvFrom(uint8_t* Buffer, size_t Capacity, size_t& OutBytes, std::string& OutSenderIp) override
	{
		if (State().Inbox.empty())
		{
			return false;
		}
		const std::pair<std::string, std::string> Item = State().Inbox.front();
		State().Inbox.pop_front();
		OutBytes = (std::min)(Item.second.size(), Capacity);
		for (size_t I = 0; I < OutBytes; ++I)
		{
			Buffer[I] = static_cast<uint8_t>(Item.second[I]);
		}
		OutSenderIp = Item.first;
		return true;
	}
	void Close() override
	{
		if (State().Opened && !State().Closed)
		{
			State().Closed = true;
			--Network.OpenDgrams;
		}
	}

private:
	DgramState& State() { return Network.Dgrams[Index]; }
	FakeNet& Network;
	size_t Index = 0;
};

struct Fixture
{
	FakeNet Network;
	std::vector<Net::LocalIpv4Address> Adapters;
	std::string Cache;
	std::vector<std::string> Saved;
	int Cleared = 0;
	int Callbacks = 0;
	Core::DiscoveredServer Last;
	std::vector<std::string> Warnings;
	std::unique_ptr<Core::ServerDiscovery> Discovery;

	Fixture()
	{
		Core::DiscoveryDependencies Deps;
		Deps.StreamFactory = [this]() { return std::unique_ptr<Net::IStreamSocket>(new FakeStream(Network)); };
		Deps.DatagramFactory = [this]() { return std::unique_ptr<Net::IDatagramSocket>(new FakeDgram(Network)); };
		Deps.LocalAddresses = [this]() { return Adapters; };
		Deps.LoadCachedIp = [this]() { return Cache; };
		Deps.SaveCachedIp = [this](const std::string& Ip) { Saved.push_back(Ip); };
		Deps.ClearCachedIp = [this]() { ++Cleared; };
		Deps.Log = [this](int Level, const std::string& Message) {
			if (Level >= Net::LogWarning)
			{
				Warnings.push_back(Message);
			}
		};
		Deps.OnServerDiscovered = [this](const Core::DiscoveredServer& Server) {
			++Callbacks;
			Last = Server;
		};
		Discovery.reset(new Core::ServerDiscovery(std::move(Deps)));
	}
};

Host ReplyHost(const std::string& Payload)
{
	Host H;
	H.HostKind = Host::Kind::Reply;
	H.Chunks.push_back(Payload);
	return H;
}

void TestHelpers()
{
	Core::DiscoveredServer S;
	CHECK(Core::ParseDiscoveryResponse("STYLY-NETSYNC3|5555|5557|5556|8800|My Server", S));
	CHECK(S.ControlPort == 5555 && S.TransformPort == 5557 && S.PubPort == 5556 && S.RestApiPort == 8800);
	CHECK(S.ServerName == "My Server");
	CHECK(Core::ParseDiscoveryResponse("STYLY-NETSYNC3|1|2|3|4|Name\r\n", S) && S.ServerName == "Name");
	CHECK(Core::ParseDiscoveryResponse("STYLY-NETSYNC3|1|2|3|4|", S) && S.ServerName.empty());
	CHECK(Core::ParseDiscoveryResponse("STYLY-NETSYNC3|1|2|3|4|A|extra", S) && S.ServerName == "A");
	CHECK(!Core::ParseDiscoveryResponse("STYLY-NETSYNC2|1|2|3|4|Name", S));
	CHECK(!Core::ParseDiscoveryResponse("STYLY-NETSYNC3|1|2|3|Name", S));
	CHECK(!Core::ParseDiscoveryResponse("STYLY-NETSYNC3|x|2|3|4|Name", S));
	CHECK(!Core::ParseDiscoveryResponse("STYLY-NETSYNC3|1|2|3||Name", S));
	CHECK(!Core::ParseDiscoveryResponse("", S));
	CHECK(!Core::ParseDiscoveryResponse("garbage", S));

	CHECK(Core::IsValidIpv4("192.168.0.1") && Core::IsValidIpv4("0.0.0.0") && Core::IsValidIpv4("255.255.255.255"));
	CHECK(!Core::IsValidIpv4("") && !Core::IsValidIpv4("1.2.3") && !Core::IsValidIpv4("1.2.3.4.5") &&
	      !Core::IsValidIpv4("256.1.1.1") && !Core::IsValidIpv4("a.b.c.d") && !Core::IsValidIpv4("1.2.3.4 "));

	CHECK(Core::ComputeDirectedBroadcast("192.168.1.106", "255.255.255.0") == "192.168.1.255");
	CHECK(Core::ComputeDirectedBroadcast("192.168.1.106", "") == "192.168.1.255");
	CHECK(Core::ComputeDirectedBroadcast("10.1.2.3", "255.255.0.0") == "10.1.255.255");
	CHECK(Core::ComputeDirectedBroadcast("172.16.5.70", "255.255.255.192") == "172.16.5.127");
	CHECK(Core::ComputeDirectedBroadcast("junk", "255.255.255.0") == "255.255.255.255");
	CHECK(Core::ComputeDirectedBroadcast("10.0.0.1", "junk") == "255.255.255.255");

	const std::vector<std::string> List = Core::BuildSubnetScanList("192.168.7.33");
	CHECK(List.size() == 254);
	CHECK(List[0] == "192.168.7.1" && List[1] == "192.168.7.100" && List[101] == "192.168.7.200" &&
	      List[102] == "192.168.7.2" && List[199] == "192.168.7.99" && List[200] == "192.168.7.201" &&
	      List[253] == "192.168.7.254");
	std::vector<std::string> Sorted = List;
	std::sort(Sorted.begin(), Sorted.end());
	CHECK(std::adjacent_find(Sorted.begin(), Sorted.end()) == Sorted.end());
	CHECK(Core::BuildSubnetScanList("nope").empty());
}

void TestLocalhostTcp()
{
	Fixture F;
	F.Network.Hosts["127.0.0.1"] = ReplyHost(std::string(GoodReply) + "\n");
	F.Discovery->Config.EnableDebugLogs = true;
	CHECK(F.Discovery->Start(0.0));
	CHECK(F.Discovery->IsDiscovering());
	CHECK(!F.Discovery->Start(0.0)); // already discovering
	F.Discovery->Poll(0.01);
	CHECK(F.Discovery->GetState() == Core::DiscoveryState::Found);
	CHECK(F.Discovery->HasResult() && !F.Discovery->IsDiscovering());
	CHECK(F.Callbacks == 1 && F.Last.Ip == "127.0.0.1" && F.Last.ControlPort == 5555 && F.Last.RestApiPort == 8800);
	CHECK(F.Last.ServerName == "TestServer");
	CHECK(F.Saved.empty()); // loopback is not cached
	CHECK(F.Network.OpenStreams == 0 && F.Network.Dgrams.empty());
	CHECK(F.Discovery->OpenSocketCount() == 0);
	F.Discovery->Poll(0.02); // no further callbacks
	CHECK(F.Callbacks == 1);
}

void TestCachedIpAndInvalidCache()
{
	{
		Fixture F;
		F.Cache = "192.168.9.9";
		F.Network.Hosts["127.0.0.1"] = Host(); // refused
		F.Network.Hosts["192.168.9.9"] = ReplyHost(GoodReply); // no newline: accepted at once, like the original
		F.Discovery->Start(0.0);
		for (int I = 0; I < 5 && F.Discovery->IsDiscovering(); ++I)
		{
			F.Discovery->Poll(0.01 * (I + 1));
		}
		CHECK(F.Discovery->HasResult() && F.Last.Ip == "192.168.9.9");
		CHECK(F.Saved.size() == 1 && F.Saved[0] == "192.168.9.9");
		CHECK(F.Network.Dgrams.empty()); // never reached UDP
		CHECK(F.Network.ConnectOrder.size() == 2 && F.Network.ConnectOrder[0] == "127.0.0.1");
	}
	{
		Fixture F;
		F.Cache = "not-an-ip";
		F.Discovery->Start(0.0);
		CHECK(F.Cleared == 1);
		for (int I = 0; I < 5; ++I)
		{
			F.Discovery->Poll(0.01 * (I + 1));
		}
		CHECK(F.Network.ConnectOrder.size() == 1); // only localhost, invalid cache not probed
		CHECK(F.Discovery->IsDiscovering());
		F.Discovery->Stop();
	}
	{
		Fixture F; // localhost and cache disabled: straight to UDP
		F.Cache = "192.168.9.9";
		F.Discovery->Config.TryLocalhost = false;
		F.Discovery->Config.TryCachedIp = false;
		F.Discovery->Start(0.0);
		CHECK(F.Network.StreamCreated == 0);
		CHECK(!F.Network.Dgrams.empty());
		F.Discovery->Stop();
	}
}

void TestConnectTimeoutAndPartialReply()
{
	{
		Fixture F;
		Host Hang;
		Hang.HostKind = Host::Kind::Hang;
		F.Network.Hosts["127.0.0.1"] = Hang;
		F.Discovery->Start(0.0);
		F.Discovery->Poll(0.0);
		F.Discovery->Poll(0.29);
		CHECK(F.Network.OpenStreams == 1 && F.Network.Dgrams.empty());
		F.Discovery->Poll(0.31); // 300 ms connect timeout -> next phase (UDP)
		CHECK(F.Network.OpenStreams == 0 && !F.Network.Dgrams.empty());
		F.Discovery->Stop();
	}
	{
		Fixture F; // reply that never arrives: read timeout is 1 s after the request was sent
		Host Silent;
		Silent.HostKind = Host::Kind::Silent;
		F.Network.Hosts["127.0.0.1"] = Silent;
		F.Discovery->Start(0.0);
		F.Discovery->Poll(0.0);
		F.Discovery->Poll(0.9);
		CHECK(F.Network.OpenStreams == 1);
		F.Discovery->Poll(1.01);
		CHECK(F.Network.OpenStreams == 0 && !F.Network.Dgrams.empty());
		F.Discovery->Stop();
	}
	{
		Fixture F; // peer closes without data
		Host Closer;
		Closer.HostKind = Host::Kind::CloseAtOnce;
		F.Network.Hosts["127.0.0.1"] = Closer;
		F.Discovery->Start(0.0);
		F.Discovery->Poll(0.0);
		CHECK(!F.Network.Dgrams.empty());
		F.Discovery->Stop();
	}
	{
		Fixture F; // reply split over two segments
		Host Split;
		Split.HostKind = Host::Kind::Reply;
		Split.Chunks.push_back("STYLY-NETSYNC3|5555|55");
		Split.Chunks.push_back("57|5556|8800|Split\n");
		F.Network.Hosts["127.0.0.1"] = Split;
		F.Discovery->Start(0.0);
		F.Discovery->Poll(0.0);
		CHECK(F.Discovery->HasResult() && F.Last.TransformPort == 5557 && F.Last.ServerName == "Split");
	}
	{
		Fixture F; // incompatible TCP reply is ignored and discovery continues
		F.Network.Hosts["127.0.0.1"] = ReplyHost("STYLY-NETSYNC2|5555|5557|5556|8800|Old\n");
		F.Discovery->Start(0.0);
		F.Discovery->Poll(0.0);
		CHECK(F.Discovery->IsDiscovering() && !F.Network.Dgrams.empty() && F.Callbacks == 0);
		F.Discovery->Stop();
	}
}

void TestUdp()
{
	Fixture F;
	F.Adapters.push_back({"192.168.0.50", "255.255.255.0"});
	F.Adapters.push_back({"10.1.2.3", "255.255.0.0"});
	F.Discovery->Config.TryLocalhost = false;
	F.Discovery->Start(0.0);
	CHECK(F.Network.Dgrams.size() == 2 && F.Network.OpenDgrams == 2);
	CHECK(F.Network.Dgrams[0].BindIp == "192.168.0.50" && F.Network.Dgrams[1].BindIp == "10.1.2.3");
	CHECK(F.Discovery->OpenSocketCount() == 2);

	F.Discovery->Poll(0.0);
	CHECK(F.Network.Dgrams[0].Sent.size() == 2);
	CHECK(F.Network.Dgrams[0].Sent[0].first == "192.168.0.255" && F.Network.Dgrams[0].Sent[1].first == "255.255.255.255");
	CHECK(F.Network.Dgrams[0].Sent[0].second == "STYLY-NETSYNC-DISCOVER");
	CHECK(F.Network.Dgrams[1].Sent.size() == 2 && F.Network.Dgrams[1].Sent[0].first == "10.1.255.255");
	F.Discovery->Poll(0.05); // inside the 0.1 s interval: no resend
	CHECK(F.Network.Dgrams[0].Sent.size() == 2);
	F.Discovery->Poll(0.1);
	CHECK(F.Network.Dgrams[0].Sent.size() == 4);

	// Incompatible and malformed replies are ignored.
	F.Network.Dgrams[0].Inbox.emplace_back("192.168.0.77", "STYLY-NETSYNC2|1|2|3|4|Old");
	F.Network.Dgrams[1].Inbox.emplace_back("10.1.2.77", "hello");
	F.Discovery->Poll(0.15);
	CHECK(F.Discovery->IsDiscovering() && F.Callbacks == 0);

	// A compatible reply on the second NIC wins.
	F.Network.Dgrams[1].Inbox.emplace_back("10.1.2.99", GoodReply);
	F.Discovery->Poll(0.16);
	CHECK(F.Discovery->HasResult() && F.Last.Ip == "10.1.2.99" && F.Callbacks == 1);
	CHECK(F.Saved.size() == 1 && F.Saved[0] == "10.1.2.99");
	CHECK(F.Network.OpenDgrams == 0 && F.Discovery->OpenSocketCount() == 0);

	// Restart works and clears the old result.
	F.Network.Dgrams.clear();
	CHECK(F.Discovery->Start(1.0));
	CHECK(F.Discovery->IsDiscovering() && !F.Discovery->HasResult());
	F.Discovery->Stop();
	F.Discovery->Stop(); // idempotent
	CHECK(F.Discovery->GetState() == Core::DiscoveryState::Idle && F.Network.OpenDgrams == 0);
}

void TestUdpFallbackAndOptions()
{
	{
		Fixture F; // no adapters: one unbound socket, limited broadcast only
		F.Discovery->Config.TryLocalhost = false;
		F.Discovery->Start(0.0);
		CHECK(F.Network.Dgrams.size() == 1 && F.Network.Dgrams[0].BindIp.empty());
		F.Discovery->Poll(0.0);
		CHECK(F.Network.Dgrams[0].Sent.size() == 1 && F.Network.Dgrams[0].Sent[0].first == "255.255.255.255");
		F.Discovery->Stop();
	}
	{
		Fixture F; // SendLimitedBroadcast off
		F.Adapters.push_back({"192.168.0.50", ""});
		F.Discovery->Config.TryLocalhost = false;
		F.Discovery->Config.SendLimitedBroadcast = false;
		F.Discovery->Start(0.0);
		F.Discovery->Poll(0.0);
		CHECK(F.Network.Dgrams[0].Sent.size() == 1 && F.Network.Dgrams[0].Sent[0].first == "192.168.0.255");
		F.Discovery->Stop();
	}
}

void TestScan()
{
	{
		Fixture F; // nothing answers: all 254 hosts probed, never more than 20 at once, ends Failed
		F.Adapters.push_back({"192.168.5.20", "255.255.255.0"});
		Host Hang;
		Hang.HostKind = Host::Kind::Hang;
		for (int H = 1; H <= 254; ++H)
		{
			F.Network.Hosts["192.168.5." + std::to_string(H)] = Hang;
		}
		F.Discovery->Config.Mode = Core::DiscoveryMode::TcpSubnetScan;
		F.Discovery->Config.TryLocalhost = false;
		F.Discovery->Start(0.0);
		double Now = 0.0;
		for (int Step = 0; Step < 2000 && F.Discovery->IsDiscovering(); ++Step)
		{
			F.Discovery->Poll(Now);
			Now += 0.05;
		}
		CHECK(F.Discovery->GetState() == Core::DiscoveryState::Failed);
		CHECK(F.Network.ConnectOrder.size() == 254);
		CHECK(F.Network.MaxOpenStreams == 20);
		CHECK(F.Network.ConnectOrder[0] == "192.168.5.1" && F.Network.ConnectOrder[1] == "192.168.5.100");
		CHECK(F.Network.OpenStreams == 0 && F.Discovery->OpenSocketCount() == 0);
		CHECK(!F.Warnings.empty());
		CHECK(F.Callbacks == 0 && F.Saved.empty());
	}
	{
		Fixture F; // found in the middle: other probes are closed, IP cached
		F.Adapters.push_back({"192.168.5.20", "255.255.255.0"});
		Host Hang;
		Hang.HostKind = Host::Kind::Hang;
		for (int H = 1; H <= 254; ++H)
		{
			F.Network.Hosts["192.168.5." + std::to_string(H)] = Hang;
		}
		F.Network.Hosts["192.168.5.105"] = ReplyHost(std::string(GoodReply) + "\n");
		F.Discovery->Config.Mode = Core::DiscoveryMode::TcpSubnetScan;
		F.Discovery->Config.TryLocalhost = false;
		F.Discovery->Start(0.0);
		F.Discovery->Poll(0.0);
		F.Discovery->Poll(0.01);
		CHECK(F.Discovery->HasResult() && F.Last.Ip == "192.168.5.105");
		CHECK(F.Saved.size() == 1 && F.Saved[0] == "192.168.5.105");
		CHECK(F.Network.OpenStreams == 0);
	}
	{
		Fixture F; // no adapter: cannot scan
		F.Discovery->Config.Mode = Core::DiscoveryMode::TcpSubnetScan;
		F.Discovery->Config.TryLocalhost = false;
		F.Discovery->Start(0.0);
		CHECK(F.Discovery->GetState() == Core::DiscoveryState::Failed);
	}
}

void TestStopMidFlight()
{
	Fixture F;
	F.Adapters.push_back({"192.168.5.20", "255.255.255.0"});
	Host Hang;
	Hang.HostKind = Host::Kind::Hang;
	for (int H = 1; H <= 254; ++H)
	{
		F.Network.Hosts["192.168.5." + std::to_string(H)] = Hang;
	}
	F.Discovery->Config.Mode = Core::DiscoveryMode::TcpSubnetScan;
	F.Discovery->Config.TryLocalhost = false;
	F.Discovery->Start(0.0);
	F.Discovery->Poll(0.0);
	CHECK(F.Network.OpenStreams == 20);
	F.Discovery->Stop();
	CHECK(F.Network.OpenStreams == 0 && F.Discovery->OpenSocketCount() == 0);
	CHECK(F.Discovery->GetState() == Core::DiscoveryState::Idle);
	F.Discovery->Poll(10.0); // ignored while idle
	CHECK(F.Network.OpenStreams == 0);
}

} // namespace

int main()
{
	TestHelpers();
	TestLocalhostTcp();
	TestCachedIpAndInvalidCache();
	TestConnectTimeoutAndPartialReply();
	TestUdp();
	TestUdpFallbackAndOptions();
	TestScan();
	TestStopMidFlight();
	std::printf("%d checks, %d failures\n", GChecks, GFailures);
	if (GFailures == 0)
	{
		std::printf("DISCOVERY UNIT TESTS PASSED\n");
		return 0;
	}
	return 1;
}
