// NetSyncDiscovery.h
// Ported from STYLY-NetSync ServerDiscoveryManager.cs and the address helpers of
// NetworkUtils.cs (Apache-2.0), modified: the discovery thread, blocking sockets and
// PlayerPrefs access are replaced by a poll-driven state machine with injected sockets and
// callbacks. Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825).
//
// Engine independent (std only). NO threads: the owner (UE: the network thread) calls
// ServerDiscovery::Poll(NowSeconds) repeatedly while IsDiscovering() is true.
//
// Discovery order (same as the original):
//   1. TCP probe of localhost (127.0.0.1)                    [Config.TryLocalhost]
//   2. TCP probe of the cached server IP                     [Config.TryCachedIp]
//   3a. DiscoveryMode::UdpBroadcast (default; original non-iOS path):
//       one UDP socket per local NIC, "STYLY-NETSYNC-DISCOVER" every DiscoveryIntervalSeconds
//       to the NIC's directed broadcast (and to 255.255.255.255), until a reply arrives.
//   3b. DiscoveryMode::TcpSubnetScan (original iOS/visionOS path):
//       TCP probes of the /24 of the first local address, MaxParallelConnections at a time.
//       Ends in DiscoveryState::Failed when the whole subnet was probed without success.
//
// A reply counts only when it is "STYLY-NETSYNC3|control|transform|pub|restApi|serverName";
// anything else is an incompatible server and discovery keeps going.

#pragma once

