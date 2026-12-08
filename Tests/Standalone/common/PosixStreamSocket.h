// PosixStreamSocket.h
// Test-only POSIX implementation of StylyNetSync::Net::IStreamSocket (non-blocking
// TCP over BSD sockets). Not part of the plugin; reused by the standalone tests.

#pragma once

#include "NetSyncStreamSocket.h"

#include <memory>
#include <string>

namespace StylyNetSync
{
namespace Net
{

class PosixStreamSocket : public IStreamSocket
{
public:
	PosixStreamSocket() = default;
	~PosixStreamSocket() override;

	PosixStreamSocket(const PosixStreamSocket&) = delete;
	PosixStreamSocket& operator=(const PosixStreamSocket&) = delete;

	bool BeginConnect(const std::string& Host, uint16_t Port, std::string& ErrorText) override;
	ConnectStatus PollConnect(std::string& ErrorText) override;
	IoResult Send(const uint8_t* Data, size_t Size) override;
	IoResult Recv(uint8_t* Buffer, size_t Capacity) override;
	void Close() override;

private:
	int Fd = -1;
	ConnectStatus Status = ConnectStatus::InProgress;
};

StreamSocketFactory MakePosixStreamSocketFactory();

} // namespace Net
} // namespace StylyNetSync
