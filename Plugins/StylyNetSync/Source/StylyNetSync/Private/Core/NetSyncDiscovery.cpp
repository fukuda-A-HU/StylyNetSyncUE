// NetSyncDiscovery.cpp
// Ported from STYLY-NetSync ServerDiscoveryManager.cs / NetworkUtils.cs (Apache-2.0),
// modified: poll-driven instead of thread-driven. See NetSyncDiscovery.h.

#include "NetSyncDiscovery.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace StylyNetSync
{
namespace Core
{

// ---------------------------------------------------------------------------
// Private types
// ---------------------------------------------------------------------------

struct ServerDiscovery::TcpProbe
{
	enum class Stage
	{
		Connecting,
		Sending,
		Reading
	};

	std::unique_ptr<Net::IStreamSocket> Socket;
	std::string Ip;
	Stage CurrentStage = Stage::Connecting;
	double StageStart = 0.0;
	std::string Request;
	size_t RequestSent = 0;
	std::string Received;

	void Close()
	{
		if (Socket)
		{
			Socket->Close();
			Socket.reset();
		}
	}
};

struct ServerDiscovery::UdpEndpoint
{
	std::unique_ptr<Net::IDatagramSocket> Socket;
	std::string BindIp; // Empty: unbound fallback socket.
	std::vector<std::string> Destinations;

	void Close()
	{
		if (Socket)
		{
			Socket->Close();
			Socket.reset();
		}
	}
};

namespace
{

const char* const DiscoveryRequestText = "STYLY-NETSYNC-DISCOVER";
const char* const DiscoveryResponseVersion = "STYLY-NETSYNC3";
const char* const LimitedBroadcastAddress = "255.255.255.255";
constexpr size_t DiscoveryMaxDatagramsPerPoll = 32;
constexpr size_t DiscoveryTcpRecvChunk = 1024;
constexpr size_t DiscoveryTcpMaxReply = 4096;

bool DiscoveryParseOctets(const std::string& Text, unsigned (&Octets)[4])
{
	size_t Pos = 0;
	for (int Index = 0; Index < 4; ++Index)
	{
		const size_t Start = Pos;
		unsigned Value = 0;
		while (Pos < Text.size() && Text[Pos] >= '0' && Text[Pos] <= '9')
		{
			Value = Value * 10u + static_cast<unsigned>(Text[Pos] - '0');
			if (Value > 255u)
			{
				return false;
			}
			++Pos;
		}
		if (Pos == Start || Pos - Start > 3)
		{
			return false;
		}
		Octets[Index] = Value;
		if (Index < 3)
		{
			if (Pos >= Text.size() || Text[Pos] != '.')
			{
				return false;
			}
			++Pos;
		}
	}
	return Pos == Text.size();
}

bool DiscoveryParseInt(const std::string& Text, int& Out)
{
	if (Text.empty() || Text.size() > 9)
	{
		return false;
	}
	int Value = 0;
	for (size_t Index = 0; Index < Text.size(); ++Index)
	{
		if (Text[Index] < '0' || Text[Index] > '9')
		{
			return false;
		}
		Value = Value * 10 + (Text[Index] - '0');
	}
	Out = Value;
	return true;
}

bool DiscoveryIsLoopback(const std::string& Ip)
{
	return Ip.compare(0, 4, "127.") == 0;
}

std::string DiscoveryFormatIpv4(const unsigned (&Octets)[4])
{
	return std::to_string(Octets[0]) + "." + std::to_string(Octets[1]) + "." + std::to_string(Octets[2]) + "." +
	       std::to_string(Octets[3]);
}

std::vector<std::string> DiscoverySplit(const std::string& Text, char Separator)
{
	std::vector<std::string> Parts;
	size_t Start = 0;
	while (true)
	{
		const size_t Pos = Text.find(Separator, Start);
		if (Pos == std::string::npos)
		{
			Parts.push_back(Text.substr(Start));
			break;
		}
		Parts.push_back(Text.substr(Start, Pos - Start));
		Start = Pos + 1;
	}
	return Parts;
}

} // namespace

// ---------------------------------------------------------------------------
// Pure helpers
// ---------------------------------------------------------------------------

bool IsValidIpv4(const std::string& Text)
{
	unsigned Octets[4];
	return DiscoveryParseOctets(Text, Octets);
}

bool ParseDiscoveryResponse(const std::string& Payload, DiscoveredServer& Out)
{
	const std::vector<std::string> Parts = DiscoverySplit(Payload, '|');
	if (Parts.size() < 6 || Parts[0] != DiscoveryResponseVersion)
	{
		return false;
	}
	int Control = 0;
	int Transform = 0;
	int Pub = 0;
	int Rest = 0;
	if (!DiscoveryParseInt(Parts[1], Control) || !DiscoveryParseInt(Parts[2], Transform) ||
	    !DiscoveryParseInt(Parts[3], Pub) || !DiscoveryParseInt(Parts[4], Rest))
	{
		return false;
	}
	std::string Name = Parts[5];
	while (!Name.empty() && (Name.back() == '\n' || Name.back() == '\r'))
	{
		Name.pop_back();
	}
	Out.ControlPort = Control;
	Out.TransformPort = Transform;
	Out.PubPort = Pub;
	Out.RestApiPort = Rest;
	Out.ServerName = Name;
	return true;
}

std::string ComputeDirectedBroadcast(const std::string& Address, const std::string& Netmask)
{
	unsigned Ip[4];
	if (!DiscoveryParseOctets(Address, Ip))
	{
		return LimitedBroadcastAddress;
	}
	unsigned Mask[4] = {255u, 255u, 255u, 0u};
	if (!Netmask.empty() && !DiscoveryParseOctets(Netmask, Mask))
	{
		return LimitedBroadcastAddress;
	}
	unsigned Broadcast[4];
	for (int Index = 0; Index < 4; ++Index)
	{
		Broadcast[Index] = (Ip[Index] | (~Mask[Index] & 0xFFu)) & 0xFFu;
	}
	return DiscoveryFormatIpv4(Broadcast);
}

std::vector<std::string> BuildSubnetScanList(const std::string& LocalIp)
{
	std::vector<std::string> Result;
	unsigned Octets[4];
	if (!DiscoveryParseOctets(LocalIp, Octets))
	{
		return Result;
	}
	const std::string Subnet =
	    std::to_string(Octets[0]) + "." + std::to_string(Octets[1]) + "." + std::to_string(Octets[2]) + ".";
	Result.push_back(Subnet + "1");
	for (int Host = 100; Host <= 200; ++Host)
	{
		Result.push_back(Subnet + std::to_string(Host));
	}
	for (int Host = 2; Host <= 99; ++Host)
	{
		Result.push_back(Subnet + std::to_string(Host));
	}
	for (int Host = 201; Host <= 254; ++Host)
	{
		Result.push_back(Subnet + std::to_string(Host));
	}
	return Result;
}

// ---------------------------------------------------------------------------
// ServerDiscovery
// ---------------------------------------------------------------------------

ServerDiscovery::ServerDiscovery(DiscoveryDependencies InDeps) : Deps(std::move(InDeps)) {}

ServerDiscovery::~ServerDiscovery()
{
	ReleaseResources();
}

void ServerDiscovery::Log(int Level, const std::string& Message) const
{
	if (!Deps.Log)
	{
		return;
	}
	if (Level == Net::LogDebug && !Config.EnableDebugLogs)
	{
		return;
	}
	Deps.Log(Level, "[ServerDiscovery] " + Message);
}

size_t ServerDiscovery::OpenSocketCount() const
{
	size_t Count = 0;
	for (const std::unique_ptr<TcpProbe>& Probe : Probes)
	{
		if (Probe && Probe->Socket)
		{
			++Count;
		}
	}
	for (const std::unique_ptr<UdpEndpoint>& Endpoint : UdpEndpoints)
	{
		if (Endpoint && Endpoint->Socket)
		{
			++Count;
		}
	}
	return Count;
}

void ServerDiscovery::ReleaseResources()
{
	for (std::unique_ptr<TcpProbe>& Probe : Probes)
	{
		if (Probe)
		{
			Probe->Close();
		}
	}
	Probes.clear();
	for (std::unique_ptr<UdpEndpoint>& Endpoint : UdpEndpoints)
	{
		if (Endpoint)
		{
			Endpoint->Close();
		}
	}
	UdpEndpoints.clear();
	ScanQueue.clear();
	ScanNext = 0;
	HasUdpSent = false;
	CurrentPhase = Phase::None;
}

bool ServerDiscovery::Start(double NowSeconds)
{
	if (State == DiscoveryState::Discovering)
	{
		return false;
	}
	ReleaseResources();
	Result = DiscoveredServer();
	CachedIp.clear();

	// Read (and validate) the cached IP up front, like the original does on the main thread.
	if (Config.TryCachedIp && Deps.LoadCachedIp)
	{
		const std::string Loaded = Deps.LoadCachedIp();
		if (!Loaded.empty())
		{
			if (IsValidIpv4(Loaded))
			{
				CachedIp = Loaded;
			}
			else
			{
				Log(Net::LogDebug, "Invalid cached IP format: " + Loaded + ", clearing cache");
				if (Deps.ClearCachedIp)
				{
					Deps.ClearCachedIp();
				}
			}
		}
	}

	State = DiscoveryState::Discovering;
	Log(Net::LogDebug, std::string("Started discovery (") +
	                       (Config.Mode == DiscoveryMode::UdpBroadcast ? "UDP broadcast" : "TCP subnet scan") +
	                       ") on port " + std::to_string(Config.ServerDiscoveryPort));
	AdvancePhase(NowSeconds);
	return true;
}

void ServerDiscovery::Stop()
{
	const bool WasDiscovering = (State == DiscoveryState::Discovering);
	ReleaseResources();
	if (WasDiscovering)
	{
		State = DiscoveryState::Idle;
		Log(Net::LogDebug, "Stopped discovery");
	}
}

void ServerDiscovery::Finish(const DiscoveredServer& Server)
{
	Result = Server;
	State = DiscoveryState::Found;
	ReleaseResources();

	// Cache the server IP for future connections. Loopback is never cached: it is always
	// available locally (this is the intent of the original; its code caches it anyway).
	if (!DiscoveryIsLoopback(Server.Ip) && Deps.SaveCachedIp)
	{
		Deps.SaveCachedIp(Server.Ip);
		Log(Net::LogDebug, "Cached server IP: " + Server.Ip);
	}
	Log(Net::LogDebug, "Discovered server '" + Server.ServerName + "' at tcp://" + Server.Ip +
	                       " (control:" + std::to_string(Server.ControlPort) +
	                       ", transform:" + std::to_string(Server.TransformPort) +
	                       ", sub:" + std::to_string(Server.PubPort) +
	                       ", rest:" + std::to_string(Server.RestApiPort) + ")");
	if (Deps.OnServerDiscovered)
	{
		Deps.OnServerDiscovered(Result);
	}
}

void ServerDiscovery::Fail(const std::string& Reason)
{
	ReleaseResources();
	State = DiscoveryState::Failed;
	Log(Net::LogWarning, Reason);
}

void ServerDiscovery::AdvancePhase(double NowSeconds)
{
	// Phases run in a fixed order; each call moves to the next applicable one.
	for (std::unique_ptr<TcpProbe>& Old : Probes)
	{
		if (Old)
		{
			Old->Close();
		}
	}
	Probes.clear();
	while (true)
	{
		switch (CurrentPhase)
		{
		case Phase::None:
			if (Config.TryLocalhost)
			{
				CurrentPhase = Phase::Localhost;
				Log(Net::LogDebug, "Attempting to discover server on localhost via TCP...");
				StartProbe("127.0.0.1", NowSeconds);
				return;
			}
			CurrentPhase = Phase::Localhost; // Fall through to the cached-IP check.
			continue;
		case Phase::Localhost:
			if (!CachedIp.empty())
			{
				CurrentPhase = Phase::CachedIp;
				Log(Net::LogDebug, "Trying cached server IP: " + CachedIp);
				StartProbe(CachedIp, NowSeconds);
				return;
			}
			CurrentPhase = Phase::CachedIp; // Fall through to the main phase.
			continue;
		case Phase::CachedIp:
			if (Config.Mode == DiscoveryMode::UdpBroadcast)
			{
				EnterUdpPhase(NowSeconds);
			}
			else
			{
				EnterScanPhase(NowSeconds);
			}
			return;
		default:
			return;
		}
	}
}

void ServerDiscovery::StartProbe(const std::string& Ip, double NowSeconds)
{
	std::unique_ptr<TcpProbe> Probe(new TcpProbe());
	Probe->Ip = Ip;
	Probe->StageStart = NowSeconds;
	Probe->Request = DiscoveryRequestText;
	if (!Deps.StreamFactory)
	{
		Log(Net::LogWarning, "No stream socket factory; cannot probe " + Ip);
		return; // The probe never exists, so the phase advances on the next Poll via the empty list.
	}
	Probe->Socket = Deps.StreamFactory();
	if (!Probe->Socket)
	{
		return;
	}
	std::string Error;
	if (!Probe->Socket->BeginConnect(Ip, Config.ServerDiscoveryPort, Error))
	{
		Log(Net::LogDebug, "TCP probe of " + Ip + " failed to start: " + Error);
		Probe->Close();
		return;
	}
	Probes.push_back(std::move(Probe));
}

ServerDiscovery::ProbeResult ServerDiscovery::StepProbe(TcpProbe& Probe, double NowSeconds, DiscoveredServer& OutServer)
{
	if (Probe.CurrentStage == TcpProbe::Stage::Connecting)
	{
		std::string Error;
		const Net::ConnectStatus Status = Probe.Socket->PollConnect(Error);
		if (Status == Net::ConnectStatus::Failed)
		{
			Log(Net::LogDebug, "TCP probe of " + Probe.Ip + " failed: " + Error);
			return ProbeResult::Failed;
		}
		if (Status == Net::ConnectStatus::InProgress)
		{
			if (NowSeconds - Probe.StageStart >= Config.TcpConnectTimeoutSeconds)
			{
				Log(Net::LogDebug, "TCP probe of " + Probe.Ip + " timed out");
				return ProbeResult::Failed;
			}
			return ProbeResult::Pending;
		}
		Probe.CurrentStage = TcpProbe::Stage::Sending;
		Probe.StageStart = NowSeconds;
	}

	if (Probe.CurrentStage == TcpProbe::Stage::Sending)
	{
		while (Probe.RequestSent < Probe.Request.size())
		{
			const Net::IoResult Sent = Probe.Socket->Send(
			    reinterpret_cast<const uint8_t*>(Probe.Request.data()) + Probe.RequestSent,
			    Probe.Request.size() - Probe.RequestSent);
			if (Sent.Status == Net::IoStatus::Ok)
			{
				Probe.RequestSent += Sent.Bytes;
				continue;
			}
			if (Sent.Status == Net::IoStatus::WouldBlock)
			{
				if (NowSeconds - Probe.StageStart >= Config.TcpReadTimeoutSeconds)
				{
					return ProbeResult::Failed;
				}
				return ProbeResult::Pending;
			}
			return ProbeResult::Failed;
		}
		Probe.CurrentStage = TcpProbe::Stage::Reading;
		Probe.StageStart = NowSeconds;
	}

	// Reading. Mirrors the original's single Read(), but tolerates a reply split over segments.
	bool PeerClosed = false;
	while (true)
	{
		uint8_t Buffer[DiscoveryTcpRecvChunk];
		const Net::IoResult Read = Probe.Socket->Recv(Buffer, sizeof(Buffer));
		if (Read.Status == Net::IoStatus::Ok)
		{
			Probe.Received.append(reinterpret_cast<const char*>(Buffer), Read.Bytes);
			if (Probe.Received.size() > DiscoveryTcpMaxReply)
			{
				return ProbeResult::Failed;
			}
			DiscoveredServer Parsed;
			if (ParseDiscoveryResponse(Probe.Received, Parsed))
			{
				Parsed.Ip = Probe.Ip;
				OutServer = Parsed;
				return ProbeResult::Success;
			}
			if (Probe.Received.find('\n') != std::string::npos)
			{
				Log(Net::LogDebug, "Ignoring non-matching discovery response from " + Probe.Ip);
				return ProbeResult::Failed;
			}
			continue;
		}
		if (Read.Status == Net::IoStatus::WouldBlock)
		{
			break;
		}
		PeerClosed = true; // Closed or Failed
		break;
	}
	if (PeerClosed)
	{
		if (!Probe.Received.empty())
		{
			Log(Net::LogDebug, "Ignoring non-matching discovery response from " + Probe.Ip);
		}
		return ProbeResult::Failed;
	}
	if (NowSeconds - Probe.StageStart >= Config.TcpReadTimeoutSeconds)
	{
		if (!Probe.Received.empty())
		{
			Log(Net::LogDebug, "Ignoring non-matching discovery response from " + Probe.Ip);
		}
		return ProbeResult::Failed;
	}
	return ProbeResult::Pending;
}

void ServerDiscovery::EnterUdpPhase(double NowSeconds)
{
	CurrentPhase = Phase::UdpBroadcast;
	Log(Net::LogDebug, "Proceeding with UDP broadcast discovery.");
	(void)NowSeconds;
	if (!Deps.DatagramFactory)
	{
		Fail("No datagram socket factory; UDP discovery unavailable");
		return;
	}

	// One socket per local NIC for multi-NIC broadcast.
	const std::vector<Net::LocalIpv4Address> Adapters = Deps.LocalAddresses ? Deps.LocalAddresses()
	                                                                         : std::vector<Net::LocalIpv4Address>();
	for (const Net::LocalIpv4Address& Adapter : Adapters)
	{
		std::unique_ptr<UdpEndpoint> Endpoint(new UdpEndpoint());
		Endpoint->Socket = Deps.DatagramFactory();
		std::string Error;
		if (!Endpoint->Socket || !Endpoint->Socket->Open(Adapter.Address, Error))
		{
			Log(Net::LogWarning, "Failed to create discovery socket on " + Adapter.Address + ": " + Error);
			Endpoint->Close();
			continue;
		}
		Endpoint->BindIp = Adapter.Address;
		const std::string Directed = ComputeDirectedBroadcast(Adapter.Address, Adapter.Netmask);
		Endpoint->Destinations.push_back(Directed);
		if (Config.SendLimitedBroadcast && Directed != LimitedBroadcastAddress)
		{
			Endpoint->Destinations.push_back(LimitedBroadcastAddress);
		}
		Log(Net::LogDebug, "Discovery socket bound to " + Adapter.Address);
		UdpEndpoints.push_back(std::move(Endpoint));
	}

	// Fallback: a single unbound socket.
	if (UdpEndpoints.empty())
	{
		std::unique_ptr<UdpEndpoint> Endpoint(new UdpEndpoint());
		Endpoint->Socket = Deps.DatagramFactory();
		std::string Error;
		if (!Endpoint->Socket || !Endpoint->Socket->Open(std::string(), Error))
		{
			Fail("Failed to start UDP discovery: " + Error);
			return;
		}
		Endpoint->Destinations.push_back(LimitedBroadcastAddress);
		Log(Net::LogDebug, "Using fallback unbound discovery socket");
		UdpEndpoints.push_back(std::move(Endpoint));
	}
}

void ServerDiscovery::EnterScanPhase(double NowSeconds)
{
	(void)NowSeconds;
	CurrentPhase = Phase::TcpScan;
	const std::vector<Net::LocalIpv4Address> Adapters = Deps.LocalAddresses ? Deps.LocalAddresses()
	                                                                         : std::vector<Net::LocalIpv4Address>();
	if (Adapters.empty())
	{
		Fail("Could not determine local IP address; TCP scan not possible");
		return;
	}
	// The original scans only the /24 of the first (preferred) adapter.
	ScanQueue = BuildSubnetScanList(Adapters[0].Address);
	ScanNext = 0;
	if (ScanQueue.empty())
	{
		Fail("Could not build the subnet scan list from " + Adapters[0].Address);
		return;
	}
	Log(Net::LogDebug, "Scanning " + std::to_string(ScanQueue.size()) + " IP addresses in subnet with " +
	                       std::to_string(Config.MaxParallelConnections) + " parallel connections");
}

void ServerDiscovery::Poll(double NowSeconds)
{
	if (State != DiscoveryState::Discovering)
	{
		return;
	}
	switch (CurrentPhase)
	{
	case Phase::Localhost:
	case Phase::CachedIp:
		PollSingleProbe(NowSeconds);
		break;
	case Phase::UdpBroadcast:
		PollUdp(NowSeconds);
		break;
	case Phase::TcpScan:
		PollScan(NowSeconds);
		break;
	default:
		break;
	}
}

void ServerDiscovery::PollSingleProbe(double NowSeconds)
{
	if (Probes.empty())
	{
		// The probe could not even be started: treat as a failed probe.
		AdvancePhase(NowSeconds);
		return;
	}
	DiscoveredServer Server;
	const ProbeResult Outcome = StepProbe(*Probes[0], NowSeconds, Server);
	if (Outcome == ProbeResult::Pending)
	{
		return;
	}
	if (Outcome == ProbeResult::Success)
	{
		Finish(Server);
		return;
	}
	AdvancePhase(NowSeconds);
}

void ServerDiscovery::PollUdp(double NowSeconds)
{
	// Send the discovery request on every NIC socket.
	if (!HasUdpSent || NowSeconds - LastUdpSendTime >= Config.DiscoveryIntervalSeconds)
	{
		const size_t Length = std::strlen(DiscoveryRequestText);
		for (std::unique_ptr<UdpEndpoint>& Endpoint : UdpEndpoints)
		{
			for (const std::string& Destination : Endpoint->Destinations)
			{
				if (!Endpoint->Socket->SendTo(Destination, Config.ServerDiscoveryPort,
				                              reinterpret_cast<const uint8_t*>(DiscoveryRequestText), Length))
				{
					Log(Net::LogDebug, "Discovery send error to " + Destination);
				}
			}
		}
		LastUdpSendTime = NowSeconds;
		HasUdpSent = true;
		Log(Net::LogDebug, "Sent UDP discovery request on " + std::to_string(UdpEndpoints.size()) + " interface(s)");
	}

	// Receive responses from all sockets.
	for (std::unique_ptr<UdpEndpoint>& Endpoint : UdpEndpoints)
	{
		for (size_t Count = 0; Count < DiscoveryMaxDatagramsPerPoll; ++Count)
		{
			uint8_t Buffer[1024];
			size_t Bytes = 0;
			std::string SenderIp;
			if (!Endpoint->Socket->RecvFrom(Buffer, sizeof(Buffer), Bytes, SenderIp))
			{
				break;
			}
			DiscoveredServer Server;
			if (ParseDiscoveryResponse(std::string(reinterpret_cast<const char*>(Buffer), Bytes), Server))
			{
				Server.Ip = SenderIp;
				Finish(Server);
				return;
			}
			Log(Net::LogDebug, "Ignoring non-matching discovery response from " + SenderIp);
		}
	}
}

void ServerDiscovery::PollScan(double NowSeconds)
{
	// Step active probes.
	for (size_t Index = 0; Index < Probes.size();)
	{
		DiscoveredServer Server;
		const ProbeResult Outcome = StepProbe(*Probes[Index], NowSeconds, Server);
		if (Outcome == ProbeResult::Success)
		{
			Finish(Server);
			return;
		}
		if (Outcome == ProbeResult::Failed)
		{
			Probes[Index]->Close();
			Probes.erase(Probes.begin() + static_cast<std::ptrdiff_t>(Index));
			continue;
		}
		++Index;
	}

	// Top up to the parallel limit.
	const size_t Limit = static_cast<size_t>((std::max)(1, Config.MaxParallelConnections));
	while (Probes.size() < Limit && ScanNext < ScanQueue.size())
	{
		StartProbe(ScanQueue[ScanNext++], NowSeconds);
	}

	if (Probes.empty() && ScanNext >= ScanQueue.size())
	{
		Fail("TCP discovery scan completed without finding server");
	}
}

} // namespace Core
} // namespace StylyNetSync
