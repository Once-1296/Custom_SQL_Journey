#pragma once

#include "common/status.h"
#include "storage/page.h"
#include "storage/pager.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mapsql
{

// Values too big for the page that refers to them are kept in a chain of overflow pages. After the
// page header, each overflow page holds:
//
//     offset  size  field
//         16     4  next page of the chain (0xFFFFFFFF on the last one)
//         20     4  bytes of the value in this page
//         24        those bytes
inline constexpr std::size_t kOverflowHeaderEnd = 24;

// Bytes of a value one overflow page holds.
constexpr std::size_t OverflowCapacity(std::uint32_t page_size) noexcept
{
    return page_size - kOverflowHeaderEnd;
}

// Stores `data` (at least one byte) in a new chain and returns its first page.
Result<PageId> WriteOverflow(Pager &pager, std::span<const std::byte> data);

// Reads back the `length` bytes stored in the chain starting at `first`.
Result<std::vector<std::byte>> ReadOverflow(Pager &pager, PageId first, std::uint64_t length);

// Replaces the bytes in a chain with `data`, which must be as long as what the chain holds.
Status RewriteOverflow(Pager &pager, PageId first, std::span<const std::byte> data);

// Frees every page of the chain starting at `first`.
Status FreeOverflow(Pager &pager, PageId first);

} // namespace mapsql
