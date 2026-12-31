#include "server/server.h"

#include "net/socket.h"
#include "storage/page_store.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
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
    // The newest version of the database its waiting answer may tell of (a commit it made, or
    // one it read): the answer goes out once the log is synced that far.
    std::uint64_t answer_after = 0;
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
    std::shared_ptr<PageStore> store; // every connection's
    ServerShared shared;
    Socket listener;
    std::vector<Peer> peers;
    std::vector<std::uint8_t> buffer = std::vector<std::uint8_t>(kReadSize);

    // The sync thread: it syncs the log when asked, while this thread goes on handling
    // requests, then wakes it through `wake_sender`.
    std::thread syncer;
    std::mutex sync_mutex;
    std::condition_variable sync_wanted;
    bool sync_asked = false; // a sync is asked for or running
    bool stop_syncing = false;
    std::atomic<bool> synced{false};      // a sync ended since this thread last looked
    std::atomic<bool> sync_failed{false}; // the store has stopped
    Socket wake_sender;
    Socket wake_receiver;

    void SyncLoop()
    {
        std::unique_lock lock(sync_mutex);
        while (true)
        {
            sync_wanted.wait(lock, [&] { return sync_asked || stop_syncing; });
            if (stop_syncing)
            {
                return;
            }
            lock.unlock();
            const bool ok = store->SyncLog().IsOk();
            lock.lock();
            sync_asked = false;
            if (!ok)
            {
                sync_failed = true;
            }
            synced = true;
            const std::uint8_t byte = 1;
            static_cast<void>(wake_sender.SendSome(std::span(&byte, 1)));
        }
    }

    void StopSyncing()
    {
        if (!syncer.joinable())
        {
            return;
        }
        {
            const std::lock_guard lock(sync_mutex);
            stop_syncing = true;
        }
        sync_wanted.notify_one();
        syncer.join();
    }

    // Asks for a sync if commits wait for one and none is running. With one connection there
    // is nothing to run meanwhile, so it syncs here, sparing the threads' hand-offs.
    void AskForSync()
    {
        if (sync_failed || store->Durable() == store->Latest())
        {
            return;
        }
        if (peers.size() == 1)
        {
            const std::lock_guard lock(sync_mutex);
            if (!sync_asked)
            {
                sync_failed = !store->SyncLog().IsOk();
                synced = true;
                return;
            }
        }
        {
            const std::lock_guard lock(sync_mutex);
            if (sync_asked)
            {
                return;
            }
            sync_asked = true;
        }
        sync_wanted.notify_one();
    }

    // Lets `peer` handle what has arrived. An answer it makes waits for what it may tell of: the
    // newest commit now. (Not an answer already waiting: commits made since can't be in it.)
    void Process(Peer &peer, ServerClock::time_point now) const
    {
        const std::size_t waiting = peer.connection->Output().Size();
        peer.connection->Process(now);
        if (peer.connection->Output().Size() > waiting)
        {
            peer.answer_after = std::max(peer.answer_after, store->Latest());
        }
    }

    // Sends `peer`'s answer if the syncs have covered it, and lets it handle the request that
    // waited behind it, again while its answers can go at once (reads, when nothing waits for a
    // sync). False if the connection is lost: closed, or with an answer that may tell of a
    // commit a failed sync lost.
    bool Advance(Peer &peer, std::uint64_t durable, ServerClock::time_point now)
    {
        ServerConnection &connection = *peer.connection;
        for (int step = 0; step < 4; ++step)
        {
            if (connection.HasOutput())
            {
                if (peer.answer_after > durable)
                {
                    return !sync_failed;
                }
                if (!SendWaiting(peer))
                {
                    return false;
                }
                if (connection.HasOutput())
                {
                    return true; // the socket takes no more for now
                }
            }
            Process(peer, now);
            if (connection.Closed())
            {
                return false;
            }
            if (!connection.HasOutput())
            {
                return true;
            }
        }
        return true;
    }

    // Sends every answer the syncs have covered (see Advance).
    void SendCovered(std::vector<bool> &lost, ServerClock::time_point now)
    {
        synced = false;
        const std::uint64_t durable = store->Durable();
        for (std::size_t i = 0; i < peers.size(); ++i)
        {
            if (!lost[i] && !Advance(peers[i], durable, now))
            {
                lost[i] = true;
            }
        }
    }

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
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<Database> database,
                            options.path.empty()
                                ? Database::InMemory(options.database)
                                : Database::OpenPath(options.path, options.database));
    return Start(std::move(database), options);
}

