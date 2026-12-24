#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace mapsql
{

// CRC-32C (Castagnoli), the checksum on every page of a database file. It is the CRC that iSCSI,
// ext4 and Btrfs use, and modern CPUs can compute it in hardware (a later optimization).
//
// Extends `crc`, the checksum of earlier bytes, so data can be checksummed in pieces:
// Crc32c(b, Crc32c(a)) == Crc32c(a followed by b). The checksum of nothing is 0.
std::uint32_t Crc32c(std::span<const std::byte> data, std::uint32_t crc = 0) noexcept;

} // namespace mapsql
