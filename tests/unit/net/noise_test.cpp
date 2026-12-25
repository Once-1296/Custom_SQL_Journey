#include "net/noise.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// Fixed keys, so the handshake's bytes can be compared with another implementation's.
X25519KeyPair CountingKeyPair(std::uint8_t first)
{
    X25519Key key{};
    for (std::size_t i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<std::uint8_t>(first + i);
    }
    return X25519KeyPair::FromPrivate(key);
}

std::vector<std::uint8_t> Bytes(std::string_view text)
{
    return {text.begin(), text.end()};
}

std::string Text(const std::vector<std::uint8_t> &bytes)
{
    return {bytes.begin(), bytes.end()};
}

const std::vector<std::uint8_t> kPrologue = {'M', 'A', 'P', 'S', 'Q', 'L', 2, 0, 0, 0};

// A client and a server that have finished a handshake.
struct Pair
{
    NoiseTransport client;
    NoiseTransport server;
};

Pair Handshake(const X25519KeyPair &server_key = CountingKeyPair(0x40))
{
    NoiseHandshake client = NoiseHandshake::Client(kPrologue, MakeX25519KeyPair().Value());
    NoiseHandshake server =
        NoiseHandshake::Server(kPrologue, server_key, MakeX25519KeyPair().Value());
    EXPECT_TRUE(server.ReadFirst(client.WriteFirst({})).IsOk());
    EXPECT_TRUE(client.ReadSecond(server.WriteSecond({}).Value()).IsOk());
    return {client.Finish(), server.Finish()};
}

// The expected bytes come from the noiseprotocol Python package (an independent implementation
// of the same spec), run with these keys, prologue and payloads.
TEST(NoiseTest, TheHandshakeMatchesAnotherImplementationByteForByte)
{
    NoiseHandshake client = NoiseHandshake::Client(kPrologue, CountingKeyPair(0x10));
    NoiseHandshake server =
        NoiseHandshake::Server(kPrologue, CountingKeyPair(0x40), CountingKeyPair(0x70));
    const std::vector<std::uint8_t> first = client.WriteFirst(Bytes("first"));
    EXPECT_EQ(ToHex(first),
              "d89e3bad79437dbed9f843418304f460ff05c7fe81fe4a9577a804cb9367ff666669727374");
    EXPECT_EQ(Text(server.ReadFirst(first).Value()), "first");
    const std::vector<std::uint8_t> second = server.WriteSecond(Bytes("second")).Value();
    EXPECT_EQ(ToHex(second),
              "23b7bb8c91ae008711fb12846780bcdf1e065f821bdfec49f57e7c7dcd4c482307264a43b5792304"
              "ce639421acd474fb70b5748c262ab8544f113b6442918af961d7cf1308df00ed50bbc70e864de23f"
              "1ee896b6f26f56e604dbac38bfa3f21ab358bb9097ba");
    EXPECT_EQ(Text(client.ReadSecond(second).Value()), "second");

    NoiseTransport client_side = client.Finish();
    NoiseTransport server_side = server.Finish();
    EXPECT_EQ(ToHex(client_side.handshake_hash),
              "07a97a109ed800d5a335b916e9d40937f60ccbd107e2c563fc08e0a34d079a50");
    EXPECT_EQ(server_side.handshake_hash, client_side.handshake_hash);
    EXPECT_EQ(client_side.server_key, CountingKeyPair(0x40).public_key);

    std::vector<std::uint8_t> hello;
    ASSERT_TRUE(client_side.send.Encrypt({}, Bytes("hello"), hello).IsOk());
    EXPECT_EQ(ToHex(hello), "3bb064120c3d7718962ecff85f7a6e5a7eff8ae43f");
    std::vector<std::uint8_t> again;
    ASSERT_TRUE(client_side.send.Encrypt({}, Bytes("hello"), again).IsOk());
    EXPECT_EQ(ToHex(again), "0e52a8e6035d0035694c81093bc22c7a7022e4017f"); // the next nonce
    std::vector<std::uint8_t> world;
    ASSERT_TRUE(server_side.send.Encrypt({}, Bytes("world"), world).IsOk());
    EXPECT_EQ(ToHex(world), "73467b9cd64563519a33c77e25d715b52127548a00");
}

TEST(NoiseTest, EachSideDecryptsWhatTheOtherSends)
{
    Pair pair = Handshake();
    for (const std::string text : {"SELECT 1", "", "a longer message to be sure"})
    {
        std::vector<std::uint8_t> sealed;
        ASSERT_TRUE(pair.client.send.Encrypt({}, Bytes(text), sealed).IsOk());
        std::vector<std::uint8_t> opened;
        ASSERT_TRUE(pair.server.receive.Decrypt({}, sealed, opened).IsOk());
        EXPECT_EQ(Text(opened), text);
        sealed.clear();
        opened.clear();
        ASSERT_TRUE(pair.server.send.Encrypt({}, Bytes(text), sealed).IsOk());
        ASSERT_TRUE(pair.client.receive.Decrypt({}, sealed, opened).IsOk());
        EXPECT_EQ(Text(opened), text);
    }
}