Result<std::unique_ptr<Server>> Server::Start(std::unique_ptr<Database> database,
                                              const Options &options)
{
    std::unique_ptr<Server> server(new Server());
    server->state_ = std::make_unique<State>();
    State &state = *server->state_;
    state.database = std::move(database);
    state.shared.database = state.database.get();
    MAPSQL_ASSIGN_OR_RETURN(state.shared.key, ServerKeyOf(*state.database));
    MAPSQL_ASSIGN_OR_RETURN(state.shared.login_secret, state.database->Secret("login_secret", 32));
    MAPSQL_RETURN_IF_ERROR(state.database->Flush()); // the secrets, if they are new
    state.shared.limits = options.limits;
    state.shared.group_commit = options.group_commit;
    state.shared.features = options.features;
    state.database->SetGroupCommit(options.group_commit); // logins read through it
    state.store = state.database->GetPager().Store();
    MAPSQL_ASSIGN_OR_RETURN(state.listener, Socket::Listen(options.address, options.port));
    MAPSQL_RETURN_IF_ERROR(state.listener.SetNonBlocking());
    MAPSQL_ASSIGN_OR_RETURN(server->port_, state.listener.LocalPort());
    MAPSQL_ASSIGN_OR_RETURN(auto wake, Socket::Pair());
    state.wake_sender = std::move(wake.first);
    state.wake_receiver = std::move(wake.second);
    MAPSQL_RETURN_IF_ERROR(state.wake_sender.SetNonBlocking());
    MAPSQL_RETURN_IF_ERROR(state.wake_receiver.SetNonBlocking());
    state.syncer = std::thread([&state] { state.SyncLoop(); });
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
        state_->StopSyncing();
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
    std::vector<bool> lost;
    std::array<std::uint8_t, 64> drained{};
    while (!stopping_)
    {
        ServerClock::time_point now = ServerClock::now();
        const std::uint64_t durable = state.store->Durable();
        waits.clear();
        waits.push_back({&state.listener, true, false});
        waits.push_back({&state.wake_receiver, true, false});
        std::chrono::milliseconds timeout = kPollInterval;
        for (Peer &peer : state.peers)
        {
            const ServerConnection &connection = *peer.connection;
            waits.push_back({&peer.socket, connection.WantsInput(),
                             connection.HasOutput() && peer.answer_after <= durable});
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
        if (waits[1].readable)
        {
            while (state.wake_receiver.ReceiveSome(drained).ValueOr(0) > 0)
            {
            }
        }
        now = ServerClock::now();
        lost.assign(state.peers.size(), false);
        // Each connection handles what has arrived: one request, whose answer waits in its
        // output until the log is synced as far as it may tell of (with group commit). Between
        // requests a sync starts if commits wait for one and none is running, and the answers
        // the last one covered go out: so requests run while the log syncs.
        for (std::size_t i = 0; i < state.peers.size() && !stopping_; ++i)
        {
            Peer &peer = state.peers[i];
            ServerConnection &connection = *peer.connection;
            if (lost[i])
            {
                continue;
            }
            if (waits[i + 2].readable && connection.WantsInput())
            {
                const Result<std::size_t> received = peer.socket.ReceiveSome(state.buffer);
                if (!received.IsOk())
                {
                    lost[i] = true;
                    continue;
                }
                connection.Receive(std::span(state.buffer).first(*received));
            }
            state.Process(peer, now);
            lost[i] = connection.Closed();
            state.AskForSync();
            if (state.synced)
            {
                state.SendCovered(lost, now);
            }
        }
        if (!stopping_)
        {
            state.SendCovered(lost, now);
            state.AskForSync();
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
