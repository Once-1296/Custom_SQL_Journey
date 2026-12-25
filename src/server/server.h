#pragma once

// The server behind mapsqld (and mapsql_server_start): it serves one database to clients that
// connect over an encrypted channel (net/noise.h), log in with SCRAM-SHA-256 (common/scram.h)
// and speak the wire protocol (net/protocol.h). See docs/reference/server.md.
//
// It runs on a thread of its own and handles one request at a time (concurrency arrives with
// Part 9's locking), each connection with a session of its own, so a client's variables and
// functions in progress stay its own. Its sockets never block: a client that stalls in the
// middle of a message holds up nobody but itself. Limits on connections and logins
// (ServerLimits, server/server_connection.h) keep any one client from taking it down.

#include "catalog/database.h"
#include "common/status.h"
#include "common/x25519.h"
#include "server/server_connection.h"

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
        ServerLimits limits;
    };

    // Opens the database (making the server's key the first time), starts listening and starts
    // serving.
    static Result<std::unique_ptr<Server>> Start(const Options &options);
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    std::uint16_t Port() const noexcept { return port_; }
    // The server's long-term public key, which clients can pin (mapsql://...?server_key=).
    const X25519Key &Key() const noexcept;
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

// The server's long-term key pair, kept in the database file (made the first time).
Result<X25519KeyPair> ServerKeyOf(Database &database);

} // namespace mapsql
