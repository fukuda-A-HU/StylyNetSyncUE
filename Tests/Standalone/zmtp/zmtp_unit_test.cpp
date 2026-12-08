// zmtp_unit_test.cpp
// Deterministic tests of the ZMTP codec and ZmtpSocket against an in-memory fake
// peer (no network): byte-by-byte delivery, partial sends, rejection paths,
// reconnect, back-pressure.

#include "Zmtp.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace StylyNetSync::Net;

namespace
{

int GFailures = 0;

#define TEST_CHECK(Cond)                                                         \
	do                                                                           \
	{                                                                            \
		if (!(Cond))                                                             \
		{                                                                        \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #Cond); \
			++GFailures;                                                         \
		}                                                                        \
	} while (0)

struct FakeLink
{
	std::deque<uint8_t> Inbox;   // bytes the "peer" delivers to the client
	std::vector<uint8_t> Outbox; // bytes the client wrote
	size_t MaxSend = 1000000;    // bytes accepted per Send call
	size_t MaxRecv = 1000000;    // bytes returned per Recv call
	bool bPeerClosed = false;
	bool bClosed = false;
};

class FakeStream : public IStreamSocket
{
public:
	explicit FakeStream(std::shared_ptr<FakeLink> InLink) : Link(std::move(InLink)) {}
	bool BeginConnect(const std::string&, uint16_t, std::string&) override { return true; }
	ConnectStatus PollConnect(std::string&) override { return ConnectStatus::Connected; }
	IoResult Send(const uint8_t* Data, size_t Size) override
	{
		IoResult Result;
		const size_t Count = (std::min)(Size, Link->MaxSend);
		Link->Outbox.insert(Link->Outbox.end(), Data, Data + Count);
		Result.Status = Count ? IoStatus::Ok : IoStatus::WouldBlock;
		Result.Bytes = Count;
		return Result;
	}
	IoResult Recv(uint8_t* Buffer, size_t Capacity) override
	{
		IoResult Result;
		if (Link->Inbox.empty())
		{
			Result.Status = Link->bPeerClosed ? IoStatus::Closed : IoStatus::WouldBlock;
			return Result;
		}
		const size_t Count = (std::min)((std::min)(Capacity, Link->MaxRecv), Link->Inbox.size());
		for (size_t Index = 0; Index < Count; ++Index)
		{
			Buffer[Index] = Link->Inbox.front();
			Link->Inbox.pop_front();
		}
		Result.Status = IoStatus::Ok;
		Result.Bytes = Count;
		return Result;
	}
	void Close() override { Link->bClosed = true; }

private:
	std::shared_ptr<FakeLink> Link;
};

struct Harness
{
	std::vector<std::shared_ptr<FakeLink>> Links;
	std::unique_ptr<ZmtpSocket> Socket;
	std::vector<std::string> Logs;

