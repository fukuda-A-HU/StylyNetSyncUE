// Zmtp.cpp
// Part of the STYLY-NetSync Unreal Engine port. Counterpart of the NetMQ
// DealerSocket / SubscriberSocket usage in ConnectionManager.cs.
// See Zmtp.h for the overview.

#include "Zmtp.h"

#include <algorithm>
#include <cstring>

namespace StylyNetSync
{
namespace Net
{
namespace
{

constexpr size_t ZmtpReadChunkSize = 64u * 1024u;
constexpr int ZmtpMaxReadsPerPoll = 256;
constexpr size_t ZmtpMaxPartsPerMessage = 65536;

const char* const ZmtpMechanismNull = "NULL";

std::string ZmtpToLower(const std::string& Text)
{
	std::string Result = Text;
	for (size_t Index = 0; Index < Result.size(); ++Index)
	{
		const char Ch = Result[Index];
		if (Ch >= 'A' && Ch <= 'Z')
		{
			Result[Index] = static_cast<char>(Ch - 'A' + 'a');
		}
	}
	return Result;
}

bool ZmtpIsCompatiblePeer(ZmtpSocketType Type, const std::string& PeerType)
{
	if (Type == ZmtpSocketType::Dealer)
	{
		return PeerType == "ROUTER" || PeerType == "DEALER" || PeerType == "REP";
	}
	return PeerType == "PUB" || PeerType == "XPUB";
}

} // namespace

// ---------------------------------------------------------------------------
// Codec
// ---------------------------------------------------------------------------

void ZmtpAppendGreeting(std::vector<uint8_t>& Out)
{
	uint8_t Greeting[ZmtpGreetingSize];
	std::memset(Greeting, 0, sizeof(Greeting));
	Greeting[0] = 0xFF;
	Greeting[9] = 0x7F;
	Greeting[10] = 3; // major
	Greeting[11] = 0; // minor
	std::memcpy(Greeting + 12, ZmtpMechanismNull, 4);
	Greeting[32] = 0; // as-server = 0 (client)
	Out.insert(Out.end(), Greeting, Greeting + ZmtpGreetingSize);
}

void ZmtpAppendFrame(std::vector<uint8_t>& Out, uint8_t Flags, const uint8_t* Body, size_t Size)
{
	const bool bLong = Size > 255;
	const uint8_t FinalFlags = bLong ? static_cast<uint8_t>(Flags | ZmtpFlagLong) : static_cast<uint8_t>(Flags & ~ZmtpFlagLong);
	Out.push_back(FinalFlags);
	if (bLong)
	{
		const uint64_t Length = static_cast<uint64_t>(Size);
		for (int Shift = 56; Shift >= 0; Shift -= 8)
		{
			Out.push_back(static_cast<uint8_t>((Length >> Shift) & 0xFFu));
		}
	}
	else
	{
		Out.push_back(static_cast<uint8_t>(Size));
	}
	if (Size > 0)
	{
		Out.insert(Out.end(), Body, Body + Size);
	}
}

void ZmtpAppendMessage(std::vector<uint8_t>& Out, const Multipart& Frames)
{
	size_t Total = 0;
	for (size_t Index = 0; Index < Frames.size(); ++Index)
	{
		Total += Frames[Index].size() + 9;
	}
	Out.reserve(Out.size() + Total);
	for (size_t Index = 0; Index < Frames.size(); ++Index)
	{
		const uint8_t Flags = (Index + 1 < Frames.size()) ? ZmtpFlagMore : static_cast<uint8_t>(0);
		ZmtpAppendFrame(Out, Flags, Frames[Index].data(), Frames[Index].size());
	}
}

void ZmtpAppendCommand(std::vector<uint8_t>& Out, const std::string& Name, const uint8_t* Data, size_t Size)
{
	std::vector<uint8_t> Body;
	Body.reserve(1 + Name.size() + Size);
	Body.push_back(static_cast<uint8_t>(Name.size()));
	Body.insert(Body.end(), Name.begin(), Name.end());
	if (Size > 0)
	{
		Body.insert(Body.end(), Data, Data + Size);
	}
	ZmtpAppendFrame(Out, ZmtpFlagCommand, Body.data(), Body.size());
}

namespace
{

void ZmtpAppendProperty(std::vector<uint8_t>& Out, const std::string& Name, const std::string& Value)
{
	Out.push_back(static_cast<uint8_t>(Name.size()));
	Out.insert(Out.end(), Name.begin(), Name.end());
	const uint32_t Length = static_cast<uint32_t>(Value.size());
	Out.push_back(static_cast<uint8_t>((Length >> 24) & 0xFFu));
	Out.push_back(static_cast<uint8_t>((Length >> 16) & 0xFFu));
	Out.push_back(static_cast<uint8_t>((Length >> 8) & 0xFFu));
	Out.push_back(static_cast<uint8_t>(Length & 0xFFu));
	Out.insert(Out.end(), Value.begin(), Value.end());
}

} // namespace

void ZmtpAppendReady(std::vector<uint8_t>& Out, const std::string& SocketType, bool IncludeEmptyIdentity)
{
	std::vector<uint8_t> Properties;
	ZmtpAppendProperty(Properties, "Socket-Type", SocketType);
	if (IncludeEmptyIdentity)
	{
		ZmtpAppendProperty(Properties, "Identity", std::string());
	}
	ZmtpAppendCommand(Out, "READY", Properties.data(), Properties.size());
}

bool ZmtpParseCommand(const ZmtpFrame& Command, std::string& Name, const uint8_t*& Data, size_t& DataSize,
	std::string& ErrorText)
{
	const std::vector<uint8_t>& Body = Command.Body;
	if (Body.empty())
	{
		ErrorText = "empty command frame";
		return false;
	}
	const size_t NameLength = Body[0];
	if (1 + NameLength > Body.size())
	{
		ErrorText = "truncated command name";
		return false;
	}
	Name.assign(reinterpret_cast<const char*>(Body.data() + 1), NameLength);
	Data = Body.data() + 1 + NameLength;
	DataSize = Body.size() - 1 - NameLength;
	return true;
}

bool ZmtpParseReady(const uint8_t* Data, size_t Size, ZmtpReadyInfo& Info, std::string& ErrorText)
{
	Info = ZmtpReadyInfo();
	size_t Pos = 0;
	bool bHasSocketType = false;
	while (Pos < Size)
	{
		const size_t NameLength = Data[Pos];
		++Pos;
		if (NameLength == 0 || Pos + NameLength + 4 > Size)
		{
			ErrorText = "malformed READY property";
			return false;
		}
		const std::string PropName = ZmtpToLower(std::string(reinterpret_cast<const char*>(Data + Pos), NameLength));
		Pos += NameLength;
		const uint32_t ValueLength = (static_cast<uint32_t>(Data[Pos]) << 24) | (static_cast<uint32_t>(Data[Pos + 1]) << 16) |
			(static_cast<uint32_t>(Data[Pos + 2]) << 8) | static_cast<uint32_t>(Data[Pos + 3]);
		Pos += 4;
		if (static_cast<size_t>(ValueLength) > Size - Pos)
		{
			ErrorText = "READY property value overruns the command";
			return false;
		}
		if (PropName == "socket-type")
		{
			Info.SocketType.assign(reinterpret_cast<const char*>(Data + Pos), ValueLength);
			bHasSocketType = true;
		}
		else if (PropName == "identity")
		{
			Info.HasIdentity = true;
			Info.Identity.assign(Data + Pos, Data + Pos + ValueLength);
		}
		Pos += ValueLength;
	}
	if (!bHasSocketType)
	{
		ErrorText = "READY without Socket-Type";
		return false;
	}
	return true;
}

ZmtpFrameDecoder::ZmtpFrameDecoder(size_t MaxBodySize) : MaxBody(MaxBodySize) {}

void ZmtpFrameDecoder::Reset()
{
	Buffer.clear();
	ReadPos = 0;
	PeerMajor = 0;
	PeerMinor = 0;
}

void ZmtpFrameDecoder::Append(const uint8_t* Data, size_t Size)
{
	if (ReadPos == Buffer.size())
	{
		Buffer.clear();
		ReadPos = 0;
	}
	else if (ReadPos > 65536 && ReadPos * 2 > Buffer.size())
	{
		Buffer.erase(Buffer.begin(), Buffer.begin() + static_cast<std::ptrdiff_t>(ReadPos));
		ReadPos = 0;
	}
	if (Size > 0)
	{
		Buffer.insert(Buffer.end(), Data, Data + Size);
	}
}

GreetingResult ZmtpFrameDecoder::TakeGreeting(std::string& ErrorText)
{
	const size_t Available = Buffer.size() - ReadPos;
	const uint8_t* Bytes = Buffer.data() + ReadPos;
	if (Available >= 1 && Bytes[0] != 0xFF)
	{
		ErrorText = "peer is not speaking ZMTP (bad signature)";
		return GreetingResult::Invalid;
	}
	if (Available >= 10 && (Bytes[9] & 0x01) == 0)
	{
		ErrorText = "peer is not speaking ZMTP (bad signature)";
		return GreetingResult::Invalid;
	}
	if (Available >= 11)
	{
		PeerMajor = Bytes[10];
		if (PeerMajor < 3)
		{
			ErrorText = "peer speaks ZMTP < 3.0";
			return GreetingResult::Invalid;
		}
	}
	if (Available >= 12)
	{
		PeerMinor = Bytes[11];
	}
	if (Available >= 32)
	{
		uint8_t Expected[20];
		std::memset(Expected, 0, sizeof(Expected));
		std::memcpy(Expected, ZmtpMechanismNull, 4);
		if (std::memcmp(Bytes + 12, Expected, sizeof(Expected)) != 0)
		{
			ErrorText = "peer requires an unsupported security mechanism (only NULL is supported)";
			return GreetingResult::Invalid;
		}
	}
	if (Available < ZmtpGreetingSize)
	{
		return GreetingResult::NeedMore;
	}
	ReadPos += ZmtpGreetingSize;
	return GreetingResult::Complete;
}

DecodeResult ZmtpFrameDecoder::Next(ZmtpFrame& Out, std::string& ErrorText)
{
	const size_t Available = Buffer.size() - ReadPos;
	if (Available < 2)
	{
		return DecodeResult::NeedMore;
	}
	const uint8_t* Bytes = Buffer.data() + ReadPos;
	const uint8_t Flags = Bytes[0];
	if ((Flags & 0xF8u) != 0)
	{
		ErrorText = "frame with reserved flag bits set";
		return DecodeResult::Error;
	}
	size_t HeaderSize = 2;
	uint64_t BodySize = Bytes[1];
	if ((Flags & ZmtpFlagLong) != 0)
	{
		HeaderSize = 9;
		if (Available < HeaderSize)
		{
			return DecodeResult::NeedMore;
		}
		BodySize = 0;
		for (size_t Index = 1; Index <= 8; ++Index)
		{
			BodySize = (BodySize << 8) | Bytes[Index];
		}
	}
	if (BodySize > static_cast<uint64_t>(MaxBody))
	{
		ErrorText = "frame exceeds the maximum frame size";
		return DecodeResult::Error;
	}
	const size_t BodyLength = static_cast<size_t>(BodySize);
	if (Available - HeaderSize < BodyLength)
	{
		return DecodeResult::NeedMore;
	}
	Out.Flags = Flags;
	Out.Body.assign(Bytes + HeaderSize, Bytes + HeaderSize + BodyLength);
	ReadPos += HeaderSize + BodyLength;
	return DecodeResult::GotFrame;
}

// ---------------------------------------------------------------------------
// ZmtpSocket
// ---------------------------------------------------------------------------

ZmtpSocket::ZmtpSocket(ZmtpSocketType InType, StreamSocketFactory InFactory, const ZmtpOptions& InOptions)
	: SocketType(InType)
	, StreamFactory(std::move(InFactory))
	, Options(InOptions)
	, NextAttempt(std::chrono::steady_clock::now())
	, Deadline(std::chrono::steady_clock::now())
	, Decoder(InOptions.MaxFrameSize)
	, ReadChunk(ZmtpReadChunkSize)
{
}

ZmtpSocket::~ZmtpSocket()
{
	TearDownStream();
}

void ZmtpSocket::LogMessage(int Level, const std::string& Message) const
{
	if (Log)
	{
		Log(Level, Message);
	}
}

void ZmtpSocket::Connect(const std::string& HostName, uint16_t PortNumber)
{
	TearDownStream();
	Host = HostName;
	Port = PortNumber;
	BackoffMs = 0;
	FailStreak = 0;
	State = ZmtpState::Disconnected;
	NextAttempt = std::chrono::steady_clock::now();
}

void ZmtpSocket::Close()
{
	TearDownStream();
	SendQueue.clear();
	ReceiveQueue.clear();
	State = ZmtpState::Closed;
	BackoffMs = 0;
	FailStreak = 0;
}

void ZmtpSocket::TearDownStream()
{
	if (Stream)
	{
		Stream->Close();
		Stream.reset();
	}
	// A message that was only partially written cannot be resumed on a new
	// connection, so it is dropped (libzmq behaves the same).
	if (MessageOffset > 0 && !SendQueue.empty())
	{
		SendQueue.pop_front();
	}
	MessageOffset = 0;
	if (Options.ClearSendQueueOnDisconnect)
	{
		SendQueue.clear();
	}
	ControlOut.clear();
	ControlOffset = 0;
	Decoder.Reset();
	PartialMessage.clear();
	GreetingReceived = false;
	ReadySent = false;
}

void ZmtpSocket::Fail(const std::string& Reason, TimePoint Now)
{
	const bool bWasReady = (State == ZmtpState::Ready);
	TearDownStream();
	State = ZmtpState::Disconnected;
	++FailStreak;
	if (BackoffMs <= 0)
	{
		BackoffMs = Options.ReconnectInitialMs;
	}
	NextAttempt = Now + std::chrono::milliseconds(BackoffMs);
	BackoffMs = (std::min)(BackoffMs * 2, Options.ReconnectMaxMs);
	const std::string Text = "[" + Host + ":" + std::to_string(Port) + "] " + Reason;
	LogMessage((bWasReady || FailStreak == 1) ? LogWarning : LogDebug, Text);
}

void ZmtpSocket::StartConnect(TimePoint Now)
{
	Stream = StreamFactory ? StreamFactory() : nullptr;
	if (!Stream)
	{
		Fail("stream socket factory returned null", Now);
		return;
	}
	std::string ErrorText;
	if (!Stream->BeginConnect(Host, Port, ErrorText))
	{
		Fail("connect failed: " + ErrorText, Now);
		return;
	}
	State = ZmtpState::Connecting;
	Deadline = Now + std::chrono::milliseconds(Options.ConnectTimeoutMs);
}

void ZmtpSocket::OnGreetingSent()
{
	ZmtpAppendGreeting(ControlOut);
}

void ZmtpSocket::Poll()
{
	if (State == ZmtpState::Closed)
	{
		return;
	}
	const TimePoint Now = std::chrono::steady_clock::now();

	if (State == ZmtpState::Disconnected)
	{
		if (Now < NextAttempt)
		{
			return;
		}
		StartConnect(Now);
		if (State != ZmtpState::Connecting)
		{
			return;
		}
	}

	if (State == ZmtpState::Connecting)
	{
		std::string ErrorText;
		const ConnectStatus Status = Stream->PollConnect(ErrorText);
		if (Status == ConnectStatus::Failed)
		{
			Fail("connect failed: " + ErrorText, Now);
			return;
		}
		if (Status == ConnectStatus::InProgress)
		{
			if (Now >= Deadline)
			{
				Fail("connect timed out", Now);
			}
			return;
		}
		State = ZmtpState::Handshaking;
		Deadline = Now + std::chrono::milliseconds(Options.ConnectTimeoutMs);
		OnGreetingSent();
	}

	// Handshaking or Ready.
	if (!PumpSend(Now))
	{
		return;
	}
	if (!ProcessIncoming(Now))
	{
		return;
	}
	if (!PumpReceive(Now))
	{
		return;
	}
	if (!PumpSend(Now))
	{
		return;
	}
	if (State == ZmtpState::Handshaking && Now >= Deadline)
	{
		Fail("handshake timed out", Now);
	}
}

bool ZmtpSocket::PumpSend(TimePoint Now)
{
	for (;;)
	{
		const uint8_t* Data = nullptr;
		size_t Size = 0;
		bool bControl = false;
		if (MessageOffset == 0 && ControlOffset < ControlOut.size())
		{
			Data = ControlOut.data() + ControlOffset;
			Size = ControlOut.size() - ControlOffset;
			bControl = true;
		}
		else if (State == ZmtpState::Ready && !SendQueue.empty())
		{
			const std::vector<uint8_t>& Front = SendQueue.front();
			Data = Front.data() + MessageOffset;
			Size = Front.size() - MessageOffset;
		}
		else
		{
			if (ControlOffset >= ControlOut.size())
			{
				ControlOut.clear();
				ControlOffset = 0;
			}
			return true;
		}

		const IoResult Result = Stream->Send(Data, Size);
		if (Result.Status == IoStatus::WouldBlock || (Result.Status == IoStatus::Ok && Result.Bytes == 0))
		{
			return true;
		}
		if (Result.Status != IoStatus::Ok)
		{
			Fail(Result.Status == IoStatus::Closed ? "connection closed while sending" : "send failed", Now);
			return false;
		}
		if (bControl)
		{
			ControlOffset += Result.Bytes;
		}
		else
		{
			MessageOffset += Result.Bytes;
			if (MessageOffset >= SendQueue.front().size())
			{
				SendQueue.pop_front();
				MessageOffset = 0;
			}
		}
	}
}

bool ZmtpSocket::ProcessIncoming(TimePoint Now)
{
	std::string ErrorText;
	if (!GreetingReceived)
	{
		const GreetingResult Greeting = Decoder.TakeGreeting(ErrorText);
		if (Greeting == GreetingResult::Invalid)
		{
			Fail("invalid greeting: " + ErrorText, Now);
			return false;
		}
		if (Greeting == GreetingResult::NeedMore)
		{
			return true;
		}
		GreetingReceived = true;
		if (!ReadySent)
		{
			ReadySent = true;
			ZmtpAppendReady(ControlOut, SocketType == ZmtpSocketType::Dealer ? "DEALER" : "SUB", SocketType == ZmtpSocketType::Dealer);
		}
	}

	ZmtpFrame Incoming;
	for (;;)
	{
		if (State == ZmtpState::Ready && ReceiveQueue.size() >= Options.ReceiveHwm)
		{
			return true; // back-pressure: leave the rest buffered / unread
		}
		const DecodeResult Decoded = Decoder.Next(Incoming, ErrorText);
		if (Decoded == DecodeResult::NeedMore)
		{
			return true;
		}
		if (Decoded == DecodeResult::Error)
		{
			Fail("protocol error: " + ErrorText, Now);
			return false;
		}
		if (State == ZmtpState::Handshaking)
		{
			if (!HandleHandshakeFrame(Incoming, Now))
			{
				return false;
			}
			continue;
		}

		// Ready state.
		if (Incoming.IsCommand())
		{
			std::string Name;
			const uint8_t* Data = nullptr;
			size_t DataSize = 0;
			if (!ZmtpParseCommand(Incoming, Name, Data, DataSize, ErrorText))
			{
				Fail("protocol error: " + ErrorText, Now);
				return false;
			}
			if (Name == "PING")
			{
				if (DataSize >= 2)
				{
					ZmtpAppendCommand(ControlOut, "PONG", Data + 2, DataSize - 2);
				}
			}
			else if (Name == "ERROR")
			{
				Fail("peer sent ERROR command", Now);
				return false;
			}
			// Other commands (PONG, SUBSCRIBE, CANCEL, ...) are ignored.
			continue;
		}
		if (PartialMessage.size() >= ZmtpMaxPartsPerMessage)
		{
			Fail("protocol error: too many message parts", Now);
			return false;
		}
		const bool bMore = Incoming.IsMore();
		PartialMessage.push_back(std::move(Incoming.Body));
		if (!bMore)
		{
			ReceiveQueue.push_back(std::move(PartialMessage));
			PartialMessage.clear();
		}
	}
}

bool ZmtpSocket::HandleHandshakeFrame(const ZmtpFrame& FrameIn, TimePoint Now)
{
	if (!FrameIn.IsCommand())
	{
		Fail("protocol error: data frame before READY", Now);
		return false;
	}
	std::string Name;
	const uint8_t* Data = nullptr;
	size_t DataSize = 0;
	std::string ErrorText;
	if (!ZmtpParseCommand(FrameIn, Name, Data, DataSize, ErrorText))
	{
		Fail("protocol error: " + ErrorText, Now);
		return false;
	}
	if (Name == "ERROR")
	{
		std::string Reason;
		if (DataSize >= 1 && static_cast<size_t>(Data[0]) + 1 <= DataSize)
		{
			Reason.assign(reinterpret_cast<const char*>(Data + 1), Data[0]);
		}
		Fail("peer rejected the handshake: " + Reason, Now);
		return false;
	}
	if (Name != "READY")
	{
		Fail("protocol error: expected READY, got " + Name, Now);
		return false;
	}
	ZmtpReadyInfo Info;
	if (!ZmtpParseReady(Data, DataSize, Info, ErrorText))
	{
		Fail("protocol error: " + ErrorText, Now);
		return false;
	}
	if (!ZmtpIsCompatiblePeer(SocketType, Info.SocketType))
	{
		Fail("incompatible peer socket type " + Info.SocketType, Now);
		return false;
	}
	State = ZmtpState::Ready;
	++GenerationCounter;
	BackoffMs = 0;
	FailStreak = 0;
	for (size_t Index = 0; Index < Subscriptions.size(); ++Index)
	{
		EnqueueSubscription(true, Subscriptions[Index]);
	}
	LogMessage(LogInfo, "[" + Host + ":" + std::to_string(Port) + "] ready (peer " + Info.SocketType + ", ZMTP " +
		std::to_string(Decoder.PeerMajorVersion()) + "." + std::to_string(Decoder.PeerMinorVersion()) + ", generation " +
		std::to_string(GenerationCounter) + ")");
	return true;
}

bool ZmtpSocket::PumpReceive(TimePoint Now)
{
	for (int Iteration = 0; Iteration < ZmtpMaxReadsPerPoll; ++Iteration)
	{
		if (State == ZmtpState::Ready && ReceiveQueue.size() >= Options.ReceiveHwm)
		{
			return true;
		}
		const IoResult Result = Stream->Recv(ReadChunk.data(), ReadChunk.size());
		if (Result.Status == IoStatus::WouldBlock || (Result.Status == IoStatus::Ok && Result.Bytes == 0))
		{
			return true;
		}
		if (Result.Status == IoStatus::Closed || Result.Status == IoStatus::Failed)
		{
			// Data read earlier was already parsed. Complete messages stay in the queue.
			Fail(Result.Status == IoStatus::Closed ? "connection closed by peer" : "receive failed", Now);
			return false;
		}
		Decoder.Append(ReadChunk.data(), Result.Bytes);
		if (!ProcessIncoming(Now))
		{
			return false;
		}
	}
	return true;
}

bool ZmtpSocket::Subscribe(const std::string& Prefix)
{
	if (SocketType != ZmtpSocketType::Sub)
	{
		return false;
	}
	if (std::find(Subscriptions.begin(), Subscriptions.end(), Prefix) != Subscriptions.end())
	{
		return true;
	}
	Subscriptions.push_back(Prefix);
	if (State == ZmtpState::Ready)
	{
		EnqueueSubscription(true, Prefix);
	}
	return true;
}

bool ZmtpSocket::Unsubscribe(const std::string& Prefix)
{
	if (SocketType != ZmtpSocketType::Sub)
	{
		return false;
	}
	const std::vector<std::string>::iterator It = std::find(Subscriptions.begin(), Subscriptions.end(), Prefix);
	if (It == Subscriptions.end())
	{
		return true;
	}
	Subscriptions.erase(It);
	if (State == ZmtpState::Ready)
	{
		EnqueueSubscription(false, Prefix);
	}
	return true;
}

void ZmtpSocket::EnqueueSubscription(bool bIsSubscribe, const std::string& Prefix)
{
	std::vector<uint8_t> Body;
	Body.reserve(1 + Prefix.size());
	Body.push_back(bIsSubscribe ? static_cast<uint8_t>(1) : static_cast<uint8_t>(0));
	Body.insert(Body.end(), Prefix.begin(), Prefix.end());
	ZmtpAppendFrame(ControlOut, 0, Body.data(), Body.size());
}

bool ZmtpSocket::SendMultipart(const Multipart& Frames)
{
	if (State == ZmtpState::Closed || Frames.empty() || SendQueue.size() >= Options.SendHwm)
	{
		return false;
	}
	std::vector<uint8_t> Encoded;
	ZmtpAppendMessage(Encoded, Frames);
	SendQueue.push_back(std::move(Encoded));
	return true;
}

bool ZmtpSocket::TryReceiveMultipart(Multipart& Frames)
{
	if (ReceiveQueue.empty())
	{
		return false;
	}
	Frames = std::move(ReceiveQueue.front());
	ReceiveQueue.pop_front();
	return true;
}

} // namespace Net
} // namespace StylyNetSync
