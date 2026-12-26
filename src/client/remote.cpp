#include "client/remote.h"

#include "common/crypto.h"
#include "common/scram.h"
#include "net/protocol.h"
#include "net/secure_channel.h"

#include <iterator>

namespace mapsql
{
namespace
{

Status Unexpected()
{
    return Status(ErrorCode::kIoError, "the server sent an unexpected message");
}

// Sends a request and reads the reply, which must be `expected` (or an error).
Result<MessageReader> Ask(SecureStream &stream, MessageType request, const MessageWriter &payload,
                          MessageType expected)
{
    MAPSQL_RETURN_IF_ERROR(stream.Write(request, payload));
    MAPSQL_ASSIGN_OR_RETURN(Message reply, stream.Read());
    if (reply.type == MessageType::kError)
    {
        return ReadError(reply.reader);
    }
    if (reply.type != expected)
    {
        return Unexpected();
    }
    return std::move(reply.reader);
}

class RemoteConnection final : public Connection
{
public:
    explicit RemoteConnection(SecureStream stream) : stream_(std::move(stream)) {}

    ~RemoteConnection() override { static_cast<void>(stream_.Write(MessageType::kGoodbye)); }

    Result<std::vector<std::string>> Prepare(std::string_view sql) override
    {
        MessageWriter request;
        request.Bytes(sql);
        MAPSQL_ASSIGN_OR_RETURN(MessageReader reply,
                                Request(MessageType::kPrepare, request, MessageType::kParameters));
        MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t count, reply.U32());
        std::vector<std::string> names;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(std::string name, reply.Bytes());
            names.push_back(std::move(name));
        }
        return names;
    }

    Result<std::vector<StatementResult>> Execute(std::string_view sql,
                                                 std::span<const Value> parameters) override
    {
        MessageWriter request;
        request.Bytes(sql);
        request.U32(static_cast<std::uint32_t>(parameters.size()));
        for (const Value &value : parameters)
        {
            request.Write(value);
        }
        MAPSQL_ASSIGN_OR_RETURN(MessageReader reply,
                                Request(MessageType::kExecute, request, MessageType::kResults));
        MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t count, reply.U32());
        std::vector<StatementResult> results;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(StatementResult result, reply.ReadResult());
            results.push_back(std::move(result));
        }
        MAPSQL_RETURN_IF_ERROR(ReadStatus(reply));
        return results;
    }

    // A statement per row for now (the protocol has no batch message yet), kept all or nothing
    // with a savepoint, or a transaction when none is open.
    Result<StatementResult> ExecuteBatch(std::string_view sql,
                                         std::span<const std::vector<Value>> rows) override
    {
        const bool own = !in_transaction_;
        MAPSQL_RETURN_IF_ERROR(Execute(own ? "BEGIN" : "SAVEPOINT mapsql_batch", {}).GetStatus());
        StatementResult total;
        const Status ran = [&]() -> Status
        {
            for (const std::vector<Value> &row : rows)
            {
                MAPSQL_ASSIGN_OR_RETURN(std::vector<StatementResult> results, Execute(sql, row));
                for (StatementResult &result : results)
                {
                    if (total.columns.empty())
                    {
                        total.columns = std::move(result.columns);
                        total.types = std::move(result.types);
                    }
                    std::move(result.rows.begin(), result.rows.end(),
                              std::back_inserter(total.rows));
                    if (result.changed)
                    {
                        total.changed = total.changed.value_or(0) + *result.changed;
                        total.text = result.text.substr(0, result.text.find(' '));
                    }
                }
            }
            return Status::Ok();
        }();
        if (!ran.IsOk())
        {
            static_cast<void>(Execute(own ? "ROLLBACK" : "ROLLBACK TO mapsql_batch", {}));
            if (!own)
            {
                static_cast<void>(Execute("RELEASE mapsql_batch", {}));
            }
            return ran;
        }
        MAPSQL_RETURN_IF_ERROR(Execute(own ? "COMMIT" : "RELEASE mapsql_batch", {}).GetStatus());
        if (total.changed)
        {
            total.text += " " + std::to_string(*total.changed);
        }
        return total;
    }

    Result<std::optional<std::uint64_t>> RunScript(std::string_view sql) override
    {
        MessageWriter request;
        request.Bytes(sql);
        MAPSQL_ASSIGN_OR_RETURN(MessageReader reply,
                                Request(MessageType::kScript, request, MessageType::kChanged));
        MAPSQL_ASSIGN_OR_RETURN(const std::uint8_t has, reply.U8());
        MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t count, reply.U64());
        MAPSQL_RETURN_IF_ERROR(ReadStatus(reply));
        return has != 0 ? std::optional<std::uint64_t>(count) : std::nullopt;
    }

    bool InTransaction() const override { return in_transaction_; }

