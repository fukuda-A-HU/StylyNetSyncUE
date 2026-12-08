// NetSyncUESockets.cpp
// See NetSyncUESockets.h.
//
// FSocket (FSocketBSD) return value conventions that this file relies on. NOTE: the "Mapping to
// Unreal Engine" comment at the top of Core/NetSyncStreamSocket.h is NOT accurate for these; this block is
// the authoritative mapping.
//
//   Connect (non-blocking): true when the error is SE_NO_ERROR or SE_EWOULDBLOCK. On Windows a pending
//       connect is WSAEWOULDBLOCK (-> true). On Linux / Android it is EINPROGRESS (SE_EINPROGRESS) and the
//       call returns FALSE. So "true" does NOT mean "connected": both true and (false + EWOULDBLOCK /
//       EINPROGRESS) mean "in progress"; any other failure is a real error.
//   GetConnectionState(): may block (two 1 ms select() calls inside), so it is never used here.
//       PollConnect() uses Wait(WaitForWrite, Zero), which never blocks: a writable socket counts as
//       "connected". A REFUSED connection on Linux is also reported writable, and on Windows it may stay
//       unreported; both are handled later: the first Send/Recv fails (-> Failed) or the ZmtpSocket
//       connect / handshake timeout (and the discovery timeouts) expire.
//   Send: true when BytesSent >= 0 (0 is treated as would-block). false with GetLastErrorCode() ==
//       SE_EWOULDBLOCK means "buffer full" (BytesSent must not be used); any other false is a failure.
//   Recv (stream): true with BytesRead > 0 -> data. true with BytesRead == 0 -> EWOULDBLOCK (nothing yet,
//       NOT a close). false -> the peer closed in an orderly way (recv() == 0) or a hard error; an explicit
//       connection error code means Failed, anything else means Closed. false is never would-block.
//   SendTo / RecvFrom (UDP): a datagram is sent whole or not at all; false means "retry later" for the
//       callers. RecvFrom returns true with 0 bytes (or false) when nothing is pending: both mean "no data".

#include "NetSyncUESockets.h"

#include "Containers/StringConv.h"
#include "IPAddress.h"
#include "Misc/Timespan.h"
#include "SocketSubsystem.h"
#include "Sockets.h"

#include <algorithm>
#include <limits>

namespace
{
	// File-local helpers (prefixed so unity builds cannot collide).

	std::string NetSyncUESock_ToStd(const FString& Text)
	{
		return std::string(TCHAR_TO_UTF8(*Text));
	}

	FString NetSyncUESock_FromStd(const std::string& Text)
	{
		return FString(UTF8_TO_TCHAR(Text.c_str()));
	}

	std::string NetSyncUESock_LastErrorText(ISocketSubsystem* Subsystem, const char* What)
	{
		const ESocketErrors Code = Subsystem->GetLastErrorCode();
		const TCHAR* Desc = Subsystem->GetSocketError(Code);
		const FString Text = FString::Printf(TEXT("%s failed: %s (%d)"), UTF8_TO_TCHAR(What), Desc ? Desc : TEXT("?"), static_cast<int32>(Code));
		return NetSyncUESock_ToStd(Text);
	}

	bool NetSyncUESock_IsWouldBlock(ESocketErrors Code)
	{
		return Code == SE_EWOULDBLOCK || Code == SE_EINPROGRESS;
	}

	/** Resolves Host (IPv4 literal or host name) to an IPv4 address with Port. */
	bool NetSyncUESock_ResolveIpv4(ISocketSubsystem* Subsystem, const std::string& Host, uint16_t Port, TSharedPtr<FInternetAddr>& OutAddr, std::string& ErrorText)
	{
		const FString HostStr = NetSyncUESock_FromStd(Host);

		// 1) IP literal: no resolver round trip, never blocks.
		TSharedRef<FInternetAddr> Literal = Subsystem->CreateInternetAddr();
		bool bIsValid = false;
		Literal->SetIp(*HostStr, bIsValid);
		if (bIsValid)
		{
			Literal->SetPort(static_cast<int32>(Port));
			OutAddr = Literal;
			return true;
		}

		// 2) Host name: synchronous resolver, IPv4 only (the wire protocol and
		//    server are IPv4-oriented).
		const FAddressInfoResult Info = Subsystem->GetAddressInfo(*HostStr, nullptr, EAddressInfoFlags::Default, FNetworkProtocolTypes::IPv4);
		if (Info.ReturnCode != SE_NO_ERROR || Info.Results.Num() == 0)
		{
			ErrorText = "could not resolve host '" + Host + "'";
			return false;
		}
		TSharedRef<FInternetAddr> Resolved = Info.Results[0].Address;
		Resolved->SetPort(static_cast<int32>(Port));
		OutAddr = Resolved;
		return true;
	}

