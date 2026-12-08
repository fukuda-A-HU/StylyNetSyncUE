// NetSyncUESockets.h
// Unreal Engine (FSocket) implementations of the engine-independent socket
// interfaces in Private/Core: Net::IStreamSocket and Net::IDatagramSocket, plus
// the local adapter enumeration used by server discovery.
//
// Part of the STYLY-NetSync Unreal Engine port (no direct Unity counterpart:
// NetMQ / System.Net.Sockets are used there). All methods are non-blocking
// (except host name resolution inside BeginConnect, see NetSyncStreamSocket.h).
#pragma once

#include "CoreMinimal.h"

#include "Core/NetSyncDatagramSocket.h"
#include "Core/NetSyncStreamSocket.h"

class FSocket;

/** Non-blocking TCP client socket on top of FSocket. */
class FNetSyncUEStreamSocket final : public StylyNetSync::Net::IStreamSocket
{
public:
	FNetSyncUEStreamSocket() = default;
	virtual ~FNetSyncUEStreamSocket() override;

	virtual bool BeginConnect(const std::string& Host, uint16_t Port, std::string& ErrorText) override;
	virtual StylyNetSync::Net::ConnectStatus PollConnect(std::string& ErrorText) override;
	virtual StylyNetSync::Net::IoResult Send(const uint8_t* Data, size_t Size) override;
	virtual StylyNetSync::Net::IoResult Recv(uint8_t* Buffer, size_t Capacity) override;
	virtual void Close() override;

private:
	FSocket* Socket = nullptr;
	bool bConnected = false;
	bool bFailed = false;
	std::string FailText;
};

/** Non-blocking broadcast-capable IPv4 UDP socket on top of FSocket. */
class FNetSyncUEDatagramSocket final : public StylyNetSync::Net::IDatagramSocket
{
public:
	FNetSyncUEDatagramSocket() = default;
	virtual ~FNetSyncUEDatagramSocket() override;

	virtual bool Open(const std::string& LocalIp, std::string& ErrorText) override;
	virtual bool SendTo(const std::string& Ip, uint16_t Port, const uint8_t* Data, size_t Size) override;
	virtual bool RecvFrom(uint8_t* Buffer, size_t Capacity, size_t& OutBytes, std::string& OutSenderIp) override;
	virtual void Close() override;

private:
	FSocket* Socket = nullptr;
};

/** Factory helpers to plug the UE socket implementations into the Core layer. */
struct FNetSyncUESocketFactories
{
	/** Creates a factory producing FNetSyncUEStreamSocket instances. */
	static StylyNetSync::Net::StreamSocketFactory MakeStreamSocketFactory();

	/** Creates a factory producing FNetSyncUEDatagramSocket instances. */
	static StylyNetSync::Net::DatagramSocketFactory MakeDatagramSocketFactory();

	/**
	 * Enumerates the non-loopback, non-link-local IPv4 addresses of this machine
	 * via ISocketSubsystem::GetLocalAdapterAddresses(). Netmask is left empty
	 * (the UE socket API does not expose it), so discovery assumes /24.
	 */
	static std::vector<StylyNetSync::Net::LocalIpv4Address> GetLocalAddresses();

	/** Same as GetLocalAddresses(), wrapped as a LocalAddressProvider. */
	static StylyNetSync::Net::LocalAddressProvider MakeLocalAddressProvider();
};
