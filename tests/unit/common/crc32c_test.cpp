#include "common/crc32c.h"

#include "support/bytes.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <random>
#include <vector>

namespace mapsql
{
namespace
{

// The textbook bit-at-a-time CRC-32C, to check the table-driven one against.
std::uint32_t BitwiseCrc32c(std::span<const std::byte> data)
{
    std::uint32_t crc = 0xFFFFFFFF;
    for (const std::byte byte : data)
    {
        crc ^= std::to_integer<std::uint32_t>(byte);
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc & 1) != 0 ? (crc >> 1) ^ 0x82F63B78 : crc >> 1;
        }
    }
    return ~crc;
}

TEST(Crc32cTest, MatchesTheStandardCheckValue)
{
    EXPECT_EQ(Crc32c(test::Bytes("123456789")), 0xE3069283u);
}

TEST(Crc32cTest, MatchesTheIscsiTestVectors)
{
    // RFC 3720, appendix B.4.
    std::vector<std::byte> zeros(32, std::byte{0x00});
    std::vector<std::byte> ones(32, std::byte{0xFF});
    std::vector<std::byte> ascending(32);
    std::vector<std::byte> descending(32);
    for (std::size_t i = 0; i < 32; ++i)
    {
        ascending[i] = static_cast<std::byte>(i);
        descending[i] = static_cast<std::byte>(31 - i);
    }
    EXPECT_EQ(Crc32c(zeros), 0x8A9136AAu);
    EXPECT_EQ(Crc32c(ones), 0x62A8AB43u);
    EXPECT_EQ(Crc32c(ascending), 0x46DD794Eu);
    EXPECT_EQ(Crc32c(descending), 0x113FDB5Cu);
}

TEST(Crc32cTest, NothingChecksumsToZero)
{
    EXPECT_EQ(Crc32c({}), 0u);
}

TEST(Crc32cTest, DataCanBeChecksummedInPieces)
{
    const std::vector<std::byte> data = test::Bytes("the quick brown fox jumps over the lazy dog");
    const std::span<const std::byte> all(data);
    for (std::size_t split = 0; split <= data.size(); ++split)
    {
        EXPECT_EQ(Crc32c(all.subspan(split), Crc32c(all.first(split))), Crc32c(all)) << split;
    }
}

TEST(Crc32cTest, MatchesTheBitwiseVersionAtEveryLengthAndAlignment)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const std::vector<std::byte> data = test::RandomBytes(rng, 300);
    for (std::size_t offset = 0; offset < 8; ++offset)
    {
        for (std::size_t length = 0; offset + length <= data.size(); ++length)
        {
            const std::span<const std::byte> piece = std::span(data).subspan(offset, length);
            ASSERT_EQ(Crc32c(piece), BitwiseCrc32c(piece)) << offset << " " << length;
            // The tables too, which the CPU's instruction (when it has one) leaves unused.
            ASSERT_EQ(Crc32cTables(piece), BitwiseCrc32c(piece)) << offset << " " << length;
        }
    }
}

} // namespace
} // namespace mapsql
