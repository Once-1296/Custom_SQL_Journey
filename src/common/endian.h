#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace mapsql
{

// Little-endian encoding of fixed-width integers. Everything MapSQL writes to disk uses it, so a
// database file reads the same on every machine. Compilers turn these loops into single loads and
// stores on little-endian hardware.

template <typename T>
    requires std::is_unsigned_v<T>
void StoreLe(std::byte *out, T value) noexcept
{
    for (std::size_t i = 0; i < sizeof(T); ++i)
    {
        out[i] = static_cast<std::byte>(value >> (8 * i));
    }
}

template <typename T>
    requires std::is_unsigned_v<T>
T LoadLe(const std::byte *in) noexcept
{
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
    {
        value = static_cast<T>(value | static_cast<T>(std::to_integer<T>(in[i]) << (8 * i)));
    }
    return value;
}

// Big-endian, which compares like the bytes it is made of: what order-preserving keys need.
template <typename T>
    requires std::is_unsigned_v<T>
T LoadBe(const std::byte *in) noexcept
{
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
    {
        value = static_cast<T>(static_cast<T>(value << 8) | std::to_integer<T>(in[i]));
    }
    return value;
}

inline void StoreLeI64(std::byte *out, std::int64_t value) noexcept
{
    StoreLe(out, std::bit_cast<std::uint64_t>(value));
}

inline std::int64_t LoadLeI64(const std::byte *in) noexcept
{
    return std::bit_cast<std::int64_t>(LoadLe<std::uint64_t>(in));
}

} // namespace mapsql