	void NetSyncUESock_DestroySocket(FSocket*& Socket)
	{
		if (Socket == nullptr)
		{
			return;
		}
		Socket->Close();
		if (ISocketSubsystem* Subsystem = ISocketSubsystem::Get())
		{
			Subsystem->DestroySocket(Socket);
		}
		else
		{
			delete Socket;
		}
		Socket = nullptr;
	}
} // namespace

// ---------------------------------------------------------------------------
// FNetSyncUEStreamSocket
// ---------------------------------------------------------------------------

FNetSyncUEStreamSocket::~FNetSyncUEStreamSocket()
{
	Close();
}

bool FNetSyncUEStreamSocket::BeginConnect(const std::string& Host, uint16_t Port, std::string& ErrorText)
{
	Close();
	bConnected = false;
	bFailed = false;
	FailText.clear();

	ISocketSubsystem* Subsystem = ISocketSubsystem::Get();
	if (Subsystem == nullptr)
	{
		ErrorText = "no socket subsystem";
		return false;
	}

	TSharedPtr<FInternetAddr> Addr;
	if (!NetSyncUESock_ResolveIpv4(Subsystem, Host, Port, Addr, ErrorText))
	{
		return false;
	}

	Socket = Subsystem->CreateSocket(NAME_Stream, TEXT("StylyNetSync TCP"), FNetworkProtocolTypes::IPv4);
	if (Socket == nullptr)
	{
		ErrorText = "CreateSocket(NAME_Stream) failed";
		return false;
	}

	Socket->SetNonBlocking(true);
	Socket->SetNoDelay(true);

	// Connect() returning true does not mean "connected" (see the header comment): never mark the socket as
	// connected here; PollConnect() decides.
	const bool bConnectResult = Socket->Connect(*Addr);
	if (bConnectResult)
	{
		return true; // completed or in progress (Windows: WSAEWOULDBLOCK -> true)
	}

	const ESocketErrors Code = Subsystem->GetLastErrorCode();
	if (NetSyncUESock_IsWouldBlock(Code))
	{
		return true; // in progress (Linux / Android: EINPROGRESS -> false)
	}

	ErrorText = NetSyncUESock_LastErrorText(Subsystem, "connect");
	NetSyncUESock_DestroySocket(Socket);
	return false;
}

StylyNetSync::Net::ConnectStatus FNetSyncUEStreamSocket::PollConnect(std::string& ErrorText)
{
	using StylyNetSync::Net::ConnectStatus;

	if (bConnected)
	{
		return ConnectStatus::Connected;
	}
	if (bFailed || Socket == nullptr)
	{
		ErrorText = FailText.empty() ? std::string("socket is not open") : FailText;
		return ConnectStatus::Failed;
	}

	// Non-blocking writability check (GetConnectionState() can block for ~2 ms, so it is not used).
	if (Socket->Wait(ESocketWaitConditions::WaitForWrite, FTimespan::Zero()))
	{
		bConnected = true;
		return ConnectStatus::Connected;
	}
	return ConnectStatus::InProgress;
}

StylyNetSync::Net::IoResult FNetSyncUEStreamSocket::Send(const uint8_t* Data, size_t Size)
{
	using namespace StylyNetSync::Net;
	IoResult Result;
	if (Socket == nullptr)
	{
		Result.Status = IoStatus::Failed;
		return Result;
	}
	if (Size == 0)
	{
		Result.Status = IoStatus::WouldBlock;
		return Result;
	}

	const size_t Clamped = (std::min)(Size, static_cast<size_t>((std::numeric_limits<int32>::max)()));
	int32 BytesSent = 0;
	if (Socket->Send(Data, static_cast<int32>(Clamped), BytesSent))
	{
		if (BytesSent > 0)
		{
			Result.Status = IoStatus::Ok;
			Result.Bytes = static_cast<size_t>(BytesSent);
		}
		else
		{
			Result.Status = IoStatus::WouldBlock;
		}
		return Result;
	}

	// false: BytesSent is meaningless. EWOULDBLOCK (or a full buffer) is back pressure, anything else is fatal.
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get();
	const ESocketErrors Code = Subsystem ? Subsystem->GetLastErrorCode() : SE_EINVAL;
	Result.Status = (Code == SE_EWOULDBLOCK || Code == SE_ENOBUFS) ? IoStatus::WouldBlock : IoStatus::Failed;
	return Result;
}

