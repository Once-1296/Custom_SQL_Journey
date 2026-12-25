#include "net/secure_channel.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// The two ends of a finished handshake, as records see them.
struct Ends
{
    SecureChannel client;
    SecureChannel server;
};

Ends Connected()
{
    const std::vector<std::uint8_t> prologue = HandshakePrologue(kProtocolVersion);
    NoiseHandshake client = NoiseHandshake::Client(prologue, MakeX25519KeyPair().Value());
    NoiseHandshake server =
        NoiseHandshake::Server(prologue, MakeX25519KeyPair().Value(), MakeX25519KeyPair().Value());
    EXPECT_TRUE(server.ReadFirst(client.WriteFirst({})).IsOk());
    EXPECT_TRUE(client.ReadSecond(server.WriteSecond({}).Value()).IsOk());
    return {SecureChannel(client.Finish()), SecureChannel(server.Finish())};
}

MessageWriter SqlMessage(const std::string &sql)
{
    MessageWriter writer;
    writer.Bytes(sql);
    return writer;
}

// Seals a message on one end and opens it on the other, `step` bytes arriving at a time.
std::optional<Message> Cross(SecureChannel &from, SecureChannel &to, MessageType type,
                             const MessageWriter &payload, std::size_t step)
{
    std::vector<std::uint8_t> records;
    EXPECT_TRUE(from.Seal(type, payload, records).IsOk());
    ByteQueue raw;
    ByteQueue plain;
    for (std::size_t at = 0; at < records.size(); at += step)
    {
        raw.Append(std::span(records).subspan(at, std::min(step, records.size() - at)));
        EXPECT_TRUE(to.Open(raw, plain).IsOk());
    }
    EXPECT_TRUE(raw.Empty());
    return TakeFrame(plain, kMaxFrameSize).Value();
}

TEST(SecureChannelTest, AMessageCrossesWhicheverWayItArrives)
{
    Ends ends = Connected();
    for (const std::size_t step : {std::size_t{1}, std::size_t{7}, std::size_t{100000}})
    {
        std::optional<Message> message =
            Cross(ends.client, ends.server, MessageType::kScript, SqlMessage("SELECT 1"), step);
        ASSERT_TRUE(message.has_value()) << step;
        EXPECT_EQ(message->type, MessageType::kScript);
        EXPECT_EQ(message->reader.Bytes().Value(), "SELECT 1");
    }
}

TEST(SecureChannelTest, AMessageLargerThanARecordIsSplitAndJoined)
{
    Ends ends = Connected();
    const std::string big(200'000, 'x');
    std::vector<std::uint8_t> records;
    ASSERT_TRUE(ends.server.Seal(MessageType::kResults, SqlMessage(big), records).IsOk());
    // 200 009 bytes of frame in records of at most 65 519: four records, each with a length
    // and a tag.
    EXPECT_EQ(records.size(), 200'009u + 4 * (2 + kAeadTagSize));
    ByteQueue raw;
    ByteQueue plain;
    for (std::size_t at = 0; at < records.size(); at += 4096)
    {
        raw.Append(
            std::span(records).subspan(at, std::min<std::size_t>(4096, records.size() - at)));
        ASSERT_TRUE(ends.client.Open(raw, plain).IsOk());
    }
    std::optional<Message> message = TakeFrame(plain, kMaxFrameSize).Value();
    ASSERT_TRUE(message.has_value());
    EXPECT_EQ(message->reader.Bytes().Value(), big);
}

TEST(SecureChannelTest, TheBytesOnTheWireDontShowTheMessage)
{
    Ends ends = Connected();
    std::vector<std::uint8_t> records;
    ASSERT_TRUE(
        ends.client.Seal(MessageType::kScript, SqlMessage("SELECT secret FROM vault"), records)
            .IsOk());
    const std::string wire(records.begin(), records.end());
    EXPECT_EQ(wire.find("secret"), std::string::npos);
}

TEST(SecureChannelTest, AChangedRecordEndsTheConnection)
{
    Ends ends = Connected();
    std::vector<std::uint8_t> records;
    ASSERT_TRUE(ends.client.Seal(MessageType::kScript, SqlMessage("SELECT 1"), records).IsOk());
    records[10] ^= 0x04;
    ByteQueue raw;
    raw.Append(records);
    ByteQueue plain;
    EXPECT_EQ(ends.server.Open(raw, plain).Message(),
              "a message was changed on the way (it failed its integrity check)");
    EXPECT_TRUE(plain.Empty());
}

TEST(SecureChannelTest, ARecordTooShortToHaveATagIsRefused)
{
    Ends ends = Connected();
    ByteQueue raw;
    raw.Append(std::vector<std::uint8_t>{15, 0});
    ByteQueue plain;
    EXPECT_EQ(ends.server.Open(raw, plain).Message(), "a record too short to be encrypted arrived");
}

TEST(SecureChannelTest, ServerKeysReadAndWriteAsHex)
{
    X25519Key key{};
    key[0] = 0xab;
    key[31] = 0x01;
    const std::string text = ServerKeyText(key);
    EXPECT_EQ(text, "ab" + std::string(60, '0') + "01");
    EXPECT_EQ(ParseServerKey(text), key);
    EXPECT_EQ(ParseServerKey("AB" + std::string(60, '0') + "01"), key);
    EXPECT_EQ(ParseServerKey(text.substr(2)), std::nullopt);
    EXPECT_EQ(ParseServerKey("zz" + text.substr(2)), std::nullopt);
}

} // namespace
} // namespace mapsql
