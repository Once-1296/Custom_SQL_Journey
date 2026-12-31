#include "net/socket.h"

#include <algorithm>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace mapsql
{
namespace
{

#ifdef _WIN32
using RawHandle = SOCKET;
using AddressSize = int;
constexpr RawHandle kInvalid = INVALID_SOCKET;

std::string LastError()
{
    return "error " + std::to_string(WSAGetLastError());
}

void CloseRaw(RawHandle handle)
{
    closesocket(handle);
}

bool WouldBlock()
{
    return WSAGetLastError() == WSAEWOULDBLOCK;
}

bool PeerClosed()
{
    const int error = WSAGetLastError();
    return error == WSAECONNRESET || error == WSAECONNABORTED;
}

// Winsock needs starting once per process.
Status StartNetwork()
{
    static std::once_flag once;
    static int result = 0;
    std::call_once(once,
                   []
                   {
                       WSADATA data;
                       result = WSAStartup(MAKEWORD(2, 2), &data);
                   });
    if (result != 0)
    {
        return Status(ErrorCode::kIoError,
                      "can't start Winsock (error " + std::to_string(result) + ")");
    }
    return Status::Ok();
}
#else
using RawHandle = int;
using AddressSize = socklen_t;
constexpr RawHandle kInvalid = -1;

std::string LastError()
{
    return std::strerror(errno);
}

void CloseRaw(RawHandle handle)
{
    ::close(handle);
}

bool WouldBlock()
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

bool PeerClosed()
{
    return errno == ECONNRESET || errno == EPIPE;
}

Status StartNetwork()
{
    return Status::Ok();
}
#endif

// Writing to a closed connection must fail the write, not raise SIGPIPE and end the process:
// Linux says so per send (MSG_NOSIGNAL), macOS per socket (SO_NOSIGPIPE).
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#elif !defined(_WIN32)
constexpr int kSendFlags = 0;
#endif

void Prepare(RawHandle raw)
{
    const int yes = 1;
    ::setsockopt(raw, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&yes), sizeof(yes));
#ifdef SO_NOSIGPIPE
    ::setsockopt(raw, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
}

// A failed send or receive. The other side closing the connection is the same however the
// system reports it: an end of file, or (macOS and Windows, when the request was already on its
// way) a reset.
Status Failed(const std::string &what)
{
    if (PeerClosed())
    {
        return Status(ErrorCode::kIoError, "the connection was closed");
    }
    return Status(ErrorCode::kIoError, what + ": " + LastError());
}

} // namespace

Socket::~Socket()
{
    Close();
}

Socket::Socket(Socket &&other) noexcept : handle_(other.handle_), open_(other.open_)
{
    other.open_ = false;
}

Socket &Socket::operator=(Socket &&other) noexcept
{
    if (this != &other)
    {
        Close();
        handle_ = other.handle_;
        open_ = other.open_;
        other.open_ = false;
    }
    return *this;
}

bool Socket::IsOpen() const noexcept
{
    return open_;
}

void Socket::Close() noexcept
{
    if (open_)
    {
        CloseRaw(static_cast<RawHandle>(handle_));
        open_ = false;
    }
}

Result<Socket> Socket::Listen(const std::string &address, std::uint16_t port)
{
    MAPSQL_RETURN_IF_ERROR(StartNetwork());
    sockaddr_in where{};
    where.sin_family = AF_INET;
    where.sin_port = htons(port);
    if (inet_pton(AF_INET, address.c_str(), &where.sin_addr) != 1)
    {
        return Status(ErrorCode::kInvalidArgument,
                      address + " isn't an IPv4 address such as 0.0.0.0 or 127.0.0.1");
    }
    const RawHandle raw = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (raw == kInvalid)
    {
        return Failed("can't make a socket");
    }
    Socket socket(static_cast<Handle>(raw));
    const int yes = 1;
#ifdef _WIN32
    // Windows' SO_REUSEADDR would let another program bind the same address and port and take
    // the connections meant for this one; SO_EXCLUSIVEADDRUSE keeps them all ours.
    ::setsockopt(raw, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&yes),
                 sizeof(yes));
#else
    // Rebinding the port while old connections are in TIME_WAIT (a restarted server); on POSIX
    // another program still can't bind a port this socket is listening on.
    ::setsockopt(raw, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
#endif
    if (::bind(raw, reinterpret_cast<const sockaddr *>(&where), sizeof(where)) != 0)
    {
        return Failed("can't listen on " + address + ":" + std::to_string(port));
    }
    if (::listen(raw, 64) != 0)
    {
        return Failed("can't listen on " + address + ":" + std::to_string(port));
    }
    return socket;
}

Result<Socket> Socket::Connect(const std::string &host, std::uint16_t port)
{
    MAPSQL_RETURN_IF_ERROR(StartNetwork());
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *found = nullptr;
    const std::string service = std::to_string(port);
    if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &found) != 0 || found == nullptr)
    {
        return Status(ErrorCode::kIoError, "can't find the host " + host);
    }
    Status last = Status(ErrorCode::kIoError, "can't connect to " + host + ":" + service);
    for (addrinfo *option = found; option != nullptr; option = option->ai_next)
    {
        const RawHandle raw = ::socket(option->ai_family, option->ai_socktype, option->ai_protocol);
        if (raw == kInvalid)
        {
            continue;
        }
        if (::connect(raw, option->ai_addr, static_cast<AddressSize>(option->ai_addrlen)) == 0)
        {
            ::freeaddrinfo(found);
            Prepare(raw);
            return Socket(static_cast<Handle>(raw));
        }
        last = Failed("can't connect to " + host + ":" + service);
        CloseRaw(raw);
    }
    ::freeaddrinfo(found);
    return last;
}

