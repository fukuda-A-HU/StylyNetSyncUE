// NetSyncDatagramSocket.h
// Part of the STYLY-NetSync Unreal Engine port (counterpart of the UdpClient
// usage in ServerDiscoveryManager.cs). Abstract non-blocking IPv4 UDP socket
// used by the engine-independent server discovery logic.
//
// Design notes
// ------------
// * Engine independent: only <std> headers. A POSIX implementation lives in
//   Tests/Standalone/common/; the Unreal layer implements this interface on
//   top of FSocket (NAME_DGram).
// * All methods must never block and never throw.
//
// Mapping to Unreal Engine (FSocket)
// ----------------------------------
//   Open     : ISocketSubsystem::Get()->CreateSocket(NAME_DGram, ...),
//              SetNonBlocking(true), SetBroadcast(true), SetReuseAddr(true),
//              Bind(LocalIp:0) (LocalIp empty -> any address).
//   SendTo   : FSocket::SendTo(Data, Size, BytesSent, *Addr).
//   RecvFrom : FSocket::RecvFrom(Buf, Cap, BytesRead, *SenderAddr);
//              false + SE_EWOULDBLOCK -> "nothing yet" (return false, no error).
//   Close    : Socket->Close(); ISocketSubsystem::DestroySocket().
//   Local addresses: ISocketSubsystem::GetLocalAdapterAddresses() filtered to
//              non-loopback IPv4.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace StylyNetSync
{
namespace Net
{

class IDatagramSocket
{
public:
	virtual ~IDatagramSocket() = default;

	// Creates a non-blocking, broadcast-enabled UDP socket bound to LocalIp:0.
	// An empty LocalIp binds to the wildcard address. Returns false and fills
	// ErrorText on failure.
	virtual bool Open(const std::string& LocalIp, std::string& ErrorText) = 0;

	// Sends one datagram to Ip:Port (Ip may be a broadcast address such as
	// "255.255.255.255" or a directed broadcast like "192.168.1.255").
	// Returns false on failure (including would-block); the caller simply
	// retries on its next send interval.
	virtual bool SendTo(const std::string& Ip, uint16_t Port, const uint8_t* Data, size_t Size) = 0;

	// Non-blocking receive. Returns true and fills OutBytes / OutSenderIp when a
	// datagram was read; returns false when nothing is pending or on error.
	virtual bool RecvFrom(uint8_t* Buffer, size_t Capacity, size_t& OutBytes, std::string& OutSenderIp) = 0;

	// Closes the socket. Idempotent.
	virtual void Close() = 0;
};

// Creates a fresh, unopened datagram socket.
using DatagramSocketFactory = std::function<std::unique_ptr<IDatagramSocket>()>;

// One local IPv4 adapter address. Netmask may be empty when the platform does
// not expose it; discovery then assumes a /24 network for directed broadcast.
struct LocalIpv4Address
{
	std::string Address;
	std::string Netmask;
};

// Returns the non-loopback IPv4 addresses of this machine (may be empty).
using LocalAddressProvider = std::function<std::vector<LocalIpv4Address>()>;

} // namespace Net
} // namespace StylyNetSync
