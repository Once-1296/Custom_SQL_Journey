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
__attribute__((target("sse4.2"))) inline std::uint64_t Crc32cWord(std::uint64_t crc,
                                                                  const std::byte *p) noexcept
{
    std::uint64_t word = 0;
    std::memcpy(&word, p, sizeof(word));
    return _mm_crc32_u64(crc, word);
}

// One stream of crc32 instructions, without the final inversions (the caller does them).
__attribute__((target("sse4.2"))) std::uint32_t SerialCrc32c(const std::byte *p, std::size_t n,
                                                             std::uint32_t crc) noexcept
{
    std::uint64_t wide = crc;
    for (; n >= 8; p += 8, n -= 8)
    {
        wide = Crc32cWord(wide, p);
    }
    crc = static_cast<std::uint32_t>(wide);
    for (; n > 0; ++p, --n)
    {
        crc = _mm_crc32_u8(crc, std::to_integer<std::uint8_t>(*p));
    }
    return crc;
}

// Each crc32 instruction waits three cycles for the one before it, but the CPU can start one a
// cycle, so a single stream runs at a third of what it could. Long data is cut into blocks of
// three lanes, checksummed side by side, and the lanes' CRCs are then joined: without its
// inversions a CRC is linear, so crc(s, A B C) = shift(crc(s, A), |B C|) ^ shift(crc(0, B), |C|)
// ^ crc(0, C), where shift(x, n) is the CRC of x followed by n zero bytes, also linear in x and
// so a lookup of x's four bytes in tables made for n. A 4 KiB page is two blocks and 12 bytes.
constexpr std::size_t kLane = 680; // a multiple of 8
using ShiftTable = std::array<std::array<std::uint32_t, 256>, 4>;
struct ShiftTables
{
    ShiftTable by_lane;      // shift(x, kLane)
    ShiftTable by_two_lanes; // shift(x, 2 kLane)
};

__attribute__((target("sse4.2"))) ShiftTables MakeShiftTables() noexcept
{
    static constexpr std::array<std::byte, 2 * kLane> kZeros{};
    ShiftTables tables{};
    for (std::size_t k = 0; k < 4; ++k)
    {
        for (std::uint32_t byte = 0; byte < 256; ++byte)
        {
            const std::uint32_t x = byte << (8 * k);
            tables.by_lane[k][byte] = SerialCrc32c(kZeros.data(), kLane, x);
            tables.by_two_lanes[k][byte] = SerialCrc32c(kZeros.data(), 2 * kLane, x);
        }
    }
    return tables;
}

inline std::uint32_t Shift(const ShiftTable &table, std::uint32_t x) noexcept
{
    return table[0][x & 0xFF] ^ table[1][(x >> 8) & 0xFF] ^ table[2][(x >> 16) & 0xFF] ^
           table[3][x >> 24];
}

// The CRC of `data` continuing from `crc`, without the final inversions (the caller does them).
__attribute__((target("sse4.2"))) std::uint32_t HardwareCrc32c(const std::byte *p, std::size_t n,
                                                               std::uint32_t crc) noexcept
{
    if (n >= 3 * kLane)
    {
        static const ShiftTables tables = MakeShiftTables();
        for (; n >= 3 * kLane; p += 3 * kLane, n -= 3 * kLane)
        {
            std::uint64_t a = crc;
            std::uint64_t b = 0;
            std::uint64_t c = 0;
            for (std::size_t i = 0; i < kLane; i += 8)
            {
                a = Crc32cWord(a, p + i);
                b = Crc32cWord(b, p + kLane + i);
                c = Crc32cWord(c, p + 2 * kLane + i);
            }
            crc = Shift(tables.by_two_lanes, static_cast<std::uint32_t>(a)) ^
                  Shift(tables.by_lane, static_cast<std::uint32_t>(b)) ^
                  static_cast<std::uint32_t>(c);
        }
    }
    return SerialCrc32c(p, n, crc);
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
