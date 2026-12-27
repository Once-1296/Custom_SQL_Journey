#include "server/server.h"

#include "net/socket.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace mapsql
{

namespace
{

constexpr auto kPollInterval = std::chrono::milliseconds(100);
constexpr std::size_t kReadSize = 64 * 1024;
constexpr int kAcceptsPerRound = 16;

// A connection: its socket and its protocol state.
struct Peer
{
    Socket socket;
    std::unique_ptr<ServerConnection> connection;
    bool refused = false; // only there to say why it is refused
};

// Sends what the socket takes now; false if the connection is lost.
bool SendWaiting(Peer &peer)
{
    ByteQueue &output = peer.connection->Output();
    while (!output.Empty())
    {
        const Result<std::size_t> sent = peer.socket.SendSome(output.Data());
        if (!sent.IsOk())
        {
            return false;
        }
        if (*sent == 0)
        {
            break;
        }
        output.Consume(*sent);
    }
    return true;
}

} // namespace

struct Server::State
{
    std::unique_ptr<Database> database;
    ServerShared shared;
    Socket listener;
    std::vector<Peer> peers;
    std::vector<std::uint8_t> buffer = std::vector<std::uint8_t>(kReadSize);

    // Takes waiting connections, refusing those over the limits with a message that says why.
    void AcceptWaiting(ServerClock::time_point now)
    {
        const ServerLimits &limits = shared.limits;
        for (int round = 0; round < kAcceptsPerRound; ++round)
        {
            std::string address;
            Result<Socket> accepted = listener.Accept(&address);
            if (!accepted.IsOk())
            {
                return;
            }
            if (!accepted->SetNonBlocking().IsOk())
            {
                continue;
            }
            std::size_t serving = 0;
            std::size_t refusing = 0;
            std::size_t logging_in = 0;
            for (const Peer &peer : peers)
            {
                if (peer.refused)
                {
                    ++refusing;
                    continue;
                }
                ++serving;
                if (!peer.connection->LoggedIn() && peer.connection->Address() == address)
                {
                    ++logging_in;
                }
            }
            std::optional<Status> refusal;
            if (serving >= limits.max_connections)
            {
                refusal = Status(ErrorCode::kResourceExhausted,
                                 "the server has as many connections as it takes (" +
                                     std::to_string(limits.max_connections) + "); try again later");
            }
            else if (logging_in >= limits.max_logging_in_per_address)
            {
                refusal = Status(ErrorCode::kResourceExhausted,
                                 "too many connections from " + address +
                                     " are logging in at once; try again later");
            }
            if (refusal && refusing >= limits.max_connections)
            {
                continue; // too many to even explain: just close it
            }
            const bool refused = refusal.has_value();
            peers.push_back(Peer{std::move(*accepted),
                                 std::make_unique<ServerConnection>(shared, std::move(address), now,
                                                                    std::move(refusal)),
                                 refused});
        }
    }
};

Result<X25519KeyPair> ServerKeyOf(Database &database)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string secret, database.Secret("server_key", 32));
    X25519Key private_key{};
    std::copy(secret.begin(), secret.end(), private_key.begin());
    return X25519KeyPair::FromPrivate(private_key);
}

Result<std::unique_ptr<Server>> Server::Start(const Options &options)
{
    std::unique_ptr<Server> server(new Server());
    server->state_ = std::make_unique<State>();
    State &state = *server->state_;
    MAPSQL_ASSIGN_OR_RETURN(
        state.database, options.path.empty() ? Database::InMemory(options.database)
                                             : Database::OpenPath(options.path, options.database));
    state.shared.database = state.database.get();
    MAPSQL_ASSIGN_OR_RETURN(state.shared.key, ServerKeyOf(*state.database));
    MAPSQL_ASSIGN_OR_RETURN(state.shared.login_secret, state.database->Secret("login_secret", 32));
    MAPSQL_RETURN_IF_ERROR(state.database->Flush()); // the secrets, if they are new
    state.shared.limits = options.limits;
    state.shared.group_commit = options.group_commit;
    state.shared.features = options.features;
    state.database->SetGroupCommit(options.group_commit); // logins read through it
    MAPSQL_ASSIGN_OR_RETURN(state.listener, Socket::Listen(options.address, options.port));
    MAPSQL_RETURN_IF_ERROR(state.listener.SetNonBlocking());
    MAPSQL_ASSIGN_OR_RETURN(server->port_, state.listener.LocalPort());
    server->thread_ = std::thread([raw = server.get()] { raw->Serve(); });
    return server;
}