#include "NetSyncDatagramSocket.h"
#include "NetSyncStreamSocket.h"
#include "Zmtp.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace StylyNetSync
{
namespace Core
{

/** The server found by discovery. Ip is the address the reply came from (or was probed at). */
struct DiscoveredServer
{
	std::string Ip;
	int ControlPort = 0;
	int TransformPort = 0;
	int PubPort = 0;
	int RestApiPort = 0;
	std::string ServerName;
};

enum class DiscoveryMode
{
	UdpBroadcast,
	TcpSubnetScan
};

enum class DiscoveryState
{
	Idle,        // Not started, or stopped by Stop().
	Discovering, // Started; keep calling Poll().
	Found,       // A compatible server was found; GetResult() is valid.
	Failed       // Could not run / nothing found (TCP scan exhausted, no usable socket).
};

/** Settings. Defaults equal the original ServerDiscoveryManager. Change before Start(). */
struct DiscoveryConfig
{
	DiscoveryMode Mode = DiscoveryMode::UdpBroadcast;
	uint16_t ServerDiscoveryPort = 49999;
	// The original has this property but never uses it (the UDP loop runs until stopped).
	double DiscoveryTimeoutSeconds = 1.0;
	// UDP: seconds between discovery requests.
	double DiscoveryIntervalSeconds = 0.1;
	// TCP scan: concurrent probes.
	int MaxParallelConnections = 20;
	// TCP probe: time allowed to complete the connect (original TcpConnectionTimeoutMs = 300).
	double TcpConnectTimeoutSeconds = 0.3;
	// TCP probe: time allowed to receive the reply after sending the request (original: 1000 ms).
	double TcpReadTimeoutSeconds = 1.0;
	// Phase switches (the original always runs phases 1 and 2).
	bool TryLocalhost = true;
	bool TryCachedIp = true;
	// UDP: besides the directed broadcast, also send to 255.255.255.255 from each NIC socket.
	bool SendLimitedBroadcast = true;
	// Emit LogDebug messages (the original's enableDebugLogs).
	bool EnableDebugLogs = false;
};

/** Everything the discovery needs from the outside world. Unset callbacks are treated as no-ops. */
struct DiscoveryDependencies
{
	Net::StreamSocketFactory StreamFactory;        // Required for TCP probes.
	Net::DatagramSocketFactory DatagramFactory;    // Required for DiscoveryMode::UdpBroadcast.
	Net::LocalAddressProvider LocalAddresses;      // Non-loopback IPv4 adapters (UDP bind, scan subnet).
	std::function<std::string()> LoadCachedIp;     // Returns "" when nothing is cached.
	std::function<void(const std::string&)> SaveCachedIp;
	std::function<void()> ClearCachedIp;           // Called when the cached value is not an IPv4 literal.
	Net::LogCallback Log;
	// Invoked from inside Poll() exactly once when a server is found (after resources are released).
	std::function<void(const DiscoveredServer&)> OnServerDiscovered;
};

// --- Pure helpers (exposed for tests and for reuse) -------------------------------------------

/** True for a dotted-quad IPv4 literal ("a.b.c.d", each 0..255). */
bool IsValidIpv4(const std::string& Text);

/**
 * Parses "STYLY-NETSYNC3|control|transform|pub|restApi|serverName[\r\n]". Returns false for any
 * other payload (incompatible server, malformed numbers, fewer than 6 fields). Out.Ip is not
 * touched. Unlike the original, trailing CR/LF of the TCP reply is removed from ServerName.
 */
bool ParseDiscoveryResponse(const std::string& Payload, DiscoveredServer& Out);

/** NetworkUtils.GetBroadcastAddress equivalent: Address | ~Netmask; empty Netmask means /24. */
std::string ComputeDirectedBroadcast(const std::string& Address, const std::string& Netmask);

/** GetSubnetIpAddresses equivalent: /24 of LocalIp in probe order .1, .100-.200, .2-.99, .201-.254. */
std::vector<std::string> BuildSubnetScanList(const std::string& LocalIp);

// --- Discovery ---------------------------------------------------------------------------------

class ServerDiscovery
{
public:
	explicit ServerDiscovery(DiscoveryDependencies InDeps);
	~ServerDiscovery();

	ServerDiscovery(const ServerDiscovery&) = delete;
	ServerDiscovery& operator=(const ServerDiscovery&) = delete;

	/** Public settings; modify while not discovering. */
	DiscoveryConfig Config;

	/** Starts discovery (reads the cached IP via LoadCachedIp). No-op returning false when already discovering. */
	bool Start(double NowSeconds);

	/** Stops discovery and closes every socket. Idempotent. State becomes Idle (unless already Found/Failed). */
	void Stop();

	/** Advances the state machine; cheap when not discovering. NowSeconds must be monotonic. */
	void Poll(double NowSeconds);

	bool IsDiscovering() const { return State == DiscoveryState::Discovering; }
	DiscoveryState GetState() const { return State; }

	/** True once a server was found (until the next Start()). */
	bool HasResult() const { return State == DiscoveryState::Found; }
	const DiscoveredServer& GetResult() const { return Result; }

	/** Number of sockets currently open (TCP probes + UDP sockets). 0 whenever not discovering. */
	size_t OpenSocketCount() const;

private:
	struct TcpProbe;
	struct UdpEndpoint;
	enum class Phase
	{
		None,
		Localhost,
		CachedIp,
		UdpBroadcast,
		TcpScan
	};
	enum class ProbeResult
	{
		Pending,
		Failed,
		Success
	};

	void Log(int Level, const std::string& Message) const;
	void AdvancePhase(double NowSeconds);
	void EnterUdpPhase(double NowSeconds);
	void EnterScanPhase(double NowSeconds);
	void PollSingleProbe(double NowSeconds);
	void PollUdp(double NowSeconds);
	void PollScan(double NowSeconds);
	ProbeResult StepProbe(TcpProbe& Probe, double NowSeconds, DiscoveredServer& OutServer);
	void StartProbe(const std::string& Ip, double NowSeconds);
	void ReleaseResources();
	void Finish(const DiscoveredServer& Server);
	void Fail(const std::string& Reason);

	DiscoveryDependencies Deps;
	DiscoveryState State = DiscoveryState::Idle;
	Phase CurrentPhase = Phase::None;
	DiscoveredServer Result;
	std::string CachedIp;

	std::vector<std::unique_ptr<TcpProbe>> Probes;
	std::vector<std::unique_ptr<UdpEndpoint>> UdpEndpoints;
	double LastUdpSendTime = 0.0;
	bool HasUdpSent = false;
	std::vector<std::string> ScanQueue;
	size_t ScanNext = 0;
};

} // namespace Core
} // namespace StylyNetSync
