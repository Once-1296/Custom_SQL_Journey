#pragma once

// TCP sockets, as little as the client and server need, over POSIX sockets or Winsock. Every
// failure is kIoError with what went wrong.

#include "common/status.h"

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mapsql
{

class Socket
{
public:
    Socket() noexcept = default;
    ~Socket();
    Socket(Socket &&other) noexcept;
    Socket &operator=(Socket &&other) noexcept;
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;

    // A socket listening on `address` ("0.0.0.0", "127.0.0.1", ...) and `port` (0 for any).
    static Result<Socket> Listen(const std::string &address, std::uint16_t port);
    static Result<Socket> Connect(const std::string &host, std::uint16_t port);
    // Two sockets connected to each other, for waking a thread that waits in Wait (the server's
    // sync thread does): a Unix socket pair, or on Windows a pair over the loopback address that
    // checks it got its own connection.
    static Result<std::pair<Socket, Socket>> Pair();

    bool IsOpen() const noexcept;
    // The port a listening socket got.
    Result<std::uint16_t> LocalPort() const;
    // A connection waiting on a listening socket; `peer` gets the other side's address. With a
    // non-blocking socket, kIoError "no connection is waiting" when there is none.
    Result<Socket> Accept(std::string *peer = nullptr);
    // Makes sends and receives return at once instead of waiting (the server's sockets).
    Status SetNonBlocking();

    // Sends every byte, waiting as needed (blocking sockets only).
    Status SendAll(std::span<const std::uint8_t> bytes);
    // Reads exactly `out.size()` bytes; kIoError if the other side closes first.
    Status ReceiveAll(std::span<std::uint8_t> out);
    // Sends what the connection takes now: the count, 0 if it takes nothing yet.
    Result<std::size_t> SendSome(std::span<const std::uint8_t> bytes);
    // Reads what has arrived, up to `out.size()` bytes: the count, at least 1 for a blocking
    // socket and 0 for a non-blocking one with nothing to read. kIoError "the connection was
    // closed" when the other side has closed it.
    Result<std::size_t> ReceiveSome(std::span<std::uint8_t> out);
    void Close() noexcept;

    // What Wait watches a socket for, and what it found.
    struct Waiting
    {
        Socket *socket = nullptr;
        bool read = true;   // something to read, a connection to accept, or the other side closed
        bool write = false; // room to send
        bool readable = false;
        bool writable = false;
    };
    // Waits up to `timeout` for any of `sockets` to be ready as asked.
    static Status Wait(std::span<Waiting> sockets, std::chrono::milliseconds timeout);

private:
#ifdef _WIN32
    using Handle = std::uintptr_t;
#else
    using Handle = int;
#endif
    explicit Socket(Handle handle) noexcept : handle_(handle), open_(true) {}

    Handle handle_ = 0;
    bool open_ = false;
};

} // namespace mapsql