Server::~Server()
{
    Stop();
}

const X25519Key &Server::Key() const noexcept
{
    return state_->shared.key.public_key;
}

void Server::Stop()
{
    stopping_ = true;
    if (thread_.joinable())
    {
        thread_.join();
    }
    if (state_ != nullptr)
    {
        state_->peers.clear();
        state_->listener.Close();
        if (state_->database != nullptr)
        {
            // Closed, not only flushed: Windows won't let anyone else open a file still open.
            static_cast<void>(state_->database->Flush());
            state_->database.reset();
        }
    }
}

void Server::Serve()
{
    State &state = *state_;
    std::vector<Socket::Waiting> waits;
    while (!stopping_)
    {
        ServerClock::time_point now = ServerClock::now();
        waits.clear();
        waits.push_back({&state.listener, true, false});
        std::chrono::milliseconds timeout = kPollInterval;
        for (Peer &peer : state.peers)
        {
            const ServerConnection &connection = *peer.connection;
            waits.push_back({&peer.socket, connection.WantsInput(), connection.HasOutput()});
            if (const std::optional<ServerClock::time_point> deadline = connection.Deadline())
            {
                const auto until = std::chrono::ceil<std::chrono::milliseconds>(*deadline - now);
                timeout = std::clamp(until, std::chrono::milliseconds(0), timeout);
            }
        }
        if (!Socket::Wait(waits, timeout).IsOk())
        {
            std::this_thread::sleep_for(kPollInterval);
            continue;
        }
        now = ServerClock::now();
        std::vector<bool> lost(state.peers.size(), false);
        // Each connection handles what has arrived: one request, whose answer waits in its
        // output (with group commit, as may the request's commit).
        for (std::size_t i = 0; i < state.peers.size() && !stopping_; ++i)
        {
            Peer &peer = state.peers[i];
            ServerConnection &connection = *peer.connection;
            if (waits[i + 1].readable && connection.WantsInput())
            {
                const Result<std::size_t> received = peer.socket.ReceiveSome(state.buffer);
                if (!received.IsOk())
                {
                    lost[i] = true;
                    continue;
                }
                connection.Receive(std::span(state.buffer).first(*received));
            }
            connection.Process(now);
            lost[i] = connection.Closed();
        }
        // Then the answers go out, each time after one sync for the commits made before them.
        // In the first pass, a connection whose answer is sent handles the next request that
        // waited behind it, or finishes closing; the second sends those answers.
        for (int pass = 0; pass < 2 && !stopping_; ++pass)
        {
            const bool durable = state.database->SyncCommits().IsOk();
            for (std::size_t i = 0; i < state.peers.size(); ++i)
            {
                Peer &peer = state.peers[i];
                ServerConnection &connection = *peer.connection;
                if (lost[i])
                {
                    continue;
                }
                if (!durable && connection.HasOutput())
                {
                    lost[i] = true; // its answer may tell of a commit the failed sync lost
                    continue;
                }
                if (!SendWaiting(peer))
                {
                    lost[i] = true;
                    continue;
                }
                if (pass == 0)
                {
                    connection.Process(now);
                }
                lost[i] = connection.Closed();
            }
        }
        std::size_t kept = 0;
        for (std::size_t i = 0; i < state.peers.size(); ++i)
        {
            if (!lost[i])
            {
                state.peers[kept++] = std::move(state.peers[i]);
            }
        }
        state.peers.erase(state.peers.begin() + static_cast<std::ptrdiff_t>(kept),
                          state.peers.end());
        if (waits[0].readable && !stopping_)
        {
            state.AcceptWaiting(now);
        }
    }
}

} // namespace mapsql
