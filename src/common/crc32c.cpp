#include "common/crc32c.h"

#include "common/endian.h"

#include <array>
#include <cstring>

// x86-64 has an instruction for CRC-32C (SSE 4.2), about ten times faster than the tables; it is
// used when the CPU has it, checked once. Other machines (and MSVC) use the tables.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define MAPSQL_CRC32C_SSE42 1
#include <nmmintrin.h>
#endif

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

#ifdef MAPSQL_CRC32C_SSE42
// The CRC of `data` continuing from `crc`, without the final inversions (the caller does them).
__attribute__((target("sse4.2"))) std::uint32_t HardwareCrc32c(const std::byte *p, std::size_t n,
                                                               std::uint32_t crc) noexcept
{
    std::uint64_t wide = crc;
    for (; n >= 8; p += 8, n -= 8)
    {
        std::uint64_t word = 0;
        std::memcpy(&word, p, sizeof(word));
        wide = _mm_crc32_u64(wide, word);
    }
    crc = static_cast<std::uint32_t>(wide);
    for (; n > 0; ++p, --n)
    {
        crc = _mm_crc32_u8(crc, std::to_integer<std::uint8_t>(*p));
    }
    return crc;
}

bool HasHardwareCrc32c() noexcept
{
    static const bool has = __builtin_cpu_supports("sse4.2");
    return has;
}
#endif

} // namespace

std::uint32_t Crc32c(std::span<const std::byte> data, std::uint32_t crc) noexcept
{
#ifdef MAPSQL_CRC32C_SSE42
    if (HasHardwareCrc32c())
    {
        return ~HardwareCrc32c(data.data(), data.size(), ~crc);
    }
#endif
    return Crc32cTables(data, crc);
}

std::uint32_t Crc32cTables(std::span<const std::byte> data, std::uint32_t crc) noexcept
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
