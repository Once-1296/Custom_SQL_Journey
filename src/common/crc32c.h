#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace mapsql
{

// CRC-32C (Castagnoli), the checksum on every page of a database file. It is the CRC that iSCSI,
// ext4 and Btrfs use; x86-64 CPUs with SSE 4.2 compute it with an instruction, which MapSQL uses
// when it is there (slicing-by-8 tables otherwise; both give the same results).
//
// Extends `crc`, the checksum of earlier bytes, so data can be checksummed in pieces:
// Crc32c(b, Crc32c(a)) == Crc32c(a followed by b). The checksum of nothing is 0.
std::uint32_t Crc32c(std::span<const std::byte> data, std::uint32_t crc = 0) noexcept;
// The same, always with the tables: what machines without the instruction use (and tests).
std::uint32_t Crc32cTables(std::span<const std::byte> data, std::uint32_t crc = 0) noexcept;

} // namespace mapsql
