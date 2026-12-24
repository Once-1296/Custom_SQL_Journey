#include "common/endian.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>

namespace mapsql
{
namespace
{

TEST(EndianTest, StoresTheLowByteFirst)
{
    std::array<std::byte, 8> bytes{};
    StoreLe(bytes.data(), std::uint32_t{0x12345678});
    EXPECT_EQ(bytes[0], std::byte{0x78});
    EXPECT_EQ(bytes[1], std::byte{0x56});
    EXPECT_EQ(bytes[2], std::byte{0x34});
    EXPECT_EQ(bytes[3], std::byte{0x12});
    EXPECT_EQ(bytes[4], std::byte{0x00}); // nothing past the value is touched
}

TEST(EndianTest, LoadsWhatWasStored)
{
    std::array<std::byte, 8> bytes{};
    StoreLe(bytes.data(), std::uint16_t{0xBEEF});
    EXPECT_EQ(LoadLe<std::uint16_t>(bytes.data()), 0xBEEF);
    StoreLe(bytes.data(), std::uint64_t{0x0123456789ABCDEF});
    EXPECT_EQ(LoadLe<std::uint64_t>(bytes.data()), 0x0123456789ABCDEFu);
    StoreLeI64(bytes.data(), std::numeric_limits<std::int64_t>::min());
    EXPECT_EQ(LoadLeI64(bytes.data()), std::numeric_limits<std::int64_t>::min());
    StoreLeI64(bytes.data(), -2);
    EXPECT_EQ(bytes[0], std::byte{0xFE});
    EXPECT_EQ(bytes[7], std::byte{0xFF});
    EXPECT_EQ(LoadLeI64(bytes.data()), -2);
}

} // namespace
} // namespace mapsql