Result<std::pair<Socket, Socket>> Socket::Pair()
{
    MAPSQL_RETURN_IF_ERROR(StartNetwork());
#ifdef _WIN32
    // No socketpair: connect to a listener on a free loopback port, and make sure the
    // connection accepted is this one (another program on the machine could connect first).
    MAPSQL_ASSIGN_OR_RETURN(Socket listener, Listen("127.0.0.1", 0));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint16_t port, listener.LocalPort());
    MAPSQL_ASSIGN_OR_RETURN(Socket first, Connect("127.0.0.1", port));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint16_t first_port, first.LocalPort());
    sockaddr_in where{};
    AddressSize size = sizeof(where);
    const RawHandle raw = ::accept(static_cast<RawHandle>(listener.handle_),
                                   reinterpret_cast<sockaddr *>(&where), &size);
    if (raw == kInvalid)
    {
        return Failed("can't make a pair of sockets");
    }
    Socket second(static_cast<Handle>(raw));
    if (ntohs(where.sin_port) != first_port || where.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
    {
        return Status(ErrorCode::kIoError,
                      "can't make a pair of sockets: another connection came first");
    }
    return std::pair<Socket, Socket>(std::move(first), std::move(second));
#else
    int raw[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, raw) != 0)
    {
        return Failed("can't make a pair of sockets");
    }
    return std::pair<Socket, Socket>(Socket(raw[0]), Socket(raw[1]));
#endif
}

Result<std::uint16_t> Socket::LocalPort() const
{
    sockaddr_in where{};
    socklen_t size = sizeof(where);
    if (::getsockname(static_cast<RawHandle>(handle_), reinterpret_cast<sockaddr *>(&where),
                      &size) != 0)
    {
        return Failed("can't read the socket's port");
    }
    return static_cast<std::uint16_t>(ntohs(where.sin_port));
}

Result<Socket> Socket::Accept(std::string *peer)
{
    sockaddr_in where{};
    AddressSize size = sizeof(where);
    const RawHandle raw =
        ::accept(static_cast<RawHandle>(handle_), reinterpret_cast<sockaddr *>(&where), &size);
    if (raw == kInvalid)
    {
        if (WouldBlock())
        {
            return Status(ErrorCode::kIoError, "no connection is waiting");
        }
        return Failed("can't accept a connection");
    }
    Prepare(raw);
    if (peer != nullptr)
    {
        char text[INET_ADDRSTRLEN] = {};
        *peer = ::inet_ntop(AF_INET, &where.sin_addr, text, sizeof(text)) != nullptr
                    ? std::string(text)
                    : std::string("unknown");
    }
    return Socket(static_cast<Handle>(raw));
}

Status Socket::SetNonBlocking()
{
#ifdef _WIN32
    u_long yes = 1;
    if (::ioctlsocket(static_cast<RawHandle>(handle_), FIONBIO, &yes) != 0)
#else
    const int flags = ::fcntl(static_cast<RawHandle>(handle_), F_GETFL, 0);
    if (flags < 0 || ::fcntl(static_cast<RawHandle>(handle_), F_SETFL, flags | O_NONBLOCK) != 0)
#endif
    {
        return Failed("can't make the socket non-blocking");
    }
    return Status::Ok();
}

