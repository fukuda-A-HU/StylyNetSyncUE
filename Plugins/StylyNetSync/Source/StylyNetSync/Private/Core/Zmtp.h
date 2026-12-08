// Zmtp.h
// Part of the STYLY-NetSync Unreal Engine port. Counterpart of the NetMQ
// DealerSocket / SubscriberSocket usage in ConnectionManager.cs
// (STYLY-NetSync-Unity/.../Internal Scripts/ConnectionManager.cs).
//
// Self-contained ZMTP 3.0 (mechanism NULL) client implementation:
//   * sans-IO codec: greeting, frames, READY / ERROR / PING / PONG commands,
//   * ZmtpSocket: DEALER / SUB (connect side only) driven by Poll() from a
//     single thread, with automatic reconnect and send/receive queues.
// Wire-compatible with libzmq 4.3.x (verified against pyzmq).
//
// Threading: none. ZmtpSocket is NOT thread-safe; call everything from the
// same thread.

#pragma once

#include "NetSyncStreamSocket.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace StylyNetSync
{
namespace Net
{

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------

enum LogLevel : int
{
	LogDebug = 0,
	LogInfo = 1,
	LogWarning = 2,
	LogError = 3
};

using LogCallback = std::function<void(int Level, const std::string& Message)>;

// ---------------------------------------------------------------------------
// Codec (sans-IO)
// ---------------------------------------------------------------------------

using Frame = std::vector<uint8_t>;
using Multipart = std::vector<Frame>;

constexpr size_t ZmtpGreetingSize = 64;
constexpr uint8_t ZmtpFlagMore = 0x01;
constexpr uint8_t ZmtpFlagLong = 0x02;
constexpr uint8_t ZmtpFlagCommand = 0x04;

struct ZmtpFrame
{
	uint8_t Flags = 0;
	std::vector<uint8_t> Body;

	bool IsMore() const { return (Flags & ZmtpFlagMore) != 0; }
	bool IsCommand() const { return (Flags & ZmtpFlagCommand) != 0; }
};

// Appends our 64-byte greeting (ZMTP 3.0, mechanism NULL, as-server = 0).
void ZmtpAppendGreeting(std::vector<uint8_t>& Out);

// Appends one frame. Uses the LONG form automatically when Size > 255.
void ZmtpAppendFrame(std::vector<uint8_t>& Out, uint8_t Flags, const uint8_t* Body, size_t Size);

// Appends all frames of a message, setting MORE on all but the last.
void ZmtpAppendMessage(std::vector<uint8_t>& Out, const Multipart& Frames);

// Appends a command frame: name (1-byte length prefix) followed by Data.
void ZmtpAppendCommand(std::vector<uint8_t>& Out, const std::string& Name, const uint8_t* Data, size_t Size);

// Appends a READY command with Socket-Type (and an empty Identity property
// when IncludeEmptyIdentity is true, as DEALER does).
void ZmtpAppendReady(std::vector<uint8_t>& Out, const std::string& SocketType, bool IncludeEmptyIdentity);

// Splits a command frame body into its name and the data after the name.
bool ZmtpParseCommand(const ZmtpFrame& Command, std::string& Name, const uint8_t*& Data, size_t& DataSize,
	std::string& ErrorText);

struct ZmtpReadyInfo
{
	std::string SocketType;
	bool HasIdentity = false;
	std::vector<uint8_t> Identity;
};

// Parses the data part of a READY command (properties list).
bool ZmtpParseReady(const uint8_t* Data, size_t Size, ZmtpReadyInfo& Info, std::string& ErrorText);

enum class GreetingResult
{
	NeedMore,
	Complete, // 64 bytes consumed and valid
	Invalid
};

enum class DecodeResult
{
	NeedMore,
	GotFrame,
	Error
};

// Incremental decoder. Feed arbitrary byte chunks with Append(); pull the
// greeting first, then frames. Tolerates any split of the byte stream.
class ZmtpFrameDecoder
{
public:
	explicit ZmtpFrameDecoder(size_t MaxBodySize = 64u * 1024u * 1024u);

	void Reset();
	void Append(const uint8_t* Data, size_t Size);

	// Validates the peer greeting as soon as enough bytes are known (so that a
	// non-ZMTP peer is rejected early) and consumes it when complete.
	// Requires ZMTP >= 3.0 and mechanism NULL.
	GreetingResult TakeGreeting(std::string& ErrorText);

	DecodeResult Next(ZmtpFrame& Out, std::string& ErrorText);

	size_t BufferedSize() const { return Buffer.size() - ReadPos; }
	int PeerMajorVersion() const { return PeerMajor; }
	int PeerMinorVersion() const { return PeerMinor; }

private:
	std::vector<uint8_t> Buffer;
	size_t ReadPos = 0;
	size_t MaxBody;
	int PeerMajor = 0;
	int PeerMinor = 0;
};

// ---------------------------------------------------------------------------
// ZmtpSocket
// ---------------------------------------------------------------------------

enum class ZmtpSocketType
{
	Dealer,
	Sub
};

enum class ZmtpState
{
	Closed,       // Never connected or Close() was called.
	Disconnected, // Waiting for the reconnect back-off to elapse.
	Connecting,   // TCP connect in progress.
	Handshaking,  // Greeting / READY exchange.
	Ready         // Handshake complete; messages flow.
};

struct ZmtpOptions
{
	// High water marks, counted in messages (like ZMQ_SNDHWM / ZMQ_RCVHWM).
	size_t SendHwm = 1000;
	size_t ReceiveHwm = 1000;

	// Reconnect back-off: starts at ReconnectInitialMs, doubles up to
	// ReconnectMaxMs. Reset to the initial value once a handshake completes.
	int ReconnectInitialMs = 100;
	int ReconnectMaxMs = 2000;

	// TCP connect + handshake must finish within this time or the attempt fails.
	int ConnectTimeoutMs = 5000;

	// Frames larger than this are a protocol error (connection is dropped).
	size_t MaxFrameSize = 64u * 1024u * 1024u;

	// libzmq keeps unsent messages across a reconnect. Set true to discard
	// them on disconnect (e.g. to avoid sending stale data before a new HELLO).
	bool ClearSendQueueOnDisconnect = false;
};

class ZmtpSocket
{
public:
	ZmtpSocket(ZmtpSocketType InType, StreamSocketFactory InFactory, const ZmtpOptions& InOptions = ZmtpOptions());
	~ZmtpSocket();

	ZmtpSocket(const ZmtpSocket&) = delete;
	ZmtpSocket& operator=(const ZmtpSocket&) = delete;

	void SetLogCallback(LogCallback Callback) { Log = std::move(Callback); }

	// Arms the socket for Host:Port. No I/O happens until Poll(). Calling it
	// again (also after Close()) restarts with the new endpoint.
	void Connect(const std::string& HostName, uint16_t PortNumber);

	// Closes the connection, discards all queued data and stops reconnecting.
	void Close();

	// SUB only (returns false for DEALER). Prefix may contain any bytes; the
	// empty prefix subscribes to everything. Subscriptions are remembered and
	// re-sent automatically after every reconnect.
	bool Subscribe(const std::string& Prefix);
	bool Unsubscribe(const std::string& Prefix);

	// Queues a message (at least one frame). Returns false (message dropped)
	// when the queue already holds SendHwm messages or Frames is empty. Queuing
	// is allowed while not connected.
	bool SendMultipart(const Multipart& Frames);

	// Pops the oldest complete received message. Returns false when none.
	bool TryReceiveMultipart(Multipart& Frames);

	// Drives connect, handshake, reconnect and non-blocking I/O. Cheap when
	// idle; call it every frame/tick.
	void Poll();

	bool IsReady() const { return State == ZmtpState::Ready; }
	ZmtpState GetState() const { return State; }

	// Starts at 0, +1 each time a handshake completes (so 1 after the first
	// successful connection, 2 after the first reconnection, ...). Upper layers
	// resend their HELLO when IsReady() and the value differs from the one they
	// last acted on.
	uint32_t Generation() const { return GenerationCounter; }

	size_t PendingSendCount() const { return SendQueue.size(); }
	size_t PendingReceiveCount() const { return ReceiveQueue.size(); }

private:
	using TimePoint = std::chrono::steady_clock::time_point;

	void LogMessage(int Level, const std::string& Message) const;
	void StartConnect(TimePoint Now);
	void Fail(const std::string& Reason, TimePoint Now);
	void TearDownStream();
	void OnGreetingSent();
	bool ProcessIncoming(TimePoint Now);
	bool HandleHandshakeFrame(const ZmtpFrame& FrameIn, TimePoint Now);
	bool PumpSend(TimePoint Now);
	bool PumpReceive(TimePoint Now);
	void EnqueueSubscription(bool bIsSubscribe, const std::string& Prefix);

	ZmtpSocketType SocketType;
	StreamSocketFactory StreamFactory;
	ZmtpOptions Options;
	LogCallback Log;

	std::string Host;
	uint16_t Port = 0;
	ZmtpState State = ZmtpState::Closed;
	std::unique_ptr<IStreamSocket> Stream;
	uint32_t GenerationCounter = 0;

	TimePoint NextAttempt;
	TimePoint Deadline;
	int BackoffMs = 0;
	uint32_t FailStreak = 0;

	// Handshake progress.
	bool GreetingReceived = false;
	bool ReadySent = false;
	ZmtpFrameDecoder Decoder;

	// Output: control bytes (greeting / READY / subscriptions / PONG) are sent
	// ahead of queued messages, but never in the middle of a message.
	std::vector<uint8_t> ControlOut;
	size_t ControlOffset = 0;
	std::deque<std::vector<uint8_t>> SendQueue;
	size_t MessageOffset = 0;

	// Input.
	Multipart PartialMessage;
	std::deque<Multipart> ReceiveQueue;

	std::vector<std::string> Subscriptions;
	std::vector<uint8_t> ReadChunk;
};

} // namespace Net
} // namespace StylyNetSync
