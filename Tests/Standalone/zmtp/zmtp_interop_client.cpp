// zmtp_interop_client.cpp
// C++ side of the interoperability tests. A Python driver (run_interop_tests.py)
// starts pyzmq peers (and the real STYLY server) and runs this binary in one of
// the modes below; the exit code and the printed lines are the verdict.
//
//   dealer_echo  <port>                    sizes 0..1MB through a ROUTER echo
//   hwm          <port>                    SNDHWM behaviour while not connected
//   dealer_loop  <port> <seconds>          periodic ping + prints GEN / ECHO lines
//   sub_print    <port> <prefix> <seconds> prints GEN / MSG lines
//   burst_dealer <port> <count>            ordered echo of many messages
//   burst_sub    <port> <count>            ordered receipt of many PUB messages
//   server_probe <ctl> <xf> <pub> <room> <hello-hex>   real STYLY server check

#include "PosixStreamSocket.h"
#include "Zmtp.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace StylyNetSync::Net;

namespace
{

using Clock = std::chrono::steady_clock;

void SleepMs(int Ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(Ms));
}

double SecondsSince(Clock::time_point Start)
{
	return std::chrono::duration<double>(Clock::now() - Start).count();
}

void LogToStderr(const char* Name, int Level, const std::string& Message)
{
	std::fprintf(stderr, "[%s L%d] %s\n", Name, Level, Message.c_str());
}

std::unique_ptr<ZmtpSocket> MakeSocket(const char* Name, ZmtpSocketType Type, const ZmtpOptions& Options = ZmtpOptions())
{
	std::unique_ptr<ZmtpSocket> Socket(new ZmtpSocket(Type, MakePosixStreamSocketFactory(), Options));
	const std::string NameCopy = Name;
	Socket->SetLogCallback([NameCopy](int Level, const std::string& Message) { LogToStderr(NameCopy.c_str(), Level, Message); });
	return Socket;
}

Frame ToFrame(const std::string& Text)
{
	return Frame(Text.begin(), Text.end());
}

std::string ToString(const Frame& Bytes)
{
	return std::string(Bytes.begin(), Bytes.end());
}

std::string ToHex(const Frame& Bytes)
{
	static const char* const Digits = "0123456789abcdef";
	std::string Result;
	for (size_t Index = 0; Index < Bytes.size(); ++Index)
	{
		Result.push_back(Digits[Bytes[Index] >> 4]);
		Result.push_back(Digits[Bytes[Index] & 0x0F]);
	}
	return Result;
}

int HexValue(char Ch)
{
	if (Ch >= '0' && Ch <= '9')
	{
		return Ch - '0';
	}
	if (Ch >= 'a' && Ch <= 'f')
	{
		return Ch - 'a' + 10;
	}
	return Ch - 'A' + 10;
}

Frame FromHex(const std::string& Text)
{
	Frame Result;
	for (size_t Index = 0; Index + 1 < Text.size(); Index += 2)
	{
		Result.push_back(static_cast<uint8_t>(HexValue(Text[Index]) * 16 + HexValue(Text[Index + 1])));
	}
	return Result;
}

Frame Pattern(size_t Size, uint32_t Seed)
{
	Frame Result(Size);
	uint32_t State = Seed * 2654435761u + 12345u;
	for (size_t Index = 0; Index < Size; ++Index)
	{
		State = State * 1664525u + 1013904223u;
		Result[Index] = static_cast<uint8_t>(State >> 24);
	}
	return Result;
}

uint16_t ParsePort(const char* Text)
{
	return static_cast<uint16_t>(std::atoi(Text));
}

