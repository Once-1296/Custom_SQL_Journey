#include "server/server.h"

#include "client/connection.h"
#include "common/crypto.h"
#include "common/scram.h"
#include "engine/session.h"
#include "net/protocol.h"
#include "net/socket.h"

#include <chrono>
#include <vector>

namespace mapsql
{

namespace
{

constexpr std::size_t kNonceBytes = 24;
constexpr auto kReadTimeout = std::chrono::seconds(30);
constexpr auto kPollInterval = std::chrono::milliseconds(100);

const Status kWrongLogin(ErrorCode::kPermissionDenied, "the user name or password is wrong");

// A client connection and where it is in logging in.
struct Client
{
    enum class Stage
    {
        kHello,
        kProof,
        kReady,
    };

    Socket socket;
    Stage stage = Stage::kHello;
    std::string user;
    std::string client_nonce;
    std::string server_nonce;
    ScramCredentials credentials;
    bool real_user = false; // false: credentials made up, so unknown names look like wrong ones
    std::unique_ptr<Session> session;
};

} // namespace

struct Server::State
{
    std::unique_ptr<Database> database;
    // Random for each start; the salts of made-up challenges derive from it (see kHello).
    std::string secret;
    Socket listener;
    std::vector<std::unique_ptr<Client>> clients;