private:
    // Ask(), noting the transaction status an error reply ends with.
    Result<MessageReader> Request(MessageType request, const MessageWriter &payload,
                                  MessageType expected)
    {
        MAPSQL_RETURN_IF_ERROR(stream_.Write(request, payload));
        MAPSQL_ASSIGN_OR_RETURN(Message reply, stream_.Read());
        if (reply.type == MessageType::kError)
        {
            Status error = ReadError(reply.reader);
            if (Status status = ReadStatus(reply.reader); !status.IsOk())
            {
                return status;
            }
            return error;
        }
        if (reply.type != expected)
        {
            return Unexpected();
        }
        return std::move(reply.reader);
    }

    // The byte that ends a reply after login: whether a transaction is in progress.
    Status ReadStatus(MessageReader &reply)
    {
        if (reply.AtEnd())
        {
            return Status::Ok(); // a server from before transaction statuses
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::uint8_t status, reply.U8());
        in_transaction_ = status != 0;
        return Status::Ok();
    }

    SecureStream stream_;
    bool in_transaction_ = false;
};

} // namespace

Result<std::unique_ptr<Connection>> OpenRemote(const std::string &user, const std::string &host,
                                               std::uint16_t port, std::string_view password,
                                               const std::optional<X25519Key> &server_key)
{
    MAPSQL_ASSIGN_OR_RETURN(SecureStream stream, SecureStream::Connect(host, port, server_key));
    const Sha256Digest &binding = stream.Channel().Binding();
    // SCRAM: hello with our nonce; the challenge with the salt and the server's nonce; our proof;
    // the server's signature, which shows it knows the password's keys too. Both sign the
    // handshake's hash as well, so the login only works on this connection.
    MAPSQL_ASSIGN_OR_RETURN(const std::string client_nonce, RandomString(24));
    MessageWriter hello;
    hello.Bytes(user);
    hello.Bytes(client_nonce);
    MAPSQL_ASSIGN_OR_RETURN(MessageReader challenge,
                            Ask(stream, MessageType::kHello, hello, MessageType::kChallenge));
    MAPSQL_ASSIGN_OR_RETURN(const std::string salt, challenge.Bytes());
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t iterations, challenge.U32());
    MAPSQL_ASSIGN_OR_RETURN(const std::string server_nonce, challenge.Bytes());
    if (iterations == 0 || iterations > 10'000'000)
    {
        return Status(ErrorCode::kIoError, "the server asked for " + std::to_string(iterations) +
                                               " password rounds, which isn't sensible");
    }
    const std::string auth = ScramAuthMessage(user, client_nonce, server_nonce, salt, iterations,
                                              std::string(binding.begin(), binding.end()));
    const ScramClientResult client = ScramClientProof(password, salt, iterations, auth);
    MessageWriter proof;
    proof.Bytes(client.proof);
    MAPSQL_ASSIGN_OR_RETURN(MessageReader welcome,
                            Ask(stream, MessageType::kProof, proof, MessageType::kWelcome));
    MAPSQL_ASSIGN_OR_RETURN(const std::string signature, welcome.Bytes());
    if (!ConstantTimeEqual(AsBytes(signature), AsBytes(client.server_signature)))
    {
        return Status(ErrorCode::kPermissionDenied,
                      "the server couldn't prove it knows the password: it may not be the server "
                      "it claims to be");
    }
    return std::unique_ptr<Connection>(std::make_unique<RemoteConnection>(std::move(stream)));
}

} // namespace mapsql
