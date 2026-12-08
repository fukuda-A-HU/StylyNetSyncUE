// PosixDatagramSocket.cpp
// Test-only POSIX implementation of IDatagramSocket. See header.

#include "PosixDatagramSocket.h"

#include <cerrno>
#include <cstring>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace StylyNetSync
{
namespace Net
{

PosixDatagramSocket::~PosixDatagramSocket()
{
	Close();
}

bool PosixDatagramSocket::Open(const std::string& LocalIp, std::string& ErrorText)
{
	Close();
	Fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (Fd < 0)
	{
		ErrorText = std::string("socket failed: ") + std::strerror(errno);
		return false;
	}
	const int Flags = fcntl(Fd, F_GETFL, 0);
	fcntl(Fd, F_SETFL, Flags | O_NONBLOCK);
	const int One = 1;
	setsockopt(Fd, SOL_SOCKET, SO_BROADCAST, &One, sizeof(One));
	setsockopt(Fd, SOL_SOCKET, SO_REUSEADDR, &One, sizeof(One));

	struct sockaddr_in Addr;
	std::memset(&Addr, 0, sizeof(Addr));
	Addr.sin_family = AF_INET;
	Addr.sin_port = 0;
	if (LocalIp.empty())
	{
		Addr.sin_addr.s_addr = htonl(INADDR_ANY);
	}
	else if (inet_pton(AF_INET, LocalIp.c_str(), &Addr.sin_addr) != 1)
	{
		ErrorText = "invalid local IP: " + LocalIp;
		Close();
		return false;
	}
	if (bind(Fd, reinterpret_cast<struct sockaddr*>(&Addr), sizeof(Addr)) != 0)
	{
		ErrorText = std::string("bind failed: ") + std::strerror(errno);
		Close();
		return false;
	}
	return true;
}

bool PosixDatagramSocket::SendTo(const std::string& Ip, uint16_t Port, const uint8_t* Data, size_t Size)
{
	if (Fd < 0)
	{
		return false;
	}
	struct sockaddr_in Addr;
	std::memset(&Addr, 0, sizeof(Addr));
	Addr.sin_family = AF_INET;
	Addr.sin_port = htons(Port);
	if (inet_pton(AF_INET, Ip.c_str(), &Addr.sin_addr) != 1)
	{
		return false;
	}
	const ssize_t Sent = sendto(Fd, Data, Size, MSG_NOSIGNAL, reinterpret_cast<struct sockaddr*>(&Addr), sizeof(Addr));
	return Sent >= 0 && static_cast<size_t>(Sent) == Size;
}

bool PosixDatagramSocket::RecvFrom(uint8_t* Buffer, size_t Capacity, size_t& OutBytes, std::string& OutSenderIp)
{
	if (Fd < 0)
	{
		return false;
	}
	struct sockaddr_in From;
	socklen_t FromLen = sizeof(From);
	const ssize_t Count = recvfrom(Fd, Buffer, Capacity, 0, reinterpret_cast<struct sockaddr*>(&From), &FromLen);
	if (Count < 0)
	{
		return false;
	}
	OutBytes = static_cast<size_t>(Count);
	char Text[INET_ADDRSTRLEN];
	if (inet_ntop(AF_INET, &From.sin_addr, Text, sizeof(Text)) == nullptr)
	{
		OutSenderIp.clear();
	}
	else
	{
		OutSenderIp = Text;
	}
	return true;
}

void PosixDatagramSocket::Close()
{
	if (Fd >= 0)
	{
		close(Fd);
		Fd = -1;
	}
}

DatagramSocketFactory MakePosixDatagramSocketFactory()
{
	return []() { return std::unique_ptr<IDatagramSocket>(new PosixDatagramSocket()); };
}

namespace
{
bool PosixStartsWith(const std::string& Text, const char* Prefix)
{
	return Text.compare(0, std::strlen(Prefix), Prefix) == 0;
}

bool PosixIsVirtualInterface(const std::string& Name)
{
	static const char* const Prefixes[] = {"bridge", "docker", "veth", "br-", "vmnet", "vboxnet", "virbr",
	                                       "tun",    "tap",    "utun", "vnic", "ppp"};
	for (const char* Prefix : Prefixes)
	{
		if (PosixStartsWith(Name, Prefix))
		{
			return true;
		}
	}
	return false;
}

std::string PosixAddrToString(const struct sockaddr* Addr)
{
	char Text[INET_ADDRSTRLEN];
	const struct sockaddr_in* In = reinterpret_cast<const struct sockaddr_in*>(Addr);
	if (inet_ntop(AF_INET, &In->sin_addr, Text, sizeof(Text)) == nullptr)
	{
		return std::string();
	}
	return Text;
}
} // namespace

std::vector<LocalIpv4Address> GetPosixLocalAddresses(bool FilterVirtual)
{
	std::vector<LocalIpv4Address> Result;
	struct ifaddrs* List = nullptr;
	if (getifaddrs(&List) != 0)
	{
		return Result;
	}
	for (struct ifaddrs* Entry = List; Entry != nullptr; Entry = Entry->ifa_next)
	{
		if (Entry->ifa_addr == nullptr || Entry->ifa_addr->sa_family != AF_INET)
		{
			continue;
		}
		if ((Entry->ifa_flags & IFF_UP) == 0 || (Entry->ifa_flags & IFF_LOOPBACK) != 0)
		{
			continue;
		}
		const std::string Name = Entry->ifa_name != nullptr ? Entry->ifa_name : "";
		if (FilterVirtual && PosixIsVirtualInterface(Name))
		{
			continue;
		}
		LocalIpv4Address Item;
		Item.Address = PosixAddrToString(Entry->ifa_addr);
		if (Entry->ifa_netmask != nullptr)
		{
			Item.Netmask = PosixAddrToString(Entry->ifa_netmask);
		}
		if (Item.Address.empty() || PosixStartsWith(Item.Address, "127.") ||
		    (FilterVirtual && PosixStartsWith(Item.Address, "169.254.")))
		{
			continue;
		}
		Result.push_back(Item);
	}
	freeifaddrs(List);
	return Result;
}

LocalAddressProvider MakePosixLocalAddressProvider(bool FilterVirtual)
{
	return [FilterVirtual]() { return GetPosixLocalAddresses(FilterVirtual); };
}

int CountOpenFileDescriptors()
{
	DIR* Dir = opendir("/proc/self/fd");
	if (Dir == nullptr)
	{
		return -1;
	}
	int Count = 0;
	while (readdir(Dir) != nullptr)
	{
		++Count;
	}
	closedir(Dir);
	// "." and ".." plus the descriptor opendir itself holds.
	return Count - 3;
}

} // namespace Net
} // namespace StylyNetSync
