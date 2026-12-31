#pragma once

// The server's side of one connection, without the socket: bytes that arrived go in through
// Receive, and the bytes to send wait in Output. Server (server/server.h) moves bytes between
// these and the sockets; tests and the fuzzer drive them directly.
//
// A connection goes through three stages:
//   handshake  in the clear: the Noise handshake (net/noise.h) makes the keys
//   login      encrypted: SCRAM (common/scram.h), signing the handshake's hash
//   ready      encrypted: statements, each answered before the next is read
//
// Anything out of order or malformed closes the connection. So do the limits that keep one
// client, or many, from taking the server down: a small message size before logging in, a time
// limit for logging in, and growing delays for repeated failed logins from one address.

#include "catalog/database.h"
#include "client/connection.h"
#include "common/scram.h"
#include "common/x25519.h"
#include "engine/session.h"
#include "net/byte_queue.h"
#include "net/protocol.h"
#include "net/secure_channel.h"

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace mapsql
{

using ServerClock = std::chrono::steady_clock;

// The server's limits (docs/reference/server.md); tests make them small.
struct ServerLimits
{
    std::size_t max_connections = 64;
    // Connections from one address that haven't logged in yet.
    std::size_t max_logging_in_per_address = 8;
    // From connecting to logged in; also how long a closing connection may take to read its
    // last message.
    std::chrono::milliseconds login_timeout{10'000};
    // An address's first failed logins are answered at once; after that each answer waits
    // failure_delay, then twice as long each time, up to max_failure_delay. An address's
    // failures are forgotten after forget_failures_after without one.
    std::uint32_t free_failures = 3;
    std::chrono::milliseconds failure_delay{1'000};
    std::chrono::milliseconds max_failure_delay{30'000};
    std::chrono::milliseconds forget_failures_after{15 * 60'000};
    // The longest a statement may run (0: as long as it takes). The server runs one request at a
    // time, so a statement that never ends would stall every client; one that runs longer fails
    // with kInterrupted instead (Database::CheckRunning).
    std::chrono::milliseconds statement_timeout{60'000};
};

// Failed logins by address, for the delays.
class LoginThrottle
{
public:
    // Records a failed login from `address`; how long to wait before answering it.
    std::chrono::milliseconds Failed(const std::string &address, ServerClock::time_point now,
                                     const ServerLimits &limits);
    std::size_t Addresses() const noexcept { return records_.size(); }

private:
    struct Record
    {
        std::uint32_t failures = 0;
        ServerClock::time_point last;
    };
    std::map<std::string, Record, std::less<>> records_;
};

// What every connection of a server shares.
struct ServerShared
{
    Database *database = nullptr;
    X25519KeyPair key;        // the server's long-term key, kept in the file
    std::string login_secret; // made-up challenges' salts derive from it; kept in the file
    ServerLimits limits;
    LoginThrottle throttle;
    // Group commit (Server::Options): each connection's commits wait for the server's sync, so
    // only a loop that makes that sync (Server::Serve) may turn it on.
    bool group_commit = false;
    // What Welcome announces (kFeature*).
    std::uint32_t features = kFeatureBatch;
};

class ServerConnection
{
public:
    // A connection from `address`. With a `refusal`, the connection only waits for the client's
    // first message and answers it with that error (too many connections, say).
    ServerConnection(ServerShared &shared, std::string address, ServerClock::time_point now,
                     std::optional<Status> refusal = std::nullopt);
    ~ServerConnection();
    ServerConnection(const ServerConnection &) = delete;
    ServerConnection &operator=(const ServerConnection &) = delete;

    // Takes bytes that arrived. Call Process afterwards.
    void Receive(std::span<const std::uint8_t> bytes);
    // Handles the messages that have arrived, one at a time: while an answer waits in Output,
    // the next waits too. Also acts on deadlines (a slow login, a delayed answer).
    void Process(ServerClock::time_point now);

    // The bytes to send; the server consumes what it sent.
    ByteQueue &Output() noexcept { return output_; }
    bool HasOutput() const noexcept { return !output_.Empty(); }
    // Whether to read from the connection: not while an answer waits, or a delayed one is due.
    bool WantsInput() const noexcept;
    // Close once Output is sent (or at once if it is empty).
    bool Closing() const noexcept { return stage_ == Stage::kClosing; }
    // Close now, without sending anything more.
    bool Closed() const noexcept { return stage_ == Stage::kClosed; }
    bool LoggedIn() const noexcept { return stage_ == Stage::kReady; }
    const std::string &Address() const noexcept { return address_; }
    // When Process must run next even if nothing arrives.
    std::optional<ServerClock::time_point> Deadline() const noexcept;

private:
    enum class Stage
    {
        kHandshake, // waiting for the client's half of the handshake
        kHello,     // encrypted from here on: waiting for the user's name
        kProof,     // waiting for the SCRAM proof
        kFailing,   // a failed login, answered at answer_at_
        kReady,     // logged in
        kClosing,   // sending what is left, then closing
        kClosed,
    };

    // Each returns once it has queued its answer (or decided to close).
    void HandleHandshake(Message message);
    void HandleMessage(Message message);
    void HandleHello(Message message);
    void HandleProof(Message message);
    void HandleStatement(Message message);
    void HandleBatch(const std::string &sql, MessageReader &reader);

    // Queues an encrypted message (or, before the handshake is done, one in the clear).
    void Send(MessageType type, const MessageWriter &payload);
    // Queues an error; with `close`, the connection closes once it is sent.
    void SendError(const Status &status, bool close);
    void Close() noexcept { stage_ = Stage::kClosed; }

    ServerShared &shared_;
    std::string address_;
    Stage stage_ = Stage::kHandshake;
    std::optional<Status> refusal_;
    ServerClock::time_point login_deadline_;
    ServerClock::time_point answer_at_;      // kFailing
    ServerClock::time_point close_deadline_; // kClosing
    ServerClock::time_point now_;            // as of the last Process
    ByteQueue raw_;                          // as it arrived
    ByteQueue plain_;                        // decrypted, not yet handled
    ByteQueue output_;                       // to send
    std::optional<SecureChannel> channel_;
    // Logging in.
    std::string user_;
    std::string client_nonce_;
    std::string server_nonce_;
    ScramCredentials credentials_;
    bool real_user_ = false; // false: made-up credentials, so unknown names look like wrong ones
    std::unique_ptr<Database> database_; // this connection's, once logged in
    std::unique_ptr<Session> session_;
    ParseCache parse_cache_;
};

} // namespace mapsql
