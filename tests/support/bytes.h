#pragma once

#include <cstddef>
#include <random>
#include <span>
#include <string_view>
#include <vector>

namespace mapsql::test
{

inline std::vector<std::byte> Bytes(std::string_view text)
{
    const auto *data = reinterpret_cast<const std::byte *>(text.data());
    return std::vector<std::byte>(data, data + text.size());
}

inline std::string_view Text(std::span<const std::byte> bytes)
{
    return std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

inline std::vector<std::byte> RandomBytes(std::mt19937_64 &rng, std::size_t size)
{
    std::vector<std::byte> bytes(size);
    std::uniform_int_distribution<int> byte(0, 255);
    for (std::byte &b : bytes)
    {
        b = static_cast<std::byte>(byte(rng));
    }
    return bytes;
}

} // namespace mapsql::test
