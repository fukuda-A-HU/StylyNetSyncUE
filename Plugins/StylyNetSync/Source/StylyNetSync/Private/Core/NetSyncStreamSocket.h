// NetSyncStreamSocket.h
// Part of the STYLY-NetSync Unreal Engine port (no direct Unity counterpart:
// NetMQ owns its own sockets there). Abstract non-blocking TCP stream socket
// used by the engine-independent ZMTP implementation (Zmtp.h).
//
// Design notes
// ------------
// * Engine independent: only <std> headers. A POSIX implementation lives in
//   Tests/Standalone/common/PosixStreamSocket.*; the Unreal layer implements
//   this interface on top of FSocket.
// * Connecting is a NON-BLOCKING state machine (BeginConnect + PollConnect)
//   rather than one blocking call with a timeout. Reason: ZmtpSocket::Poll()
//   runs on the game thread, and a blocking connect (even with a timeout)
//   would stall a frame. The timeout itself is enforced by ZmtpSocket, so the
//   implementation never needs a clock.
//   Host name resolution inside BeginConnect() MAY block (UE:
//   ISocketSubsystem::GetAddressInfo is synchronous). Pass an IP literal when
//   possible; the upper layer should treat a hostname as "resolve once, on a
//   worker thread if necessary".
// * All I/O methods must never block and never throw.
//
// Mapping to Unreal Engine (FSocket)
// ----------------------------------
//   BeginConnect : ISocketSubsystem::Get()->CreateSocket(NAME_Stream, ...),
//                  GetAddressInfo / FInternetAddr::SetIp+SetPort,
//                  Socket->SetNonBlocking(true), Socket->SetNoDelay(true),
//                  Socket->Connect(*Addr). On a non-blocking socket Connect()
//                  returns false with SE_EWOULDBLOCK / SE_EINPROGRESS: that is
//                  "in progress", not a failure (any other error code is a
//                  failure).
//   PollConnect  : Socket->GetConnectionState(): CS_Connected -> Connected,
//                  CS_ConnectionError -> Failed, CS_NotConnected -> InProgress
//                  (FSocketBSD reports "not connected yet" until the select()
//                  with zero timeout says writable; ZmtpSocket's timeout covers
//                  the case where it never completes).
//   Send         : Socket->Send(Data, Size, BytesSent). false + SE_EWOULDBLOCK
//                  -> WouldBlock; other false -> Failed.
//   Recv         : Socket->Recv(Buf, Cap, BytesRead). true with BytesRead==0 on
//                  a stream socket means the peer closed -> Closed;
//                  false + SE_EWOULDBLOCK -> WouldBlock; other false -> Failed.
//   Close        : Socket->Close(); ISocketSubsystem::DestroySocket().
//
// Implementations must enable TCP_NODELAY (small, latency-sensitive messages).

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace StylyNetSync
{
namespace Net
{

enum class ConnectStatus
{
	InProgress,
	Connected,
	Failed
};

enum class IoStatus
{
	Ok,         // Bytes > 0 were transferred.
	WouldBlock, // Nothing transferred right now; try again later.
	Closed,     // Peer closed the connection in an orderly way (Recv only).
	Failed      // Hard error; the connection is unusable.
};

struct IoResult
{
	IoStatus Status = IoStatus::WouldBlock;
	size_t Bytes = 0;
};

class IStreamSocket
{
public:
	virtual ~IStreamSocket() = default;

	// Starts a non-blocking connect to Host:Port. Returns false on an immediate
	// failure (resolution failure, socket creation failure, ...) and fills
	// ErrorText. Returning true means "connect started or already complete";
	// call PollConnect() to find out which.
	virtual bool BeginConnect(const std::string& Host, uint16_t Port, std::string& ErrorText) = 0;

	// Reports the connect progress. Once Connected or Failed is returned the
	// result is sticky. ErrorText is filled on Failed.
	virtual ConnectStatus PollConnect(std::string& ErrorText) = 0;

	// Non-blocking send of up to Size bytes. A partial write is normal: check
	// Result.Bytes. Must not raise SIGPIPE.
	virtual IoResult Send(const uint8_t* Data, size_t Size) = 0;

	// Non-blocking receive of up to Capacity bytes.
	virtual IoResult Recv(uint8_t* Buffer, size_t Capacity) = 0;

	// Closes the socket. Idempotent. After Close() the object may be destroyed.
	virtual void Close() = 0;
};

// Creates a fresh, unconnected socket. ZmtpSocket calls this once per
// (re)connection attempt and destroys the previous instance.
using StreamSocketFactory = std::function<std::unique_ptr<IStreamSocket>()>;

} // namespace Net
} // namespace StylyNetSync
