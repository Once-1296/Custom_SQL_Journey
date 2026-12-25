// Fuzzes the server's side of a connection (server/server_connection.h) and the protocol's payload
// reader (net/protocol.h): whatever arrives, the server must answer, close or wait, never crash or
// read out of bounds. The first byte picks where the input goes:
//
//   0  raw bytes, from the very start (the handshake frame, version checks, size limits)
//   1  after a real handshake: the input is the decrypted stream before logging in
//   2  after a real handshake and login: the input is the stream of statements
//   3  a payload, read as values, results and errors
//
// For 1 and 2 the fuzzer is the client: it does the handshake (and the login) properly, then
// encrypts the input, so the fuzzing reaches past the encryption. Statement execution itself is
// Part 11's fuzzer; mode 2 skips inputs that could loop forever (WHILE, FOR, CALL, routines).

#include "catalog/database.h"
#include "common/scram.h"
#include "net/noise.h"
#include "net/protocol.h"
#include "net/secure_channel.h"
#include "server/server_connection.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace mapsql;

const ServerClock::time_point kNow{};

X25519KeyPair CountingKeyPair(std::uint8_t first)
{
    X25519Key key{};
    for (std::size_t i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<std::uint8_t>(first + i);
    }
    return X25519KeyPair::FromPrivate(key);
}

// A server's shared state over a new database in memory with the user fuzz (password pw).
struct Fixture
{
    std::unique_ptr<Database> database;
    ServerShared shared;

    Fixture()
    {
        DatabaseOptions options;
        options.password_iterations = 1;
        database = Database::InMemory(options).Value();
        static_cast<void>(database->CreateUser({"fuzz", MakeScramCredentials("pw", 1).Value()}));
        shared.database = database.get();
        shared.key = CountingKeyPair(0x40);
        shared.login_secret = std::string(32, 's');
    }
};

// Lets the connection handle what it has, sending (discarding) its answers, until it waits.
// Returns everything it sent.
std::vector<std::uint8_t> Settle(ServerConnection &connection)
{
    std::vector<std::uint8_t> sent;
    for (int round = 0; round < 1000 && !connection.Closed(); ++round)
    {
        connection.Process(kNow);
        ByteQueue &output = connection.Output();
        if (output.Empty())
        {
            break;
        }
        sent.insert(sent.end(), output.Data().begin(), output.Data().end());
        output.Consume(output.Size());
    }
    return sent;
}

// The client's half of a handshake with `connection`; nullopt if it fails (a fuzzer bug).
std::optional<SecureChannel> Handshake(ServerConnection &connection)
{
    NoiseHandshake handshake =
        NoiseHandshake::Client(HandshakePrologue(kProtocolVersion), CountingKeyPair(0x10));
    const std::vector<std::uint8_t> first = handshake.WriteFirst({});
    MessageWriter frame;
    frame.U32(kProtocolVersion);
    frame.Bytes(std::string_view(reinterpret_cast<const char *>(first.data()), first.size()));
    std::vector<std::uint8_t> bytes;
    AppendFrame(bytes, MessageType::kHandshake, frame);
    connection.Receive(bytes);
    ByteQueue reply;
    reply.Append(Settle(connection));
    Result<std::optional<Message>> message = TakeFrame(reply, kMaxFrameSize);
    if (!message.IsOk() || !*message || (*message)->type != MessageType::kHandshakeReply)
    {
        return std::nullopt;
    }
    const Result<std::string> second = (*message)->reader.Bytes();
    if (!second.IsOk() || !handshake.ReadSecond(AsBytes(*second)).IsOk())
    {
        return std::nullopt;
    }
    return SecureChannel(handshake.Finish());
}

// Sends one message over the channel and returns the server's decrypted answer, if any.
std::optional<Message> Ask(ServerConnection &connection, SecureChannel &channel, MessageType type,
                           const MessageWriter &payload)
{
    std::vector<std::uint8_t> records;
    if (!channel.Seal(type, payload, records).IsOk())
    {
        return std::nullopt;
    }
    connection.Receive(records);
    ByteQueue raw;
    raw.Append(Settle(connection));
    ByteQueue plain;
    if (!channel.Open(raw, plain).IsOk())
    {
        return std::nullopt;
    }
    Result<std::optional<Message>> message = TakeFrame(plain, kMaxFrameSize);
    return message.IsOk() ? std::move(*message) : std::nullopt;
}