int ModeDealerEcho(uint16_t Port)
{
	std::unique_ptr<ZmtpSocket> Dealer = MakeSocket("dealer", ZmtpSocketType::Dealer);
	Dealer->Connect("127.0.0.1", Port);
	const Clock::time_point Start = Clock::now();
	while (!Dealer->IsReady())
	{
		Dealer->Poll();
		SleepMs(1);
		if (SecondsSince(Start) > 5.0)
		{
			std::printf("FAIL not ready\n");
			return 1;
		}
	}
	const size_t Sizes[] = {0, 1, 100, 254, 255, 256, 257, 1000, 65535, 65536, 65537, 300000, 1024 * 1024};
	const Frame Room = ToFrame("room-\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88"); // non-ASCII roomId
	for (size_t Index = 0; Index < sizeof(Sizes) / sizeof(Sizes[0]); ++Index)
	{
		const Frame Payload = Pattern(Sizes[Index], static_cast<uint32_t>(Index));
		Multipart Out;
		Out.push_back(Room);
		Out.push_back(Payload);
		if (!Dealer->SendMultipart(Out))
		{
			std::printf("FAIL send refused size=%zu\n", Sizes[Index]);
			return 1;
		}
		Multipart In;
		const Clock::time_point WaitStart = Clock::now();
		while (!Dealer->TryReceiveMultipart(In))
		{
			Dealer->Poll();
			if (SecondsSince(WaitStart) > 10.0)
			{
				std::printf("FAIL timeout size=%zu\n", Sizes[Index]);
				return 1;
			}
		}
		if (In.size() != 2 || In[0] != Room || In[1] != Payload)
		{
			std::printf("FAIL mismatch size=%zu parts=%zu\n", Sizes[Index], In.size());
			return 1;
		}
		std::printf("OK size=%zu\n", Sizes[Index]);
	}
	std::printf("PASS dealer_echo\n");
	return 0;
}

int ModeHwm(uint16_t Port)
{
	ZmtpOptions Options;
	Options.SendHwm = 100;
	std::unique_ptr<ZmtpSocket> Dealer = MakeSocket("dealer", ZmtpSocketType::Dealer, Options);
	Dealer->Connect("127.0.0.1", Port); // nothing listens there
	int Accepted = 0;
	for (int Index = 0; Index < 150; ++Index)
	{
		Multipart Message;
		Message.push_back(ToFrame("room"));
		Message.push_back(ToFrame("x"));
		if (Dealer->SendMultipart(Message))
		{
			++Accepted;
		}
		Dealer->Poll();
	}
	const bool bOk = (Accepted == 100) && !Dealer->IsReady() && Dealer->PendingSendCount() == 100;
	std::printf("%s hwm accepted=%d pending=%zu\n", bOk ? "PASS" : "FAIL", Accepted, Dealer->PendingSendCount());
	return bOk ? 0 : 1;
}

int ModeDealerLoop(uint16_t Port, double Seconds)
{
	std::unique_ptr<ZmtpSocket> Dealer = MakeSocket("dealer", ZmtpSocketType::Dealer);
	Dealer->Connect("127.0.0.1", Port);
	const Clock::time_point Start = Clock::now();
	uint32_t LastGeneration = 0;
	int Counter = 0;
	Clock::time_point LastSend = Start;
	while (SecondsSince(Start) < Seconds)
	{
		Dealer->Poll();
		if (Dealer->Generation() != LastGeneration)
		{
			LastGeneration = Dealer->Generation();
			std::printf("GEN %u\n", LastGeneration);
			std::fflush(stdout);
		}
		if (Dealer->IsReady() && SecondsSince(LastSend) >= 0.02)
		{
			LastSend = Clock::now();
			Multipart Message;
			Message.push_back(ToFrame("room"));
			Message.push_back(ToFrame("ping-g" + std::to_string(LastGeneration) + "-" + std::to_string(Counter++)));
			Dealer->SendMultipart(Message);
		}
		Multipart In;
		while (Dealer->TryReceiveMultipart(In))
		{
			std::printf("ECHO g%u %s\n", LastGeneration, In.size() == 2 ? ToString(In[1]).c_str() : "?");
			std::fflush(stdout);
		}
		SleepMs(1);
	}
	return 0;
}

int ModeSubPrint(uint16_t Port, const std::string& Prefix, double Seconds)
{
	std::unique_ptr<ZmtpSocket> Sub = MakeSocket("sub", ZmtpSocketType::Sub);
	Sub->Subscribe(Prefix);
	Sub->Connect("127.0.0.1", Port);
	const Clock::time_point Start = Clock::now();
	uint32_t LastGeneration = 0;
	while (SecondsSince(Start) < Seconds)
	{
		Sub->Poll();
		if (Sub->Generation() != LastGeneration)
		{
			LastGeneration = Sub->Generation();
			std::printf("GEN %u\n", LastGeneration);
			std::fflush(stdout);
		}
		Multipart In;
		while (Sub->TryReceiveMultipart(In))
		{
			std::printf("MSG g%u parts=%zu topic=%s len=%zu\n", LastGeneration, In.size(), ToHex(In[0]).c_str(),
				In.size() > 1 ? In[1].size() : static_cast<size_t>(0));
			std::fflush(stdout);
		}
		SleepMs(1);
	}
	return 0;
}