StylyNetSync::Net::IoResult FNetSyncUEStreamSocket::Recv(uint8_t* Buffer, size_t Capacity)
{
	using namespace StylyNetSync::Net;
	IoResult Result;
	if (Socket == nullptr)
	{
		Result.Status = IoStatus::Failed;
		return Result;
	}
	if (Capacity == 0)
	{
		Result.Status = IoStatus::WouldBlock;
		return Result;
	}

	const size_t Clamped = (std::min)(Capacity, static_cast<size_t>((std::numeric_limits<int32>::max)()));
	int32 BytesRead = 0;
	if (Socket->Recv(Buffer, static_cast<int32>(Clamped), BytesRead))
	{
		// true with 0 bytes is EWOULDBLOCK on a stream socket, NOT an orderly close.
		if (BytesRead > 0)
		{
			Result.Status = IoStatus::Ok;
			Result.Bytes = static_cast<size_t>(BytesRead);
		}
		else
		{
			Result.Status = IoStatus::WouldBlock;
		}
		return Result;
	}

	// false: orderly close by the peer (recv() == 0) or a hard error. An explicit connection error code is a
	// failure; otherwise the peer closed. (false is never would-block.)
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get();
	const ESocketErrors Code = Subsystem ? Subsystem->GetLastErrorCode() : SE_NO_ERROR;
	switch (Code)
	{
	case SE_ECONNRESET:
	case SE_ECONNABORTED:
	case SE_ETIMEDOUT:
	case SE_ENOTCONN:
	case SE_ENETDOWN:
	case SE_ENETUNREACH:
	case SE_ENETRESET:
	case SE_EHOSTUNREACH:
	case SE_EINVAL:
		Result.Status = IoStatus::Failed;
		break;
	default:
		Result.Status = IoStatus::Closed;
		break;
	}
	return Result;
}

void FNetSyncUEStreamSocket::Close()
{
	NetSyncUESock_DestroySocket(Socket);
	bConnected = false;
}

// ---------------------------------------------------------------------------
// FNetSyncUEDatagramSocket
// ---------------------------------------------------------------------------

FNetSyncUEDatagramSocket::~FNetSyncUEDatagramSocket()
{
	Close();
}

bool FNetSyncUEDatagramSocket::Open(const std::string& LocalIp, std::string& ErrorText)
{
	Close();

	ISocketSubsystem* Subsystem = ISocketSubsystem::Get();
	if (Subsystem == nullptr)
	{
		ErrorText = "no socket subsystem";
		return false;
	}

	Socket = Subsystem->CreateSocket(NAME_DGram, TEXT("StylyNetSync UDP"), FNetworkProtocolTypes::IPv4);
	if (Socket == nullptr)
	{
		ErrorText = "CreateSocket(NAME_DGram) failed";
		return false;
	}

	Socket->SetNonBlocking(true);
	Socket->SetBroadcast(true);
	Socket->SetReuseAddr(true);

	TSharedRef<FInternetAddr> BindAddr = Subsystem->CreateInternetAddr();
	if (LocalIp.empty())
	{
		BindAddr->SetAnyAddress();
	}
	else
	{
		bool bIsValid = false;
		BindAddr->SetIp(*NetSyncUESock_FromStd(LocalIp), bIsValid);
		if (!bIsValid)
		{
			ErrorText = "invalid local IP '" + LocalIp + "'";
			NetSyncUESock_DestroySocket(Socket);
			return false;
		}
	}
	BindAddr->SetPort(0);

	if (!Socket->Bind(*BindAddr))
	{
		ErrorText = NetSyncUESock_LastErrorText(Subsystem, "bind");
		NetSyncUESock_DestroySocket(Socket);
		return false;
	}
	return true;
}

