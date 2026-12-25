#include "common/chacha20_poly1305.h"

#include "common/crypto.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

// Test vectors from RFC 8439: section 2.3.2 (a ChaCha20 block), 2.5.2 (Poly1305) and 2.8.2 (the
// AEAD).

namespace mapsql
{
namespace
{

std::vector<std::uint8_t> FromHex(std::string_view hex)
{
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
    {
        bytes.push_back(
            static_cast<std::uint8_t>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
    }
    return bytes;
}

template <std::size_t N>
std::array<std::uint8_t, N> ArrayFromHex(std::string_view hex)
{
    const std::vector<std::uint8_t> bytes = FromHex(hex);
    std::array<std::uint8_t, N> out{};
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

ChaChaKey CountingKey(std::uint8_t first)
{
    ChaChaKey key{};
    for (std::size_t i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<std::uint8_t>(first + i);
    }
    return key;
}

const std::string kSunscreen =
    "Ladies and Gentlemen of the class of '99: If I could offer you only "
    "one tip for the future, sunscreen would be it.";

TEST(ChaCha20Test, ABlockMatchesTheRfc)
{
    const auto block =
        ChaCha20Block(CountingKey(0), 1, ArrayFromHex<12>("000000090000004a00000000"));
    EXPECT_EQ(ToHex(block), "10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
                            "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e");
}

TEST(ChaCha20Test, XorTwiceGivesTheBytesBack)
{
    std::vector<std::uint8_t> bytes(kSunscreen.begin(), kSunscreen.end());
    const ChaChaNonce nonce{};
    ChaCha20Xor(CountingKey(7), 1, nonce, bytes);
    EXPECT_NE(std::string(bytes.begin(), bytes.end()), kSunscreen);
    ChaCha20Xor(CountingKey(7), 1, nonce, bytes);
    EXPECT_EQ(std::string(bytes.begin(), bytes.end()), kSunscreen);
}

TEST(Poly1305Test, MatchesTheRfc)
{
    const auto key =
        ArrayFromHex<32>("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b");
    EXPECT_EQ(ToHex(Poly1305::Of(key, AsBytes("Cryptographic Forum Research Group"))),
              "a8061dc1305136c6c22b8baf0c0127a9");
}

TEST(Poly1305Test, GivesTheSameTagForAnySplitOfTheMessage)
{
    const auto key =
        ArrayFromHex<32>("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b");
    const Poly1305Tag whole = Poly1305::Of(key, AsBytes(kSunscreen));
    for (std::size_t split = 0; split <= kSunscreen.size(); ++split)
    {
        Poly1305 mac(key);
        mac.Update(AsBytes(std::string_view(kSunscreen).substr(0, split)));
        mac.Update(AsBytes(std::string_view(kSunscreen).substr(split)));
        EXPECT_EQ(mac.Finish(), whole) << "split at " << split;
    }
}

TEST(AeadTest, SealingMatchesTheRfc)
{
    std::vector<std::uint8_t> sealed;
    AeadSeal(CountingKey(0x80), ArrayFromHex<12>("070000004041424344454647"),
             FromHex("50515253c0c1c2c3c4c5c6c7"), AsBytes(kSunscreen), sealed);
    EXPECT_EQ(ToHex(sealed),
              "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca96712"
              "82fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328091b58"
              "fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b6116"
              "1ae10b594f09e26a7e902ecbd0600691"); // the last 16 bytes are the tag
}

TEST(AeadTest, OpeningGivesThePlaintextBack)
{
    const ChaChaNonce nonce = ArrayFromHex<12>("070000004041424344454647");
    const std::vector<std::uint8_t> associated = FromHex("50515253c0c1c2c3c4c5c6c7");
    std::vector<std::uint8_t> sealed;
    AeadSeal(CountingKey(0x80), nonce, associated, AsBytes(kSunscreen), sealed);
    std::vector<std::uint8_t> opened;
    ASSERT_TRUE(AeadOpen(CountingKey(0x80), nonce, associated, sealed, opened));
    EXPECT_EQ(std::string(opened.begin(), opened.end()), kSunscreen);
}

TEST(AeadTest, AnEmptyMessageStillHasATag)
{
    std::vector<std::uint8_t> sealed;
    AeadSeal(CountingKey(1), ChaChaNonce{}, {}, {}, sealed);
    EXPECT_EQ(sealed.size(), kAeadTagSize);
    std::vector<std::uint8_t> opened;
    EXPECT_TRUE(AeadOpen(CountingKey(1), ChaChaNonce{}, {}, sealed, opened));
    EXPECT_TRUE(opened.empty());
}

// Every change is caught: to any byte of the ciphertext or tag, to the associated data, the key
// or the nonce. A failed open leaves the output alone.
TEST(AeadTest, AnyChangeIsRefused)
{
    const ChaChaNonce nonce = ArrayFromHex<12>("070000004041424344454647");
    const std::vector<std::uint8_t> associated = FromHex("50515253c0c1c2c3c4c5c6c7");
    std::vector<std::uint8_t> sealed;
    AeadSeal(CountingKey(0x80), nonce, associated, AsBytes(kSunscreen), sealed);
    std::vector<std::uint8_t> opened = {42};
    for (std::size_t i = 0; i < sealed.size(); ++i)
    {
        std::vector<std::uint8_t> changed = sealed;
        changed[i] ^= 0x01;
        EXPECT_FALSE(AeadOpen(CountingKey(0x80), nonce, associated, changed, opened)) << i;
    }
    std::vector<std::uint8_t> other_associated = associated;
    other_associated.back() ^= 0x80;
    EXPECT_FALSE(AeadOpen(CountingKey(0x80), nonce, other_associated, sealed, opened));
    EXPECT_FALSE(AeadOpen(CountingKey(0x81), nonce, associated, sealed, opened));
    ChaChaNonce other_nonce = nonce;
    other_nonce[11] ^= 1;
    EXPECT_FALSE(AeadOpen(CountingKey(0x80), other_nonce, associated, sealed, opened));
    EXPECT_FALSE(AeadOpen(CountingKey(0x80), nonce, associated,
                          std::span(sealed.data(), kAeadTagSize - 1), opened));
    EXPECT_EQ(opened, std::vector<std::uint8_t>{42});
}

} // namespace
} // namespace mapsql
