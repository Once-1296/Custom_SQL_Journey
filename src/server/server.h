#pragma once

// The server behind mapsqld (and mapsql_server_start): it serves one database to clients that
// connect over an encrypted channel (net/noise.h), log in with SCRAM-SHA-256 (common/scram.h)
// and speak the wire protocol (net/protocol.h). See docs/reference/server.md.
//
// It runs on a thread of its own and handles one request at a time, each connection with a
// session of its own, so a client's variables and functions in progress stay its own. Its
// sockets never block: a client that stalls in the middle of a message holds up nobody but
// itself. Limits on connections and logins (ServerLimits, server/server_connection.h) keep any
// one client from taking it down.
//
// Group commit: commits skip their syncs of the log, and a sync thread syncs it once for every
// commit made before that sync began, while this thread goes on handling other connections'
// requests (so executing and syncing overlap, as with a database whose backends run while a
// sync is in flight). Each answer waits until the log is synced as far as the newest commit
// when it was made, so no client ever sees a commit (its own or another's) before it is on the
// disk. If a sync fails, the connections with answers waiting are closed instead, since the
// answers may describe commits that are lost, and the database stops as it does after any
// failed sync.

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
        std::string path;                  // the database file; empty for a database in memory
        std::string address = "127.0.0.1"; // this machine only; "0.0.0.0" for every address
        std::uint16_t port = 5480;         // 0 picks a free one
        DatabaseOptions database;
        ServerLimits limits;
        // Commits share the sync thread's syncs (above); false syncs each commit by itself.
        bool group_commit = true;
        // What the server tells clients it does (kFeature*); tests turn them off to play a
        // server from before 2.2.
        std::uint32_t features = kFeatureBatch;
    };

    // Opens the database (making the server's key the first time), starts listening and starts
    // serving.
    static Result<std::unique_ptr<Server>> Start(const Options &options);
    // The same for a database already open (`options`' path and database options aside): tests
    // serve one over files of their own.
    static Result<std::unique_ptr<Server>> Start(std::unique_ptr<Database> database,
                                                 const Options &options);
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
