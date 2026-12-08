// PosixDatagramSocket.h
// Test-only POSIX implementation of StylyNetSync::Net::IDatagramSocket (non-blocking IPv4 UDP
// over BSD sockets) plus a getifaddrs based LocalAddressProvider. Not part of the plugin;
// reused by the standalone tests.

#pragma once

#include "NetSyncDatagramSocket.h"

#include <memory>
#include <string>
#include <vector>

namespace StylyNetSync
{
namespace Net
{

class PosixDatagramSocket : public IDatagramSocket
{
public:
	PosixDatagramSocket() = default;
	~PosixDatagramSocket() override;

	PosixDatagramSocket(const PosixDatagramSocket&) = delete;
	PosixDatagramSocket& operator=(const PosixDatagramSocket&) = delete;

	bool Open(const std::string& LocalIp, std::string& ErrorText) override;
	bool SendTo(const std::string& Ip, uint16_t Port, const uint8_t* Data, size_t Size) override;
	bool RecvFrom(uint8_t* Buffer, size_t Capacity, size_t& OutBytes, std::string& OutSenderIp) override;
	void Close() override;

private:
	int Fd = -1;
};

DatagramSocketFactory MakePosixDatagramSocketFactory();

// Non-loopback, up, IPv4 adapter addresses with netmask (getifaddrs). With FilterVirtual the
// adapters NetworkUtils.cs skips (docker, veth, br-, virbr, vmnet, vboxnet, tun, tap, utun, vnic,
// ppp, bridge) and APIPA 169.254.x.x addresses are left out.
std::vector<LocalIpv4Address> GetPosixLocalAddresses(bool FilterVirtual = true);

LocalAddressProvider MakePosixLocalAddressProvider(bool FilterVirtual = true);

// Number of PosixDatagramSocket / PosixStreamSocket-style file descriptors currently open in this
// process (counts /proc/self/fd entries); used by the tests to detect leaks. -1 if unavailable.
int CountOpenFileDescriptors();

} // namespace Net
} // namespace StylyNetSync
