#include "server/server_connection.h"

#include "client/connection.h"
#include "common/crypto.h"
#include "net/noise.h"

#include <algorithm>

namespace mapsql
{
namespace
{

constexpr std::size_t kServerNonceBytes = 24;
constexpr std::size_t kMaxThrottledAddresses = 4096;

Status WrongLogin()
{
    return Status(ErrorCode::kPermissionDenied, "the user name or password is wrong");
}

Status OtherVersion(std::uint32_t version)
{
    return Status(ErrorCode::kNotSupported,
                  "the client speaks protocol " + std::to_string(version) +
                      ", and this server speaks " + std::to_string(kProtocolVersion));
}

std::string ToText(std::span<const std::uint8_t> bytes)
{
    return std::string(bytes.begin(), bytes.end());
}

// A made-up credential for an unknown user, the same every time for the same name (the secret is
// kept in the file), so its challenge looks like a real user's.
std::string MadeUp(const std::string &secret, std::string_view purpose, const std::string &user)
{
    const std::string message = std::string(purpose) + '\x1f' + user;
    return ToText(HmacSha256(AsBytes(secret), AsBytes(message)));
}

} // namespace

std::chrono::milliseconds LoginThrottle::Failed(const std::string &address,
                                                ServerClock::time_point now,
                                                const ServerLimits &limits)
{
    if (records_.size() >= kMaxThrottledAddresses)
    {
        std::erase_if(records_, [&](const auto &entry)
                      { return now - entry.second.last > limits.forget_failures_after; });
    }
    Record &record = records_[address];
    if (record.failures > 0 && now - record.last > limits.forget_failures_after)
    {
        record.failures = 0;
    }
    record.failures = std::min<std::uint32_t>(record.failures + 1, 1000);
    record.last = now;
    if (record.failures <= limits.free_failures)
    {
        return std::chrono::milliseconds(0);
    }
    std::chrono::milliseconds delay = limits.failure_delay;
    for (std::uint32_t i = limits.free_failures + 1;
         i < record.failures && delay < limits.max_failure_delay; ++i)
    {
        delay *= 2;
    }
    return std::min(delay, limits.max_failure_delay);
}

ServerConnection::ServerConnection(ServerShared &shared, std::string address,
                                   ServerClock::time_point now, std::optional<Status> refusal)
    : shared_(shared), address_(std::move(address)), refusal_(std::move(refusal)),
      login_deadline_(now + shared.limits.login_timeout), now_(now)
{
}

ServerConnection::~ServerConnection() = default;

void ServerConnection::Receive(std::span<const std::uint8_t> bytes)
{
    raw_.Append(bytes);
}

bool ServerConnection::WantsInput() const noexcept
{
    switch (stage_)
    {
    case Stage::kFailing:
    case Stage::kClosing:
    case Stage::kClosed:
        return false;
    default:
        return output_.Empty();
    }
}

std::optional<ServerClock::time_point> ServerConnection::Deadline() const noexcept
{
    switch (stage_)
    {
    case Stage::kClosing:
        return close_deadline_;
    case Stage::kFailing:
        return answer_at_;
    case Stage::kReady:
    case Stage::kClosed:
        return std::nullopt;
    default:
        return login_deadline_;
    }
}

void ServerConnection::Process(ServerClock::time_point now)
{
    now_ = now;
    while (true)
    {
        switch (stage_)
        {
        case Stage::kClosed:
            return;
        case Stage::kClosing:
            if (output_.Empty() || now >= close_deadline_)
            {
                Close();
            }
            return;
        case Stage::kFailing:
            if (now >= answer_at_)
            {
                SendError(WrongLogin(), true);
            }
            return;
        default:
            break;
        }
        if (stage_ != Stage::kReady && now >= login_deadline_)
        {
            Close(); // too slow to log in
            return;
        }
        if (!output_.Empty())
        {
            return; // one answer at a time
        }
        if (stage_ == Stage::kHandshake)
        {
            Result<std::optional<Message>> frame = TakeFrame(raw_, kMaxLoginFrameSize);
            if (!frame.IsOk())
            {
                Close();
                return;
            }
            if (!*frame)
            {
                return;
            }
            HandleHandshake(std::move(**frame));
            continue;
        }
        if (!channel_->Open(raw_, plain_).IsOk())
        {
            Close();
            return;
        }
        Result<std::optional<Message>> message =
            TakeFrame(plain_, stage_ == Stage::kReady ? kMaxFrameSize : kMaxLoginFrameSize);
        if (!message.IsOk())
        {
            Close();
            return;
        }
        if (!*message)
        {
            return;
        }
        HandleMessage(std::move(**message));
    }
}

void ServerConnection::Send(MessageType type, const MessageWriter &payload)
{
    if (!channel_)
    {
        AppendFrame(output_.Back(), type, payload);
        return;
    }
    if (!channel_->Seal(type, payload, output_.Back()).IsOk())
    {
        Close();
    }
}

void ServerConnection::SendError(const Status &status, bool close)
{
    MessageWriter payload = ErrorPayload(status);
    if (session_ != nullptr)
    {
        payload.U8(session_->InTransaction() ? 1 : 0); // after login: the transaction status
    }
    Send(MessageType::kError, payload);
    if (close && stage_ != Stage::kClosed)
    {
        stage_ = Stage::kClosing;
        close_deadline_ = now_ + shared_.limits.login_timeout;
    }
}

void ServerConnection::HandleHandshake(Message message)
{
    if (refusal_)
    {
        SendError(*refusal_, true);
        return;
    }
    switch (message.type)
    {
    case MessageType::kHandshake:
        break;
    case MessageType::kHello:
    {
        // A client of protocol 1 starts in the clear with Hello and its version: tell it.
        const Result<std::uint32_t> version = message.reader.U32();
        if (version.IsOk())
        {
            SendError(OtherVersion(*version), true);
        }
        else
        {
            Close();
        }
        return;
    }
    default:
        Close();
        return;
    }
    const Result<std::uint32_t> version = message.reader.U32();
    const Result<std::string> first = message.reader.Bytes();
    if (!version.IsOk() || !first.IsOk())
    {
        Close();
        return;
    }
    if (*version != kProtocolVersion)
    {
        SendError(OtherVersion(*version), true);
        return;
    }
    const Result<X25519KeyPair> ephemeral = MakeX25519KeyPair();
    if (!ephemeral.IsOk())
    {
        Close();
        return;
    }
    NoiseHandshake handshake =
        NoiseHandshake::Server(HandshakePrologue(kProtocolVersion), shared_.key, *ephemeral);
    if (!handshake.ReadFirst(AsBytes(*first)).IsOk())
    {
        Close();
        return;
    }
    const Result<std::vector<std::uint8_t>> second = handshake.WriteSecond({});
    if (!second.IsOk())
    {
        Close();
        return;
    }
    MessageWriter reply;
    reply.Bytes(ToText(*second));
    Send(MessageType::kHandshakeReply, reply); // the last message in the clear
    channel_.emplace(handshake.Finish());
    stage_ = Stage::kHello;
}

void ServerConnection::HandleMessage(Message message)
{
    switch (message.type)
    {
    case MessageType::kHello:
        if (stage_ == Stage::kHello)
        {
            HandleHello(std::move(message));
            return;
        }
        break;
    case MessageType::kProof:
        if (stage_ == Stage::kProof)
        {
            HandleProof(std::move(message));
            return;
        }
        break;
    case MessageType::kPrepare:
    case MessageType::kExecute:
    case MessageType::kScript:
    case MessageType::kBatch:
        if (stage_ == Stage::kReady)
        {
            HandleStatement(std::move(message));
            return;
        }
        break;
    default:
        break; // kGoodbye, or something a client doesn't send
    }
    Close();
}

void ServerConnection::HandleHello(Message message)
{
    Result<std::string> user = message.reader.Bytes();
    Result<std::string> nonce = message.reader.Bytes();
    if (!user.IsOk() || !nonce.IsOk())
    {
        Close();
        return;
    }
    user_ = std::move(*user);
    client_nonce_ = std::move(*nonce);
    // The users as the latest commit has them.
    Database &database = *shared_.database;
    if (Status begun = database.Begin(); !begun.IsOk())
    {
        SendError(begun, true);
        return;
    }
    const UserSchema *found = database.FindUser(user_);
    real_user_ = found != nullptr && found->credentials.has_value();
    if (real_user_)
    {
        credentials_ = *found->credentials;
    }
    else
    {
        // A made-up challenge, so an unknown user looks just like a wrong password: the usual
        // iterations, and a salt that, like a real one, is the same every time, even after the
        // server restarts. Its keys let the proof be checked as a real one is, taking as long.
        credentials_ = {};
        credentials_.salt = MadeUp(shared_.login_secret, "salt", user_).substr(0, 16);
        credentials_.iterations = shared_.database->PasswordIterations();
        credentials_.stored_key = MadeUp(shared_.login_secret, "stored_key", user_);
        credentials_.server_key = MadeUp(shared_.login_secret, "server_key", user_);
    }
    static_cast<void>(database.Commit()); // only read: ends the snapshot
    Result<std::string> server_nonce = RandomString(kServerNonceBytes);
    if (!server_nonce.IsOk())
    {
        Close();
        return;
    }
    server_nonce_ = std::move(*server_nonce);
    MessageWriter challenge;
    challenge.Bytes(credentials_.salt);
    challenge.U32(credentials_.iterations);
    challenge.Bytes(server_nonce_);
    stage_ = Stage::kProof;
    Send(MessageType::kChallenge, challenge);
}

void ServerConnection::HandleProof(Message message)
{
    const Result<std::string> proof = message.reader.Bytes();
    if (!proof.IsOk())
    {
        Close();
        return;
    }
    const std::string auth =
        ScramAuthMessage(user_, client_nonce_, server_nonce_, credentials_.salt,
                         credentials_.iterations, ToText(channel_->Binding()));
    // Checked for made-up credentials too, so an unknown name takes as long as a wrong password.
    const bool verified = ScramVerifyProof(credentials_, auth, *proof);
    if (!verified || !real_user_)
    {
        const std::chrono::milliseconds delay =
            shared_.throttle.Failed(address_, now_, shared_.limits);
        if (delay.count() == 0)
        {
            SendError(WrongLogin(), true);
        }
        else
        {
            stage_ = Stage::kFailing;
            answer_at_ = now_ + delay;
        }
        return;
    }
    MessageWriter welcome;
    welcome.Bytes(ScramServerSignature(credentials_, auth));
    welcome.U32(shared_.features); // clients from before 2.2 don't read it
    // A connection of its own to the database: its own snapshots and transactions.
    Result<std::unique_ptr<Database>> connected = shared_.database->Connect();
    if (!connected.IsOk())
    {
        SendError(connected.GetStatus(), true);
        return;
    }
    database_ = std::move(connected).Value();
    database_->SetGroupCommit(shared_.group_commit);
    database_->SetStatementTimeout(shared_.limits.statement_timeout);
    session_ = std::make_unique<Session>(*database_);
    session_->SetUser(user_);
    stage_ = Stage::kReady;
    Send(MessageType::kWelcome, welcome);
}

void ServerConnection::HandleStatement(Message message)
{
    // Outside a transaction, look at the latest commit: the user may have been dropped since.
    if (!session_->InTransaction())
    {
        Status begun = database_->Begin();
        if (begun.IsOk())
        {
            begun = database_->Commit();
        }
        if (!begun.IsOk())
        {
            SendError(begun, false);
            return;
        }
    }
    if (database_->FindUser(user_) == nullptr)
    {
        SendError(Status(ErrorCode::kPermissionDenied, "the user " + user_ + " no longer exists"),
                  true);
        return;
    }
    Result<std::string> sql = message.reader.Bytes();
    if (!sql.IsOk())
    {
        Close();
        return;
    }
    if (message.type == MessageType::kPrepare)
    {
        // Parsed into the connection's cache, which its first run then finds.
        const Result<std::shared_ptr<ParseCache::Entry>> entry =
            ParseCache::Statement(&parse_cache_, *sql);
        if (!entry.IsOk())
        {
            SendError(entry.GetStatus(), false);
            return;
        }
        const std::vector<std::string> &names = (*entry)->parameters.names;
        MessageWriter reply;
        reply.U32(static_cast<std::uint32_t>(names.size()));
        for (const std::string &name : names)
        {
            reply.Bytes(name);
        }
        Send(MessageType::kParameters, reply);
        return;
    }
    if (message.type == MessageType::kScript)
    {
        const Result<std::optional<std::uint64_t>> changed = RunScriptOn(*session_, *sql);
        if (!changed.IsOk())
        {
            SendError(changed.GetStatus(), false);
            return;
        }
        MessageWriter reply;
        reply.U8(*changed ? 1 : 0);
        reply.U64(changed->value_or(0));
        reply.U8(session_->InTransaction() ? 1 : 0);
        Send(MessageType::kChanged, reply);
        return;
    }
    if (message.type == MessageType::kBatch)
    {
        HandleBatch(*sql, message.reader);
        return;
    }
    const Result<std::uint32_t> count = message.reader.U32();
    if (!count.IsOk())
    {
        Close();
        return;
    }
    std::vector<Value> parameters;
    for (std::uint32_t i = 0; i < *count; ++i)
    {
        Result<Value> value = message.reader.ReadValue();
        if (!value.IsOk())
        {
            Close();
            return;
        }
        parameters.push_back(std::move(*value));
    }
    const Result<std::vector<StatementResult>> results =
        ExecuteOn(*session_, *sql, parameters, &parse_cache_);
    if (!results.IsOk())
    {
        SendError(results.GetStatus(), false);
        return;
    }
    MessageWriter reply;
    reply.U32(static_cast<std::uint32_t>(results->size()));
    for (const StatementResult &result : *results)
    {
        reply.Write(result);
    }
    reply.U8(session_->InTransaction() ? 1 : 0);
    Send(MessageType::kResults, reply);
}

// Batch: u32 rows, then each row's u32 count of values and the values. It runs as one statement
// (Session::ExecuteBatch), and the answer is Results with that statement's one result.
void ServerConnection::HandleBatch(const std::string &sql, MessageReader &reader)
{
    const Result<std::uint32_t> count = reader.U32();
    if (!count.IsOk())
    {
        Close();
        return;
    }
    // Counts come from the client: nothing is reserved for them, and the frame's own size
    // bounds what reading the values can allocate.
    std::vector<std::vector<Value>> rows;
    for (std::uint32_t i = 0; i < *count; ++i)
    {
        const Result<std::uint32_t> values = reader.U32();
        if (!values.IsOk())
        {
            Close();
            return;
        }
        std::vector<Value> &row = rows.emplace_back();
        for (std::uint32_t j = 0; j < *values; ++j)
        {
            Result<Value> value = reader.ReadValue();
            if (!value.IsOk())
            {
                Close();
                return;
            }
            row.push_back(std::move(*value));
        }
    }
    const Result<StatementResult> result = ExecuteBatchOn(*session_, sql, rows, &parse_cache_);
    if (!result.IsOk())
    {
        SendError(result.GetStatus(), false);
        return;
    }
    MessageWriter reply;
    reply.U32(1);
    reply.Write(*result);
    reply.U8(session_->InTransaction() ? 1 : 0);
    Send(MessageType::kResults, reply);
}

} // namespace mapsql
