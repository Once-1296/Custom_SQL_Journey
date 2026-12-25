#pragma once

// The server behind mapsqld (and mapsql_server_start): it serves one database to clients that
// log in with SCRAM-SHA-256 (common/scram.h) and speak the wire protocol (net/protocol.h).
//
// It runs on a thread of its own and handles one request at a time (concurrency arrives with
// Part 9's locking), each connection with a session of its own, so a client's variables and
// functions in progress stay its own. A client that stalls in the middle of a message is dropped
// after 30 seconds. The traffic is not encrypted; see docs/reference/server.md.

#include "catalog/database.h"
#include "common/status.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace mapsql
{

class Server
{
public:
    struct Options
    {
        std::string path;                // the database file; empty for a database in memory
        std::string address = "0.0.0.0"; // every address, as the user chose; 127.0.0.1 for local
        std::uint16_t port = 5480;       // 0 picks a free one
        DatabaseOptions database;
    };

    // Opens the database, starts listening and starts serving.
    static Result<std::unique_ptr<Server>> Start(const Options &options);
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    std::uint16_t Port() const noexcept { return port_; }
    // Stops serving, closes every connection and the database. Idempotent.
    void Stop();

private:
    struct State;
    Server() = default;
    void Serve();

    std::unique_ptr<State> state_;
    std::uint16_t port_ = 0;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

} // namespace mapsql
