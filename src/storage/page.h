#pragma once

#include "common/endian.h"
#include "common/strong_id.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace mapsql
{

struct PageIdTag
{
};
// A page's number in the database file: page N starts at byte N × page size. Page 0 holds the
// file header. The invalid ID (0xFFFFFFFF) marks "no page", e.g. the end of a chain.
using PageId = StrongId<PageIdTag>;

inline constexpr std::uint32_t kMinPageSize = 512;
inline constexpr std::uint32_t kMaxPageSize = 65536;
inline constexpr std::uint32_t kDefaultPageSize = 4096;

// The page sizes a database can use: powers of two from 512 to 65536 bytes.
constexpr bool IsValidPageSize(std::uint32_t size) noexcept
{
    return size >= kMinPageSize && size <= kMaxPageSize && (size & (size - 1)) == 0;
}

// What a page holds. Stored in every page's header, so the values are part of the file format.
enum class PageType : std::uint8_t
{
    kFileHeader = 1,     // page 0
    kFree = 2,           // on the free list
    kOverflow = 3,       // part of a value too big for the page that refers to it
    kSlotted = 4,        // cells of any length, addressed by slot number
    kTableRoot = 5,      // a table's storage: the first page of its row group directory
    kTableDirectory = 6, // more of a row group directory
    kRowGroup = 7,       // one row group: its row count, deleted rows and blocks
    kRowBlock = 8,       // rows of a row-format column group, as records in slots
    kColumnBlock = 9,    // rows of a column-format column group, one mini-page per column
    kBTreeLeaf = 10,     // a B+tree's entries, in key order (index/btree.h)
    kBTreeInternal = 11, // a B+tree's separators and children
    kHashDirectory = 12, // a hash index's bucket list (index/hash_index.h)
    kHashBucket = 13,    // a hash index's entries for one bucket
};

// The type's name, e.g. "overflow"; "unknown" for values outside the enum.
std::string_view PageTypeName(PageType type) noexcept;

// Every page starts with a 16-byte header:
//
//     offset  size  field
//          0     4  checksum: CRC-32C of the page number (4 bytes) and then bytes 4 to the end
//          4     8  LSN of the page's last change (0 until the write-ahead log, in Part 9)
//         12     1  page type
//         13     3  reserved, 0
//
// Checksumming the page number too catches a page written to the wrong place.
inline constexpr std::size_t kPageHeaderSize = 16;

inline PageType GetPageType(std::span<const std::byte> page) noexcept
{
    return static_cast<PageType>(page[12]);
}

inline void SetPageType(std::span<std::byte> page, PageType type) noexcept
{
    page[12] = static_cast<std::byte>(type);
}

inline std::uint64_t GetPageLsn(std::span<const std::byte> page) noexcept
{
    return LoadLe<std::uint64_t>(page.data() + 4);
}

inline void SetPageLsn(std::span<std::byte> page, std::uint64_t lsn) noexcept
{
    StoreLe(page.data() + 4, lsn);
}

// The checksum `page` should carry as page `id`.
std::uint32_t ComputePageChecksum(PageId id, std::span<const std::byte> page) noexcept;

// Page IDs stored in pages: 4 bytes, little-endian.
inline PageId LoadPageId(const std::byte *in) noexcept
{
    return PageId(LoadLe<std::uint32_t>(in));
}

inline void StorePageId(std::byte *out, PageId id) noexcept
{
    StoreLe(out, id.Value());
}

} // namespace mapsql