Status Socket::SendAll(std::span<const std::uint8_t> bytes)
{
    std::size_t sent = 0;
    while (sent < bytes.size())
    {
#ifdef _WIN32
        const int chunk = static_cast<int>(std::min<std::size_t>(bytes.size() - sent, 1 << 30));
        const int done = ::send(static_cast<RawHandle>(handle_),
                                reinterpret_cast<const char *>(bytes.data() + sent), chunk, 0);
#else
        const ssize_t done = ::send(static_cast<RawHandle>(handle_), bytes.data() + sent,
                                    bytes.size() - sent, kSendFlags);
#endif
        if (done <= 0)
        {
            return Failed("the connection was lost while sending");
        }
        sent += static_cast<std::size_t>(done);
    }
    return Status::Ok();
}

Status Socket::ReceiveAll(std::span<std::uint8_t> out)
{
    std::size_t received = 0;
    while (received < out.size())
    {
#ifdef _WIN32
        const int chunk = static_cast<int>(std::min<std::size_t>(out.size() - received, 1 << 30));
        const int done = ::recv(static_cast<RawHandle>(handle_),
                                reinterpret_cast<char *>(out.data() + received), chunk, 0);
#else
        const ssize_t done = ::recv(static_cast<RawHandle>(handle_), out.data() + received,
                                    out.size() - received, 0);
#endif
        if (done == 0)
        {
            return Status(ErrorCode::kIoError, "the connection was closed");
        }
        if (done < 0)
        {
            return Failed("the connection was lost while receiving");
        }
        received += static_cast<std::size_t>(done);
    }
    return Status::Ok();
}

Result<std::size_t> Socket::SendSome(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty())
    {
        return std::size_t{0};
    }
#ifdef _WIN32
    const int chunk = static_cast<int>(std::min<std::size_t>(bytes.size(), 1 << 30));
    const int done = ::send(static_cast<RawHandle>(handle_),
                            reinterpret_cast<const char *>(bytes.data()), chunk, 0);
#else
    const ssize_t done =
        ::send(static_cast<RawHandle>(handle_), bytes.data(), bytes.size(), kSendFlags);
#endif
    if (done < 0)
    {
        if (WouldBlock())
        {
            return std::size_t{0};
        }
        return Failed("the connection was lost while sending");
    }
    return static_cast<std::size_t>(done);
}

Result<std::size_t> Socket::ReceiveSome(std::span<std::uint8_t> out)
{
#ifdef _WIN32
    const int chunk = static_cast<int>(std::min<std::size_t>(out.size(), 1 << 30));
    const int done =
        ::recv(static_cast<RawHandle>(handle_), reinterpret_cast<char *>(out.data()), chunk, 0);
#else
    const ssize_t done = ::recv(static_cast<RawHandle>(handle_), out.data(), out.size(), 0);
#endif
    if (done == 0 && !out.empty())
    {
        return Status(ErrorCode::kIoError, "the connection was closed");
    }
    if (done < 0)
    {
        if (WouldBlock())
        {
            return std::size_t{0};
        }
        return Failed("the connection was lost while receiving");
    }
    return static_cast<std::size_t>(done);
}

Status Socket::Wait(std::span<Waiting> sockets, std::chrono::milliseconds timeout)
{
    std::vector<pollfd> waits(sockets.size());
    for (std::size_t i = 0; i < sockets.size(); ++i)
    {
        waits[i].fd = static_cast<RawHandle>(sockets[i].socket->handle_);
        waits[i].events =
            static_cast<short>((sockets[i].read ? POLLIN : 0) | (sockets[i].write ? POLLOUT : 0));
        sockets[i].readable = false;
        sockets[i].writable = false;
    }
#ifdef _WIN32
    const int result =
        WSAPoll(waits.data(), static_cast<ULONG>(waits.size()), static_cast<INT>(timeout.count()));
#else
    const int result =
        ::poll(waits.data(), static_cast<nfds_t>(waits.size()), static_cast<int>(timeout.count()));
#endif
    if (result < 0)
    {
#ifndef _WIN32
        if (errno == EINTR)
        {
            return Status::Ok();
        }
#endif
        return Failed("can't wait for connections");
    }
    for (std::size_t i = 0; i < sockets.size(); ++i)
    {
        // A closed or failed connection counts as readable, so the read finds out.
        const short events = waits[i].revents;
        sockets[i].readable = (events & (POLLIN | POLLHUP | POLLERR)) != 0;
        sockets[i].writable = (events & (POLLOUT | POLLERR)) != 0;
    }
    return Status::Ok();
}

} // namespace mapsql
