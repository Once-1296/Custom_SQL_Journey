#include "common/crypto.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

// Test vectors from the standards: FIPS 180-4's examples for SHA-256, RFC 4231 for HMAC-SHA-256,
// and the PBKDF2-HMAC-SHA-256 values published with RFC 7914's SHA-256 test vectors.

namespace mapsql
{
namespace
{

std::string HexOf(std::string_view bytes)
{
    return ToHex(AsBytes(bytes));
}

TEST(CryptoTest, Sha256MatchesTheStandardsExamples)
{
    EXPECT_EQ(ToHex(Sha256::Of("")),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(ToHex(Sha256::Of("abc")),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(ToHex(Sha256::Of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ(ToHex(Sha256::Of(std::string(1'000'000, 'a'))),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(CryptoTest, Sha256GivesTheSameDigestForAnySplitOfTheInput)
{
    const std::string text = "The quick brown fox jumps over the lazy dog, again and again";
    const Sha256Digest whole = Sha256::Of(text);
    for (std::size_t split = 0; split <= text.size(); ++split)
    {
        Sha256 hash;
        hash.Update(std::string_view(text).substr(0, split));
        hash.Update(std::string_view(text).substr(split));
        EXPECT_EQ(hash.Finish(), whole) << split;
    }
}

TEST(CryptoTest, HmacSha256MatchesRfc4231)
{
    const std::string key1(20, '\x0b');
    EXPECT_EQ(ToHex(HmacSha256(AsBytes(key1), AsBytes("Hi There"))),
              "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    EXPECT_EQ(ToHex(HmacSha256(AsBytes("Jefe"), AsBytes("what do ya want for nothing?"))),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    // A key longer than a block is hashed first (test case 6).
    const std::string key6(131, '\xaa');
    EXPECT_EQ(ToHex(HmacSha256(AsBytes(key6),
                               AsBytes("Test Using Larger Than Block-Size Key - Hash Key First"))),
              "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

TEST(CryptoTest, Pbkdf2Sha256MatchesThePublishedVectors)
{
    EXPECT_EQ(HexOf(Pbkdf2Sha256("password", AsBytes("salt"), 1, 32)),
              "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    EXPECT_EQ(HexOf(Pbkdf2Sha256("password", AsBytes("salt"), 2, 32)),
              "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");
    EXPECT_EQ(HexOf(Pbkdf2Sha256("password", AsBytes("salt"), 4096, 32)),
              "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
    // More than one block of output.
    EXPECT_EQ(HexOf(Pbkdf2Sha256("passwordPASSWORDpassword",
                                 AsBytes("saltSALTsaltSALTsaltSALTsaltSALTsalt"), 4096, 40)),
              "348c89dbcbd32b2f32d814b8116e84cf2b17347ebc1800181c4e2a1fb8dd53e1c635518c7dac47e9");
}

TEST(CryptoTest, RandomBytesDiffer)
{
    std::vector<std::uint8_t> a(32);
    std::vector<std::uint8_t> b(32);
    ASSERT_TRUE(RandomBytes(a).IsOk());
    ASSERT_TRUE(RandomBytes(b).IsOk());
    EXPECT_NE(a, b);
}

TEST(CryptoTest, ConstantTimeEqualComparesBytes)
{
    EXPECT_TRUE(ConstantTimeEqual(AsBytes("secret"), AsBytes("secret")));
    EXPECT_FALSE(ConstantTimeEqual(AsBytes("secret"), AsBytes("secreT")));
    EXPECT_FALSE(ConstantTimeEqual(AsBytes("secret"), AsBytes("secrets")));
}

} // namespace
} // namespace mapsql