bool FNetSyncUEDatagramSocket::SendTo(const std::string& Ip, uint16_t Port, const uint8_t* Data, size_t Size)
{
	if (Socket == nullptr || Size > static_cast<size_t>((std::numeric_limits<int32>::max)()))
	{
		return false;
	}
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get();
	if (Subsystem == nullptr)
	{
		return false;
	}

	TSharedRef<FInternetAddr> Dest = Subsystem->CreateInternetAddr();
	bool bIsValid = false;
	Dest->SetIp(*NetSyncUESock_FromStd(Ip), bIsValid);
	if (!bIsValid)
	{
		return false;
	}
	Dest->SetPort(static_cast<int32>(Port));

	// false (EWOULDBLOCK or error): the caller retries on its next send interval.
	int32 BytesSent = 0;
	return Socket->SendTo(Data, static_cast<int32>(Size), BytesSent, *Dest) && BytesSent == static_cast<int32>(Size);
}

bool FNetSyncUEDatagramSocket::RecvFrom(uint8_t* Buffer, size_t Capacity, size_t& OutBytes, std::string& OutSenderIp)
{
	OutBytes = 0;
	OutSenderIp.clear();
	if (Socket == nullptr || Capacity == 0)
	{
		return false;
	}
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get();
	if (Subsystem == nullptr)
	{
		return false;
	}

	const size_t Clamped = (std::min)(Capacity, static_cast<size_t>((std::numeric_limits<int32>::max)()));
	TSharedRef<FInternetAddr> Sender = Subsystem->CreateInternetAddr();
	int32 BytesRead = 0;
	if (!Socket->RecvFrom(Buffer, static_cast<int32>(Clamped), BytesRead, *Sender))
	{
		return false; // error, or an implementation that reports "nothing pending" as false
	}
	if (BytesRead <= 0)
	{
		return false; // true with 0 bytes: nothing pending (EWOULDBLOCK)
	}

	OutBytes = static_cast<size_t>(BytesRead);
	OutSenderIp = NetSyncUESock_ToStd(Sender->ToString(false));
	return true;
}

void FNetSyncUEDatagramSocket::Close()
{
	NetSyncUESock_DestroySocket(Socket);
}

// ---------------------------------------------------------------------------
// Factories / local addresses
// ---------------------------------------------------------------------------

StylyNetSync::Net::StreamSocketFactory FNetSyncUESocketFactories::MakeStreamSocketFactory()
{
	return []() -> std::unique_ptr<StylyNetSync::Net::IStreamSocket>
	{
		return std::unique_ptr<StylyNetSync::Net::IStreamSocket>(new FNetSyncUEStreamSocket());
	};
}

StylyNetSync::Net::DatagramSocketFactory FNetSyncUESocketFactories::MakeDatagramSocketFactory()
{
	return []() -> std::unique_ptr<StylyNetSync::Net::IDatagramSocket>
	{
		return std::unique_ptr<StylyNetSync::Net::IDatagramSocket>(new FNetSyncUEDatagramSocket());
	};
}

std::vector<StylyNetSync::Net::LocalIpv4Address> FNetSyncUESocketFactories::GetLocalAddresses()
{
	std::vector<StylyNetSync::Net::LocalIpv4Address> Result;

	ISocketSubsystem* Subsystem = ISocketSubsystem::Get();
	if (Subsystem == nullptr)
	{
		return Result;
	}

	TArray<TSharedPtr<FInternetAddr>> Adapters;
	if (!Subsystem->GetLocalAdapterAddresses(Adapters))
	{
		return Result;
	}

	for (const TSharedPtr<FInternetAddr>& Adapter : Adapters)
	{
		if (!Adapter.IsValid())
		{
			continue;
		}
		const FString Text = Adapter->ToString(false);
		// IPv4 only: skip IPv6 (contains ':'), loopback and APIPA link-local,
		// matching NetworkUtils.cs.
		if (Text.IsEmpty() || Text.Contains(TEXT(":")) || Text.StartsWith(TEXT("127.")) || Text.StartsWith(TEXT("169.254.")) || Text == TEXT("0.0.0.0"))
		{
			continue;
		}

		StylyNetSync::Net::LocalIpv4Address Entry;
		Entry.Address = NetSyncUESock_ToStd(Text);
		// Netmask is not exposed by FInternetAddr; left empty on purpose.
		Result.push_back(Entry);
	}
	return Result;
}

StylyNetSync::Net::LocalAddressProvider FNetSyncUESocketFactories::MakeLocalAddressProvider()
{
	return []() -> std::vector<StylyNetSync::Net::LocalIpv4Address>
	{
		return FNetSyncUESocketFactories::GetLocalAddresses();
	};
}
