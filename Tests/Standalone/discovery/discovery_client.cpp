// discovery_client.cpp
// Drives StylyNetSync::Core::ServerDiscovery with real POSIX sockets (single thread, Poll loop)
// and prints machine-readable result lines for run_discovery_tests.py.
//
// Usage: discovery_client [--mode udp|scan] [--port N] [--no-localhost] [--cached IP]
//                         [--cache-file PATH] [--deadline SECONDS] [--no-virtual-filter]
// Output lines: LOG ..., CACHE_SAVE ip, CACHE_CLEAR, FOUND ip control transform pub rest name,
//               FAILED, STOPPED, LEAK_CHECK ok|fail (sockets/fds after the run).

#include "NetSyncDiscovery.h"
#include "PosixDatagramSocket.h"
#include "PosixStreamSocket.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

using namespace StylyNetSync;

namespace
{
double NowSeconds()
{
	using Clock = std::chrono::steady_clock;
	return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}
} // namespace

int main(int Argc, char** Argv)
{
	Core::DiscoveryConfig Config;
	Config.EnableDebugLogs = true;
	std::string CachedArg;
	std::string CacheFile;
	double DeadlineSeconds = 10.0;
	bool FilterVirtual = true;

	for (int Index = 1; Index < Argc; ++Index)
	{
		const std::string Arg = Argv[Index];
		const bool HasValue = Index + 1 < Argc;
		if (Arg == "--mode" && HasValue)
		{
			Config.Mode = std::string(Argv[++Index]) == "scan" ? Core::DiscoveryMode::TcpSubnetScan
			                                                    : Core::DiscoveryMode::UdpBroadcast;
		}
		else if (Arg == "--port" && HasValue)
		{
			Config.ServerDiscoveryPort = static_cast<uint16_t>(std::atoi(Argv[++Index]));
		}
		else if (Arg == "--no-localhost")
		{
			Config.TryLocalhost = false;
		}
		else if (Arg == "--cached" && HasValue)
		{
			CachedArg = Argv[++Index];
		}
		else if (Arg == "--cache-file" && HasValue)
		{
			CacheFile = Argv[++Index];
		}
		else if (Arg == "--deadline" && HasValue)
		{
			DeadlineSeconds = std::atof(Argv[++Index]);
		}
		else if (Arg == "--no-virtual-filter")
		{
			FilterVirtual = false;
		}
		else
		{
			std::fprintf(stderr, "bad argument: %s\n", Arg.c_str());
			return 2;
		}
	}

	const int FdsBefore = Net::CountOpenFileDescriptors();
	int ExitCode = 1;
	size_t OpenAfterStop = 0;
	{
		Core::DiscoveryDependencies Deps;
		Deps.StreamFactory = Net::MakePosixStreamSocketFactory();
		Deps.DatagramFactory = Net::MakePosixDatagramSocketFactory();
		Deps.LocalAddresses = Net::MakePosixLocalAddressProvider(FilterVirtual);
		Deps.LoadCachedIp = [&]() {
			if (!CachedArg.empty())
			{
				return CachedArg;
			}
			std::string Line;
			if (!CacheFile.empty())
			{
				std::ifstream In(CacheFile);
				std::getline(In, Line);
			}
			return Line;
		};
		Deps.SaveCachedIp = [&](const std::string& Ip) {
			std::printf("CACHE_SAVE %s\n", Ip.c_str());
			if (!CacheFile.empty())
			{
				std::ofstream Out(CacheFile);
				Out << Ip << "\n";
			}
		};
		Deps.ClearCachedIp = []() { std::printf("CACHE_CLEAR\n"); };
		Deps.Log = [](int Level, const std::string& Message) { std::printf("LOG %d %s\n", Level, Message.c_str()); };
		Deps.OnServerDiscovered = [&](const Core::DiscoveredServer& Server) {
			std::printf("FOUND %s %d %d %d %d %s\n", Server.Ip.c_str(), Server.ControlPort, Server.TransformPort,
			            Server.PubPort, Server.RestApiPort, Server.ServerName.c_str());
		};

		Core::ServerDiscovery Discovery(std::move(Deps));
		Discovery.Config = Config;

		const double Begin = NowSeconds();
		Discovery.Start(Begin);
		while (Discovery.IsDiscovering() && NowSeconds() - Begin < DeadlineSeconds)
		{
			Discovery.Poll(NowSeconds());
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		if (Discovery.GetState() == Core::DiscoveryState::Found)
		{
			ExitCode = 0;
		}
		else if (Discovery.GetState() == Core::DiscoveryState::Failed)
		{
			std::printf("FAILED\n");
		}
		else
		{
			Discovery.Stop();
			std::printf("STOPPED\n");
		}
		Discovery.Stop();
		OpenAfterStop = Discovery.OpenSocketCount();
	}
	const int FdsAfter = Net::CountOpenFileDescriptors();
	const bool LeakFree = OpenAfterStop == 0 && FdsBefore == FdsAfter;
	std::printf("LEAK_CHECK %s sockets=%zu fds_before=%d fds_after=%d\n", LeakFree ? "ok" : "fail", OpenAfterStop,
	            FdsBefore, FdsAfter);
	return LeakFree ? ExitCode : 3;
}