TEST(NoiseTest, AChangedOrReplayedMessageIsRefused)
{
    Pair pair = Handshake();
    std::vector<std::uint8_t> sealed;
    ASSERT_TRUE(pair.client.send.Encrypt({}, Bytes("DROP TABLE nothing"), sealed).IsOk());
    std::vector<std::uint8_t> changed = sealed;
    changed[3] ^= 0x20;
    std::vector<std::uint8_t> opened;
    EXPECT_EQ(pair.server.receive.Decrypt({}, changed, opened).Message(),
              "a message was changed on the way (it failed its integrity check)");
    ASSERT_TRUE(pair.server.receive.Decrypt({}, sealed, opened).IsOk());
    // The same message again: the receiver now expects the next nonce.
    EXPECT_FALSE(pair.server.receive.Decrypt({}, sealed, opened).IsOk());
}

TEST(NoiseTest, OneDirectionsKeyDoesntOpenTheOther)
{
    Pair pair = Handshake();
    std::vector<std::uint8_t> sealed;
    ASSERT_TRUE(pair.client.send.Encrypt({}, Bytes("hello"), sealed).IsOk());
    std::vector<std::uint8_t> opened;
    EXPECT_FALSE(pair.client.receive.Decrypt({}, sealed, opened).IsOk());
}

TEST(NoiseTest, EveryHandshakeHasItsOwnKeysAndHash)
{
    const Pair first = Handshake();
    const Pair second = Handshake();
    EXPECT_NE(first.client.handshake_hash, second.client.handshake_hash);
}

// Someone in the middle runs one handshake with the client and another with the server. Each
// works, but the hashes the two real sides end up with differ, which the login notices.
TEST(NoiseTest, AManInTheMiddleLeavesTheTwoSidesWithDifferentHashes)
{
    const X25519KeyPair server_key = CountingKeyPair(0x40);
    NoiseHandshake client = NoiseHandshake::Client(kPrologue, MakeX25519KeyPair().Value());
    NoiseHandshake fake_server =
        NoiseHandshake::Server(kPrologue, MakeX25519KeyPair().Value(), MakeX25519KeyPair().Value());
    NoiseHandshake fake_client = NoiseHandshake::Client(kPrologue, MakeX25519KeyPair().Value());
    NoiseHandshake server =
        NoiseHandshake::Server(kPrologue, server_key, MakeX25519KeyPair().Value());
    ASSERT_TRUE(fake_server.ReadFirst(client.WriteFirst({})).IsOk());
    ASSERT_TRUE(server.ReadFirst(fake_client.WriteFirst({})).IsOk());
    ASSERT_TRUE(fake_client.ReadSecond(server.WriteSecond({}).Value()).IsOk());
    ASSERT_TRUE(client.ReadSecond(fake_server.WriteSecond({}).Value()).IsOk());
    const NoiseTransport client_side = client.Finish();
    EXPECT_NE(client_side.handshake_hash, server.Finish().handshake_hash);
    EXPECT_NE(client_side.server_key, server_key.public_key); // a pinned key would catch it too
}

TEST(NoiseTest, AChangedSecondMessageFailsTheHandshake)
{
    NoiseHandshake client = NoiseHandshake::Client(kPrologue, MakeX25519KeyPair().Value());
    NoiseHandshake server =
        NoiseHandshake::Server(kPrologue, CountingKeyPair(0x40), MakeX25519KeyPair().Value());
    ASSERT_TRUE(server.ReadFirst(client.WriteFirst({})).IsOk());
    std::vector<std::uint8_t> second = server.WriteSecond({}).Value();
    second[40] ^= 1; // inside the encrypted server key
    EXPECT_EQ(client.ReadSecond(second).GetStatus().Message(),
              "the encrypted handshake failed: the server's key doesn't decrypt");
}

TEST(NoiseTest, ADifferentPrologueFailsTheHandshake)
{
    const std::vector<std::uint8_t> other = {'M', 'A', 'P', 'S', 'Q', 'L', 3, 0, 0, 0};
    NoiseHandshake client = NoiseHandshake::Client(other, MakeX25519KeyPair().Value());
    NoiseHandshake server =
        NoiseHandshake::Server(kPrologue, CountingKeyPair(0x40), MakeX25519KeyPair().Value());
    ASSERT_TRUE(server.ReadFirst(client.WriteFirst({})).IsOk());
    EXPECT_FALSE(client.ReadSecond(server.WriteSecond({}).Value()).IsOk());
}

TEST(NoiseTest, ShortMessagesAreRefused)
{
    NoiseHandshake server =
        NoiseHandshake::Server(kPrologue, CountingKeyPair(0x40), MakeX25519KeyPair().Value());
    EXPECT_EQ(server.ReadFirst(std::vector<std::uint8_t>(31)).GetStatus().Message(),
              "the encrypted handshake failed: the first message is too short");
    NoiseHandshake client = NoiseHandshake::Client(kPrologue, MakeX25519KeyPair().Value());
    static_cast<void>(client.WriteFirst({}));
    EXPECT_EQ(client.ReadSecond(std::vector<std::uint8_t>(95)).GetStatus().Message(),
              "the encrypted handshake failed: the second message is too short");
}

// A key of low order makes every Diffie-Hellman result zero, whatever the other key: a side that
// accepted it would encrypt with keys the sender knows.
TEST(NoiseTest, AKeyOfLowOrderIsRefused)
{
    NoiseHandshake server =
        NoiseHandshake::Server(kPrologue, CountingKeyPair(0x40), MakeX25519KeyPair().Value());
    std::vector<std::uint8_t> first(32, 0); // u = 0 has order 1
    ASSERT_TRUE(server.ReadFirst(first).IsOk());
    EXPECT_EQ(server.WriteSecond({}).GetStatus().Message(),
              "the encrypted handshake failed: the other side sent a key that can't be used");
}

} // namespace
} // namespace mapsql
