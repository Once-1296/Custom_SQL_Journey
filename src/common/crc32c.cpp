#include "common/crc32c.h"

#include "common/endian.h"

#include <array>

namespace mapsql
{
namespace
{

constexpr std::uint32_t kPolynomial = 0x82F63B78; // 0x1EDC6F41, bit-reversed

// Slicing-by-8 tables: table[k][b] is the CRC of byte b followed by k zero bytes, so eight bytes
// can be folded in with eight lookups.
using Tables = std::array<std::array<std::uint32_t, 256>, 8>;

constexpr Tables MakeTables()
{
    Tables tables{};
    for (std::uint32_t byte = 0; byte < 256; ++byte)
    {
        std::uint32_t crc = byte;
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc & 1) != 0 ? (crc >> 1) ^ kPolynomial : crc >> 1;
        }
        tables[0][byte] = crc;
    }
    for (std::size_t k = 1; k < 8; ++k)
    {
        for (std::size_t byte = 0; byte < 256; ++byte)
        {
            const std::uint32_t previous = tables[k - 1][byte];
            tables[k][byte] = (previous >> 8) ^ tables[0][previous & 0xFF];
        }
    }
    return tables;
}

constexpr Tables kTables = MakeTables();

} // namespace

std::uint32_t Crc32c(std::span<const std::byte> data, std::uint32_t crc) noexcept
{
    crc = ~crc;
    const std::byte *p = data.data();
    std::size_t n = data.size();
    for (; n >= 8; p += 8, n -= 8)
    {
        const std::uint32_t low = LoadLe<std::uint32_t>(p) ^ crc;
        const std::uint32_t high = LoadLe<std::uint32_t>(p + 4);
        crc = kTables[7][low & 0xFF] ^ kTables[6][(low >> 8) & 0xFF] ^
              kTables[5][(low >> 16) & 0xFF] ^ kTables[4][low >> 24] ^ kTables[3][high & 0xFF] ^
              kTables[2][(high >> 8) & 0xFF] ^ kTables[1][(high >> 16) & 0xFF] ^
              kTables[0][high >> 24];
    }
    for (; n > 0; ++p, --n)
    {
        crc = (crc >> 8) ^ kTables[0][(crc ^ std::to_integer<std::uint32_t>(*p)) & 0xFF];
    }
    return ~crc;
}

} // namespace mapsql
