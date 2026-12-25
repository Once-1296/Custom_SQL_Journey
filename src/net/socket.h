#pragma once

// TCP sockets, as little as the client and server need, over POSIX sockets or Winsock. Every
// failure is kIoError with what went wrong.

#include "common/status.h"

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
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

    bool IsOpen() const noexcept;
    // The port a listening socket got.
    Result<std::uint16_t> LocalPort() const;
    Result<Socket> Accept();
    // Gives up on a read that waits longer than this (and fails it).
    Status SetReadTimeout(std::chrono::milliseconds timeout);

    Status SendAll(std::span<const std::uint8_t> bytes);
    // Reads exactly `out.size()` bytes; kIoError if the other side closes first.
    Status ReceiveAll(std::span<std::uint8_t> out);
    void Close() noexcept;

    // Waits up to `timeout` for any of `sockets` to have something to read (or a connection to
    // accept, or to have closed); sets `ready[i]` for each one that does.
    static Status WaitReadable(std::span<Socket *const> sockets, std::chrono::milliseconds timeout,
                               std::vector<bool> &ready);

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