std::string SeqText(uint32_t Seq)
{
	char Buffer[16];
	std::snprintf(Buffer, sizeof(Buffer), "%08u", Seq);
	return std::string(Buffer);
}

int ModeBurstDealer(uint16_t Port, uint32_t Count)
{
	std::unique_ptr<ZmtpSocket> Dealer = MakeSocket("dealer", ZmtpSocketType::Dealer);
	Dealer->Connect("127.0.0.1", Port);
	const Clock::time_point Start = Clock::now();
	uint32_t NextSend = 0;
	uint32_t NextRecv = 0;
	uint64_t SendRefused = 0;
	while (NextRecv < Count)
	{
		Dealer->Poll();
		while (NextSend < Count)
		{
			Multipart Message;
			Message.push_back(ToFrame("room"));
			Message.push_back(ToFrame(SeqText(NextSend) + std::string(NextSend % 50, 'p')));
			if (!Dealer->SendMultipart(Message))
			{
				++SendRefused;
				break;
			}
			++NextSend;
		}
		Multipart In;
		while (Dealer->TryReceiveMultipart(In))
		{
			const std::string Text = In.size() == 2 ? ToString(In[1]) : std::string();
			if (Text.substr(0, 8) != SeqText(NextRecv) || Text.size() != 8 + NextRecv % 50)
			{
				std::printf("FAIL order: expected %u got '%s'\n", NextRecv, Text.substr(0, 8).c_str());
				return 1;
			}
			++NextRecv;
		}
		if (SecondsSince(Start) > 60.0)
		{
			std::printf("FAIL timeout sent=%u recv=%u\n", NextSend, NextRecv);
			return 1;
		}
	}
	std::printf("PASS burst_dealer count=%u hwm_refusals=%llu\n", Count, static_cast<unsigned long long>(SendRefused));
	return 0;
}

int ModeBurstSub(uint16_t Port, uint32_t Count)
{
	std::unique_ptr<ZmtpSocket> Sub = MakeSocket("sub", ZmtpSocketType::Sub);
	Sub->Subscribe("room");
	Sub->Connect("127.0.0.1", Port);
	const Clock::time_point Start = Clock::now();
	uint32_t NextRecv = 0;
	bool bAnnouncedReady = false;
	while (NextRecv < Count)
	{
		Sub->Poll();
		if (!bAnnouncedReady && Sub->IsReady())
		{
			bAnnouncedReady = true;
			std::printf("READY\n");
			std::fflush(stdout);
		}
		Multipart In;
		while (Sub->TryReceiveMultipart(In))
		{
			const std::string Topic = ToString(In[0]);
			const std::string Text = In.size() == 2 ? ToString(In[1]) : std::string();
			if (Topic.compare(0, 4, "room") != 0 || Text.substr(0, 8) != SeqText(NextRecv))
			{
				std::printf("FAIL order/filter: expected %u got topic '%s' payload '%s'\n", NextRecv, Topic.c_str(), Text.substr(0, 8).c_str());
				return 1;
			}
			++NextRecv;
		}
		if (SecondsSince(Start) > 60.0)
		{
			std::printf("FAIL timeout recv=%u\n", NextRecv);
			return 1;
		}
	}
	std::printf("PASS burst_sub count=%u\n", Count);
	return 0;
}