// Logs in as fuzz over the channel; false if it fails (a fuzzer bug).
bool Login(ServerConnection &connection, SecureChannel &channel)
{
    MessageWriter hello;
    hello.Bytes("fuzz");
    hello.Bytes("client nonce");
    std::optional<Message> challenge = Ask(connection, channel, MessageType::kHello, hello);
    if (!challenge || challenge->type != MessageType::kChallenge)
    {
        return false;
    }
    const std::string salt = challenge->reader.Bytes().ValueOr("");
    const std::uint32_t iterations = challenge->reader.U32().ValueOr(1);
    const std::string server_nonce = challenge->reader.Bytes().ValueOr("");
    const Sha256Digest &binding = channel.Binding();
    const std::string auth =
        ScramAuthMessage("fuzz", "client nonce", server_nonce, salt, iterations,
                         std::string(binding.begin(), binding.end()));
    MessageWriter proof;
    proof.Bytes(ScramClientProof("pw", salt, iterations, auth).proof);
    std::optional<Message> welcome = Ask(connection, channel, MessageType::kProof, proof);
    return welcome && welcome->type == MessageType::kWelcome && connection.LoggedIn();
}

// Whether `input` might hold a statement that runs forever.
bool MightLoop(std::string_view input)
{
    std::string lower(input);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char *word : {"while", "for", "call", "function", "procedure"})
    {
        if (lower.find(word) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

// Feeds `input` to the connection, encrypted if there is a channel, in pieces of `step` bytes.
void Feed(ServerConnection &connection, SecureChannel *channel, std::span<const std::uint8_t> input,
          std::size_t step)
{
    for (std::size_t at = 0; at < input.size() && !connection.Closed(); at += step)
    {
        const std::span<const std::uint8_t> piece =
            input.subspan(at, std::min(step, input.size() - at));
        if (channel == nullptr)
        {
            connection.Receive(piece);
        }
        else
        {
            std::vector<std::uint8_t> records;
            if (!channel->SealRaw(piece, records).IsOk())
            {
                return;
            }
            connection.Receive(records);
        }
        Settle(connection);
    }
}

void ReadPayload(std::span<const std::uint8_t> input)
{
    {
        MessageReader values(std::vector<std::uint8_t>(input.begin(), input.end()));
        for (int i = 0; i < 1000 && values.ReadValue().IsOk(); ++i)
        {
        }
    }
    {
        MessageReader results(std::vector<std::uint8_t>(input.begin(), input.end()));
        for (int i = 0; i < 100 && results.ReadResult().IsOk(); ++i)
        {
        }
    }
    MessageReader error(std::vector<std::uint8_t>(input.begin(), input.end()));
    static_cast<void>(ReadError(error));
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    if (size < 2)
    {
        return 0;
    }
    const std::uint8_t mode = data[0] % 4;
    const std::size_t step = 1 + data[1] % 64 * 37; // from one byte at a time to all at once
    const std::span<const std::uint8_t> input(data + 2, size - 2);
    if (mode == 3)
    {
        ReadPayload(input);
        return 0;
    }
    if (mode == 2 &&
        MightLoop(std::string_view(reinterpret_cast<const char *>(input.data()), input.size())))
    {
        return 0;
    }
    Fixture fixture;
    ServerConnection connection(fixture.shared, "203.0.113.7", kNow);
    if (mode == 0)
    {
        Feed(connection, nullptr, input, step);
        return 0;
    }
    std::optional<SecureChannel> channel = Handshake(connection);
    if (!channel || (mode == 2 && !Login(connection, *channel)))
    {
        std::abort(); // the fuzzer's own handshake or login failed: a bug in MapSQL or here
    }
    Feed(connection, &*channel, input, step);
    return 0;
}