    // Handles one message; false means the connection should close.
    bool Handle(Client &client, Message message)
    {
        const auto fail = [&](const Status &status)
        {
            static_cast<void>(SendError(client.socket, status));
            return client.stage == Client::Stage::kReady; // errors after login keep the line
        };
        switch (message.type)
        {
        case MessageType::kHello:
        {
            if (client.stage != Client::Stage::kHello)
            {
                return false;
            }
            const Result<std::uint32_t> version = message.reader.U32();
            Result<std::string> user = message.reader.Bytes();
            Result<std::string> nonce = message.reader.Bytes();
            if (!version.IsOk() || !user.IsOk() || !nonce.IsOk())
            {
                return false;
            }
            if (*version != kProtocolVersion)
            {
                static_cast<void>(SendError(
                    client.socket,
                    Status(ErrorCode::kNotSupported,
                           "the client speaks protocol " + std::to_string(*version) +
                               ", and this server speaks " + std::to_string(kProtocolVersion))));
                return false;
            }
            client.user = std::move(*user);
            client.client_nonce = std::move(*nonce);
            const UserSchema *found = database->FindUser(client.user);
            client.real_user = found != nullptr && found->credentials.has_value();
            if (client.real_user)
            {
                client.credentials = *found->credentials;
            }
            else
            {
                // A made-up challenge, so an unknown user looks just like a wrong password: the
                // usual iterations, and a salt that, like a real one, is the same every time.
                const Sha256Digest salt = HmacSha256(AsBytes(secret), AsBytes(client.user));
                client.credentials = {};
                client.credentials.salt.assign(reinterpret_cast<const char *>(salt.data()), 16);
                client.credentials.iterations = database->PasswordIterations();
            }
            Result<std::string> server_nonce = RandomString(kNonceBytes);
            if (!server_nonce.IsOk())
            {
                return false;
            }
            client.server_nonce = std::move(*server_nonce);
            MessageWriter challenge;
            challenge.Bytes(client.credentials.salt);
            challenge.U32(client.credentials.iterations);
            challenge.Bytes(client.server_nonce);
            client.stage = Client::Stage::kProof;
            return WriteMessage(client.socket, MessageType::kChallenge, challenge).IsOk();
        }
        case MessageType::kProof:
        {
            if (client.stage != Client::Stage::kProof)
            {
                return false;
            }
            const Result<std::string> proof = message.reader.Bytes();
            const std::string auth =
                ScramAuthMessage(client.user, client.client_nonce, client.server_nonce,
                                 client.credentials.salt, client.credentials.iterations);
            if (!proof.IsOk() || !client.real_user ||
                !ScramVerifyProof(client.credentials, auth, *proof))
            {
                static_cast<void>(SendError(client.socket, kWrongLogin));
                return false;
            }
            MessageWriter welcome;
            welcome.Bytes(ScramServerSignature(client.credentials, auth));
            client.session = std::make_unique<Session>(*database);
            client.stage = Client::Stage::kReady;
            return WriteMessage(client.socket, MessageType::kWelcome, welcome).IsOk();
        }
        case MessageType::kPrepare:
        case MessageType::kExecute:
        case MessageType::kScript:
            break;
        default:
            return false; // kGoodbye, or something a client doesn't send
        }
        if (client.stage != Client::Stage::kReady)
        {
            return false;
        }
        Result<std::string> sql = message.reader.Bytes();
        if (!sql.IsOk())
        {
            return false;
        }
        if (message.type == MessageType::kPrepare)
        {
            const Result<std::vector<std::string>> names = ParametersOf(*sql);
            if (!names.IsOk())
            {
                return fail(names.GetStatus());
            }
            MessageWriter reply;
            reply.U32(static_cast<std::uint32_t>(names->size()));
            for (const std::string &name : *names)
            {
                reply.Bytes(name);
            }
            return WriteMessage(client.socket, MessageType::kParameters, reply).IsOk();
        }
        if (message.type == MessageType::kScript)
        {
            const Result<std::optional<std::uint64_t>> changed = RunScriptOn(*client.session, *sql);
            if (!changed.IsOk())
            {
                return fail(changed.GetStatus());
            }
            MessageWriter reply;
            reply.U8(*changed ? 1 : 0);
            reply.U64(changed->value_or(0));
            return WriteMessage(client.socket, MessageType::kChanged, reply).IsOk();
        }
        const Result<std::uint32_t> count = message.reader.U32();
        if (!count.IsOk())
        {
            return false;
        }
        std::vector<Value> parameters;
        for (std::uint32_t i = 0; i < *count; ++i)
        {
            Result<Value> value = message.reader.ReadValue();
            if (!value.IsOk())
            {
                return false;
            }
            parameters.push_back(std::move(*value));
        }
        const Result<std::vector<StatementResult>> results =
            ExecuteOn(*client.session, *sql, parameters);
        if (!results.IsOk())
        {
            return fail(results.GetStatus());
        }
        MessageWriter reply;
        reply.U32(static_cast<std::uint32_t>(results->size()));
        for (const StatementResult &result : *results)
        {
            reply.Write(result);
        }
        return WriteMessage(client.socket, MessageType::kResults, reply).IsOk();
    }
};

Result<std::unique_ptr<Server>> Server::Start(const Options &options)
{
    std::unique_ptr<Server> server(new Server());
    server->state_ = std::make_unique<State>();
    MAPSQL_ASSIGN_OR_RETURN(server->state_->database,
                            options.path.empty()
                                ? Database::InMemory(options.database)
                                : Database::OpenPath(options.path, options.database));
    MAPSQL_ASSIGN_OR_RETURN(server->state_->secret, RandomString(32));
    MAPSQL_ASSIGN_OR_RETURN(server->state_->listener,
                            Socket::Listen(options.address, options.port));
    MAPSQL_ASSIGN_OR_RETURN(server->port_, server->state_->listener.LocalPort());
    server->thread_ = std::thread([raw = server.get()] { raw->Serve(); });
    return server;
}

Server::~Server()
{
    Stop();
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
        state_->clients.clear();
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
    std::vector<bool> ready;
    while (!stopping_)
    {
        std::vector<Socket *> sockets = {&state.listener};
        for (const std::unique_ptr<Client> &client : state.clients)
        {
            sockets.push_back(&client->socket);
        }
        if (!Socket::WaitReadable(sockets, kPollInterval, ready).IsOk())
        {
            std::this_thread::sleep_for(kPollInterval);
            continue;
        }
        std::vector<std::size_t> closed;
        for (std::size_t i = 1; i < sockets.size(); ++i)
        {
            if (!ready[i] || stopping_)
            {
                continue;
            }
            Client &client = *state.clients[i - 1];
            Result<Message> message = ReadMessage(client.socket);
            if (!message.IsOk() || !state.Handle(client, std::move(*message)))
            {
                closed.push_back(i - 1);
            }
        }
        for (auto it = closed.rbegin(); it != closed.rend(); ++it)
        {
            state.clients.erase(state.clients.begin() + static_cast<std::ptrdiff_t>(*it));
        }
        if (ready[0] && !stopping_)
        {
            Result<Socket> accepted = state.listener.Accept();
            if (accepted.IsOk())
            {
                auto client = std::make_unique<Client>();
                client->socket = std::move(*accepted);
                static_cast<void>(client->socket.SetReadTimeout(kReadTimeout));
                state.clients.push_back(std::move(client));
            }
        }
    }
}

} // namespace mapsql