int ModeServerProbe(uint16_t ControlPort, uint16_t TransformPort, uint16_t PubPort, const std::string& Room, const std::string& HelloHex)
{
	std::unique_ptr<ZmtpSocket> Control = MakeSocket("control", ZmtpSocketType::Dealer);
	std::unique_ptr<ZmtpSocket> Transform = MakeSocket("transform", ZmtpSocketType::Dealer);
	std::unique_ptr<ZmtpSocket> Sub = MakeSocket("sub", ZmtpSocketType::Sub);
	Sub->Subscribe(Room);
	Control->Connect("127.0.0.1", ControlPort);
	Transform->Connect("127.0.0.1", TransformPort);
	Sub->Connect("127.0.0.1", PubPort);
	const Clock::time_point Start = Clock::now();
	while (!(Control->IsReady() && Transform->IsReady() && Sub->IsReady()))
	{
		Control->Poll();
		Transform->Poll();
		Sub->Poll();
		SleepMs(1);
		if (SecondsSince(Start) > 5.0)
		{
			std::printf("FAIL handshake incomplete control=%d transform=%d sub=%d\n", Control->IsReady(), Transform->IsReady(), Sub->IsReady());
			return 1;
		}
	}
	std::printf("OK all three sockets ready (%.3fs)\n", SecondsSince(Start));

	if (!HelloHex.empty())
	{
		Multipart Hello;
		Hello.push_back(ToFrame(Room));
		Hello.push_back(FromHex(HelloHex));
		Control->SendMultipart(Hello);
	}
	bool bGotMapping = false;
	const Clock::time_point HelloTime = Clock::now();
	while (SecondsSince(HelloTime) < 4.0)
	{
		Control->Poll();
		Transform->Poll();
		Sub->Poll();
		Multipart In;
		while (Control->TryReceiveMultipart(In))
		{
			std::printf("control msg parts=%zu room=%s type=%d len=%zu\n", In.size(), In.size() > 0 ? ToString(In[0]).c_str() : "?",
				(In.size() > 1 && !In[1].empty()) ? In[1][0] : -1, In.size() > 1 ? In[1].size() : static_cast<size_t>(0));
			bGotMapping = bGotMapping || (In.size() == 2 && !In[1].empty() && In[1][0] == 6);
		}
		while (Sub->TryReceiveMultipart(In))
		{
			std::printf("sub msg parts=%zu topic=%s type=%d len=%zu\n", In.size(), In.size() > 0 ? ToString(In[0]).c_str() : "?",
				(In.size() > 1 && !In[1].empty()) ? In[1][0] : -1, In.size() > 1 ? In[1].size() : static_cast<size_t>(0));
			bGotMapping = bGotMapping || (In.size() == 2 && !In[1].empty() && In[1][0] == 6);
		}
		while (Transform->TryReceiveMultipart(In))
		{
			std::printf("transform msg parts=%zu\n", In.size());
		}
		if (bGotMapping)
		{
			break;
		}
		SleepMs(1);
	}
	if (!HelloHex.empty() && !bGotMapping)
	{
		std::printf("FAIL no DEVICE_ID_MAPPING (type 6) received\n");
		return 1;
	}
	// Keep the connections up for a moment so that a protocol problem would show in the server log.
	const Clock::time_point Tail = Clock::now();
	while (SecondsSince(Tail) < 1.0)
	{
		Control->Poll();
		Transform->Poll();
		Sub->Poll();
		SleepMs(1);
	}
	const bool bStillReady = Control->IsReady() && Transform->IsReady() && Sub->IsReady();
	std::printf("%s server_probe mapping=%d stillReady=%d\n", (bStillReady && (HelloHex.empty() || bGotMapping)) ? "PASS" : "FAIL", bGotMapping, bStillReady);
	return bStillReady ? 0 : 1;
}

} // namespace

int main(int Argc, char** Argv)
{
	if (Argc < 3)
	{
		std::fprintf(stderr, "usage: %s <mode> <args...>\n", Argv[0]);
		return 2;
	}
	const std::string Mode = Argv[1];
	if (Mode == "dealer_echo")
	{
		return ModeDealerEcho(ParsePort(Argv[2]));
	}
	if (Mode == "hwm")
	{
		return ModeHwm(ParsePort(Argv[2]));
	}
	if (Mode == "dealer_loop" && Argc >= 4)
	{
		return ModeDealerLoop(ParsePort(Argv[2]), std::atof(Argv[3]));
	}
	if (Mode == "sub_print" && Argc >= 5)
	{
		return ModeSubPrint(ParsePort(Argv[2]), Argv[3], std::atof(Argv[4]));
	}
	if (Mode == "burst_dealer" && Argc >= 4)
	{
		return ModeBurstDealer(ParsePort(Argv[2]), static_cast<uint32_t>(std::atoi(Argv[3])));
	}
	if (Mode == "burst_sub" && Argc >= 4)
	{
		return ModeBurstSub(ParsePort(Argv[2]), static_cast<uint32_t>(std::atoi(Argv[3])));
	}
	if (Mode == "server_probe" && Argc >= 7)
	{
		return ModeServerProbe(ParsePort(Argv[2]), ParsePort(Argv[3]), ParsePort(Argv[4]), Argv[5], Argv[6]);
	}
	std::fprintf(stderr, "bad mode/args\n");
	return 2;
}