	explicit Harness(ZmtpSocketType Type, ZmtpOptions Options = ZmtpOptions())
	{
		Options.ReconnectInitialMs = 1;
		Options.ReconnectMaxMs = 2;
		Socket.reset(new ZmtpSocket(
			Type,
			[this]() -> std::unique_ptr<IStreamSocket> {
				Links.push_back(std::make_shared<FakeLink>());
				return std::unique_ptr<IStreamSocket>(new FakeStream(Links.back()));
			},
			Options));
		Socket->SetLogCallback([this](int Level, const std::string& Message) { Logs.push_back(std::to_string(Level) + " " + Message); });
	}
	FakeLink& Cur() { return *Links.back(); }
};

void PeerGreeting(std::vector<uint8_t>& Out, uint8_t Major = 3, const char* Mechanism = "NULL")
{
	uint8_t Greeting[64];
	std::memset(Greeting, 0, sizeof(Greeting));
	Greeting[0] = 0xFF;
	Greeting[9] = 0x7F;
	Greeting[10] = Major;
	Greeting[11] = 1;
	std::memcpy(Greeting + 12, Mechanism, std::strlen(Mechanism));
	Out.insert(Out.end(), Greeting, Greeting + 64);
}

Multipart Msg(std::initializer_list<std::string> Parts)
{
	Multipart Result;
	for (const std::string& Part : Parts)
	{
		Result.push_back(Frame(Part.begin(), Part.end()));
	}
	return Result;
}

void Feed(Harness& H, const std::vector<uint8_t>& Bytes)
{
	H.Cur().Inbox.insert(H.Cur().Inbox.end(), Bytes.begin(), Bytes.end());
}

void PollN(Harness& H, int Count)
{
	for (int Index = 0; Index < Count; ++Index)
	{
		H.Socket->Poll();
	}
}

// Parses everything the client wrote: greeting + frames.
bool ParseOutbox(const std::vector<uint8_t>& Outbox, std::vector<ZmtpFrame>& Frames)
{
	ZmtpFrameDecoder Decoder;
	Decoder.Append(Outbox.data(), Outbox.size());
	std::string Err;
	if (Decoder.TakeGreeting(Err) != GreetingResult::Complete)
	{
		return false;
	}
	ZmtpFrame Parsed;
	while (Decoder.Next(Parsed, Err) == DecodeResult::GotFrame)
	{
		Frames.push_back(Parsed);
	}
	return Decoder.BufferedSize() == 0;
}

void TestCodec()
{
	std::vector<uint8_t> Out;
	ZmtpAppendMessage(Out, Msg({"a", std::string(300, 'x')}));
	ZmtpFrameDecoder Decoder(1024);
	for (size_t Index = 0; Index < Out.size(); ++Index)
	{
		Decoder.Append(&Out[Index], 1);
	}
	ZmtpFrame One;
	std::string Err;
	TEST_CHECK(Decoder.Next(One, Err) == DecodeResult::GotFrame && One.IsMore() && One.Body.size() == 1 && (One.Flags & ZmtpFlagLong) == 0);
	TEST_CHECK(Decoder.Next(One, Err) == DecodeResult::GotFrame && !One.IsMore() && One.Body.size() == 300 && (One.Flags & ZmtpFlagLong) != 0);
	TEST_CHECK(Decoder.Next(One, Err) == DecodeResult::NeedMore);

	// Oversized frame is an error.
	std::vector<uint8_t> Big;
	const std::vector<uint8_t> BigBody(2000, 1);
	ZmtpAppendFrame(Big, 0, BigBody.data(), BigBody.size());
	ZmtpFrameDecoder Small(1024);
	Small.Append(Big.data(), 9);
	TEST_CHECK(Small.Next(One, Err) == DecodeResult::Error);

	// READY round trip.
	std::vector<uint8_t> Ready;
	ZmtpAppendReady(Ready, "DEALER", true);
	ZmtpFrameDecoder Rd;
	Rd.Append(Ready.data(), Ready.size());
	TEST_CHECK(Rd.Next(One, Err) == DecodeResult::GotFrame && One.IsCommand());
	std::string Name;
	const uint8_t* Data = nullptr;
	size_t DataSize = 0;
	TEST_CHECK(ZmtpParseCommand(One, Name, Data, DataSize, Err) && Name == "READY");
	ZmtpReadyInfo Info;
	TEST_CHECK(ZmtpParseReady(Data, DataSize, Info, Err) && Info.SocketType == "DEALER" && Info.HasIdentity && Info.Identity.empty());
}

void BringUpReady(Harness& H, const char* PeerType, size_t ChunkSize)
{
	std::vector<uint8_t> Peer;
	PeerGreeting(Peer);
	ZmtpAppendReady(Peer, PeerType, false);
	H.Socket->Connect("fake", 1);
	H.Socket->Poll(); // creates the link, sends greeting
	for (size_t Pos = 0; Pos < Peer.size(); Pos += ChunkSize)
	{
		const size_t Count = (std::min)(ChunkSize, Peer.size() - Pos);
		H.Cur().Inbox.insert(H.Cur().Inbox.end(), Peer.begin() + static_cast<std::ptrdiff_t>(Pos),
			Peer.begin() + static_cast<std::ptrdiff_t>(Pos + Count));
		H.Cur().MaxRecv = ChunkSize;
		H.Socket->Poll();
	}
	PollN(H, 3);
}

void TestByteByByteAndLong()
{
	Harness H(ZmtpSocketType::Dealer);
	BringUpReady(H, "ROUTER", 1);
	TEST_CHECK(H.Socket->IsReady());
	TEST_CHECK(H.Socket->Generation() == 1);

	std::vector<uint8_t> Wire;
	const std::string LongText(70000, 'q');
	ZmtpAppendMessage(Wire, Msg({"room", LongText}));
	ZmtpAppendMessage(Wire, Msg({"r2", ""}));
	H.Cur().MaxRecv = 13;
	Feed(H, Wire);
	for (int Index = 0; Index < 20000; ++Index)
	{
		H.Socket->Poll();
	}
	Multipart Got;
	TEST_CHECK(H.Socket->TryReceiveMultipart(Got) && Got.size() == 2 && std::string(Got[0].begin(), Got[0].end()) == "room" &&
		Got[1].size() == 70000);
	TEST_CHECK(H.Socket->TryReceiveMultipart(Got) && Got.size() == 2 && Got[1].empty());
	TEST_CHECK(!H.Socket->TryReceiveMultipart(Got));

	// What we sent: greeting + READY(DEALER, empty Identity).
	std::vector<ZmtpFrame> Frames;
	TEST_CHECK(ParseOutbox(H.Cur().Outbox, Frames) && Frames.size() == 1 && Frames[0].IsCommand());
}

void TestPartialSendAndControlPriority()
{
	Harness H(ZmtpSocketType::Sub);
	H.Socket->Subscribe("room");
	BringUpReady(H, "PUB", 64);
	TEST_CHECK(H.Socket->IsReady());
	H.Cur().MaxSend = 3;
	TEST_CHECK(H.Socket->SendMultipart(Msg({"a", std::string(400, 'z'), "c"})));
	PollN(H, 10);
	TEST_CHECK(H.Socket->Subscribe("other")); // must not be written in the middle of the message
	TEST_CHECK(H.Socket->SendMultipart(Msg({"second"})));
	PollN(H, 1000);
	TEST_CHECK(H.Socket->PendingSendCount() == 0);

	std::vector<ZmtpFrame> Frames;
	TEST_CHECK(ParseOutbox(H.Cur().Outbox, Frames));
	// READY, sub "room", message(3 frames), sub "other", message(1 frame)
	TEST_CHECK(Frames.size() == 7);
	if (Frames.size() == 7)
	{
		TEST_CHECK(Frames[1].Body.size() == 5 && Frames[1].Body[0] == 1);
		TEST_CHECK(Frames[2].IsMore() && Frames[3].IsMore() && !Frames[4].IsMore() && Frames[3].Body.size() == 400);
		TEST_CHECK(Frames[5].Body.size() == 6 && Frames[5].Body[0] == 1 && !Frames[5].IsMore());
		TEST_CHECK(Frames[6].Body.size() == 6);
	}
}

void TestSendHwm()
{
	ZmtpOptions Options;
	Options.SendHwm = 5;
	Harness H(ZmtpSocketType::Dealer, Options);
	H.Socket->Connect("fake", 1);
	int Accepted = 0;
	for (int Index = 0; Index < 9; ++Index)
	{
		if (H.Socket->SendMultipart(Msg({"r", "p"})))
		{
			++Accepted;
		}
	}
	TEST_CHECK(Accepted == 5);
	TEST_CHECK(!H.Socket->SendMultipart(Multipart()));
}

void TestRejections()
{
	{
		Harness H(ZmtpSocketType::Dealer);
		std::vector<uint8_t> Peer;
		PeerGreeting(Peer, 2);
		H.Socket->Connect("fake", 1);
		H.Socket->Poll();
		Feed(H, Peer);
		PollN(H, 3);
		TEST_CHECK(!H.Socket->IsReady() && H.Socket->GetState() == ZmtpState::Disconnected && H.Cur().bClosed);
	}
	{
		Harness H(ZmtpSocketType::Dealer);
		std::vector<uint8_t> Peer;
		PeerGreeting(Peer, 3, "PLAIN");
		H.Socket->Connect("fake", 1);
		H.Socket->Poll();
		Feed(H, Peer);
		PollN(H, 3);
		TEST_CHECK(H.Socket->GetState() == ZmtpState::Disconnected);
	}
	{
		Harness H(ZmtpSocketType::Dealer);
		BringUpReady(H, "PUB", 100); // wrong peer type for DEALER
		TEST_CHECK(!H.Socket->IsReady());
	}
	{
		Harness H(ZmtpSocketType::Dealer);
		std::vector<uint8_t> Peer;
		PeerGreeting(Peer);
		const uint8_t Reason[] = {4, 'n', 'o', 'p', 'e'};
		ZmtpAppendCommand(Peer, "ERROR", Reason, sizeof(Reason));
		H.Socket->Connect("fake", 1);
		H.Socket->Poll();
		Feed(H, Peer);
		PollN(H, 3);
		TEST_CHECK(H.Socket->GetState() == ZmtpState::Disconnected);
		bool bFound = false;
		for (const std::string& Line : H.Logs)
		{
			bFound = bFound || Line.find("nope") != std::string::npos;
		}
		TEST_CHECK(bFound);
	}
	{
		Harness H(ZmtpSocketType::Dealer);
		const std::vector<uint8_t> Junk = {'H', 'T', 'T', 'P', '/', '1', '.', '1'};
		H.Socket->Connect("fake", 1);
		H.Socket->Poll();
		Feed(H, Junk);
		PollN(H, 3);
		TEST_CHECK(H.Socket->GetState() == ZmtpState::Disconnected);
	}
}

void TestReconnectResubscribesAndPing()
{
	Harness H(ZmtpSocketType::Sub);
	H.Socket->Subscribe("room");
	BringUpReady(H, "PUB", 50);
	TEST_CHECK(H.Socket->IsReady() && H.Socket->Generation() == 1);

	// PING -> PONG
	std::vector<uint8_t> Ping;
	const uint8_t PingData[] = {0, 10, 'c', 't', 'x'};
	ZmtpAppendCommand(Ping, "PING", PingData, sizeof(PingData));
	Feed(H, Ping);
	PollN(H, 5);
	std::vector<ZmtpFrame> Frames;
	TEST_CHECK(ParseOutbox(H.Cur().Outbox, Frames));
	bool bPong = false;
	for (const ZmtpFrame& Parsed : Frames)
	{
		bPong = bPong || (Parsed.IsCommand() && Parsed.Body.size() == 1 + 4 + 3 && Parsed.Body[1] == 'P' && Parsed.Body[2] == 'O');
	}
	TEST_CHECK(bPong);

	// Peer drops the connection: reconnect to a fresh link, generation 2, subscription re-sent.
	const size_t LinksBefore = H.Links.size();
	H.Cur().bPeerClosed = true;
	PollN(H, 2);
	TEST_CHECK(H.Socket->GetState() == ZmtpState::Disconnected && !H.Socket->IsReady());
	std::this_thread::sleep_for(std::chrono::milliseconds(5));
	H.Socket->Poll();
	TEST_CHECK(H.Links.size() == LinksBefore + 1);
	std::vector<uint8_t> Peer;
	PeerGreeting(Peer);
	ZmtpAppendReady(Peer, "PUB", false);
	Feed(H, Peer);
	PollN(H, 5);
	TEST_CHECK(H.Socket->IsReady() && H.Socket->Generation() == 2);
	std::vector<ZmtpFrame> Frames2;
	TEST_CHECK(ParseOutbox(H.Cur().Outbox, Frames2) && Frames2.size() == 2 && Frames2[1].Body.size() == 5 && Frames2[1].Body[0] == 1);
}

void TestReceiveBackpressure()
{
	ZmtpOptions Options;
	Options.ReceiveHwm = 2;
	Harness H(ZmtpSocketType::Dealer, Options);
	BringUpReady(H, "ROUTER", 1000);
	std::vector<uint8_t> Wire;
	for (int Index = 0; Index < 5; ++Index)
	{
		ZmtpAppendMessage(Wire, Msg({"r", std::to_string(Index)}));
	}
	Feed(H, Wire);
	PollN(H, 10);
	TEST_CHECK(H.Socket->PendingReceiveCount() == 2);
	std::string Order;
	Multipart Got;
	for (int Round = 0; Round < 10; ++Round)
	{
		while (H.Socket->TryReceiveMultipart(Got))
		{
			Order += std::string(Got[1].begin(), Got[1].end());
		}
		PollN(H, 3);
	}
	TEST_CHECK(Order == "01234");
}

} // namespace

int main()
{
	TestCodec();
	TestByteByByteAndLong();
	TestPartialSendAndControlPriority();
	TestSendHwm();
	TestRejections();
	TestReconnectResubscribesAndPing();
	TestReceiveBackpressure();
	if (GFailures == 0)
	{
		std::printf("zmtp_unit_test: ALL PASSED\n");
		return 0;
	}
	std::printf("zmtp_unit_test: %d FAILURES\n", GFailures);
	return 1;
}
