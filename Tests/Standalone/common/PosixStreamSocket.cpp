// PosixStreamSocket.cpp
// Test-only POSIX implementation of IStreamSocket. See header.

#include "PosixStreamSocket.h"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace StylyNetSync
{
namespace Net
{

PosixStreamSocket::~PosixStreamSocket()
{
	Close();
}

bool PosixStreamSocket::BeginConnect(const std::string& Host, uint16_t Port, std::string& ErrorText)
{
	Close();
	Status = ConnectStatus::InProgress;

	struct addrinfo Hints;
	std::memset(&Hints, 0, sizeof(Hints));
	Hints.ai_family = AF_INET;
	Hints.ai_socktype = SOCK_STREAM;
	struct addrinfo* Result = nullptr;
	const std::string PortText = std::to_string(Port);
	const int Rc = getaddrinfo(Host.c_str(), PortText.c_str(), &Hints, &Result);
	if (Rc != 0 || Result == nullptr)
	{
		ErrorText = std::string("getaddrinfo failed: ") + gai_strerror(Rc);
		return false;
	}

	Fd = socket(Result->ai_family, Result->ai_socktype, Result->ai_protocol);
	if (Fd < 0)
	{
		ErrorText = std::string("socket failed: ") + std::strerror(errno);
		freeaddrinfo(Result);
		return false;
	}
	const int Flags = fcntl(Fd, F_GETFL, 0);
	fcntl(Fd, F_SETFL, Flags | O_NONBLOCK);
	const int One = 1;
	setsockopt(Fd, IPPROTO_TCP, TCP_NODELAY, &One, sizeof(One));

	const int ConnectRc = connect(Fd, Result->ai_addr, static_cast<socklen_t>(Result->ai_addrlen));
	const int ConnectErrno = errno;
	freeaddrinfo(Result);
	if (ConnectRc == 0)
	{
		Status = ConnectStatus::Connected;
		return true;
	}
	if (ConnectErrno == EINPROGRESS)
	{
		return true;
	}
	ErrorText = std::string("connect failed: ") + std::strerror(ConnectErrno);
	Close();
	return false;
}

ConnectStatus PosixStreamSocket::PollConnect(std::string& ErrorText)
{
	if (Status != ConnectStatus::InProgress)
	{
		return Status;
	}
	if (Fd < 0)
	{
		ErrorText = "not connecting";
		Status = ConnectStatus::Failed;
		return Status;
	}
	// Writability indicates completion (success or failure); SO_ERROR tells which.
	fd_set WriteSet;
	FD_ZERO(&WriteSet);
	FD_SET(Fd, &WriteSet);
	struct timeval Timeout;
	Timeout.tv_sec = 0;
	Timeout.tv_usec = 0;
	const int Ready = select(Fd + 1, nullptr, &WriteSet, nullptr, &Timeout);
	if (Ready <= 0)
	{
		return Status;
	}
	int SoError = 0;
	socklen_t Len = sizeof(SoError);
	getsockopt(Fd, SOL_SOCKET, SO_ERROR, &SoError, &Len);
	if (SoError != 0)
	{
		ErrorText = std::string("connect failed: ") + std::strerror(SoError);
		Status = ConnectStatus::Failed;
	}
	else
	{
		Status = ConnectStatus::Connected;
	}
	return Status;
}

IoResult PosixStreamSocket::Send(const uint8_t* Data, size_t Size)
{
	IoResult Result;
	if (Fd < 0)
	{
		Result.Status = IoStatus::Failed;
		return Result;
	}
	const ssize_t Written = send(Fd, Data, Size, MSG_NOSIGNAL);
	if (Written >= 0)
	{
		Result.Status = (Written == 0) ? IoStatus::WouldBlock : IoStatus::Ok;
		Result.Bytes = static_cast<size_t>(Written);
		return Result;
	}
	Result.Status = (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? IoStatus::WouldBlock : IoStatus::Failed;
	return Result;
}

IoResult PosixStreamSocket::Recv(uint8_t* Buffer, size_t Capacity)
{
	IoResult Result;
	if (Fd < 0)
	{
		Result.Status = IoStatus::Failed;
		return Result;
	}
	const ssize_t Count = recv(Fd, Buffer, Capacity, 0);
	if (Count > 0)
	{
		Result.Status = IoStatus::Ok;
		Result.Bytes = static_cast<size_t>(Count);
		return Result;
	}
	if (Count == 0)
	{
		Result.Status = IoStatus::Closed;
		return Result;
	}
	Result.Status = (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? IoStatus::WouldBlock : IoStatus::Failed;
	return Result;
}

void PosixStreamSocket::Close()
{
	if (Fd >= 0)
	{
		close(Fd);
		Fd = -1;
	}
}

StreamSocketFactory MakePosixStreamSocketFactory()
{
	return []() -> std::unique_ptr<IStreamSocket> { return std::unique_ptr<IStreamSocket>(new PosixStreamSocket()); };
}

} // namespace Net
} // namespace StylyNetSync
