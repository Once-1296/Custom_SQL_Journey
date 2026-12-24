#pragma once

#include "common/status.h"
#include "storage/file.h"
#include "storage/page.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace mapsql
{

// A database file seen as an array of pages, each protected by a checksum. It does no caching:
// the buffer pool sits on top.
class PageFile
{
public:
    PageFile(std::unique_ptr<File> file, std::uint32_t page_size);

    std::uint32_t PageSize() const noexcept { return page_size_; }
    File &GetFile() noexcept { return *file_; }

    // Reads page `id` into `out` (PageSize() bytes) and checks its checksum: kCorruption if it
    // doesn't match.
    Status ReadPage(PageId id, std::span<std::byte> out);
    // Sets the checksum of `page` (PageSize() bytes), then writes it as page `id`.
    Status WritePage(PageId id, std::span<std::byte> page);
    Status Sync();

private:
    std::unique_ptr<File> file_;
    std::uint32_t page_size_;
};

// The format version this build reads and writes.
inline constexpr std::uint32_t kFormatVersion = 1;
// Page IDs the file header keeps for the layers above, e.g. the catalog's tables.
inline constexpr std::size_t kRootSlotCount = 16;

// The contents of page 0, after the page header:
//
//     offset  size  field
//         16    16  magic: "MapSQL format 2" and a 0 byte
//         32     4  format version
//         36     4  page size
//         40     4  page count, page 0 included
//         44     4  first page of the free list (0xFFFFFFFF if it's empty)
//         48     4  free page count
//         52     4  reserved, 0
//         56     8  change counter: incremented every time the header is written
//         64    64  16 root page IDs (0xFFFFFFFF if unused)
struct FileHeader
{
    std::uint32_t format_version = kFormatVersion;
    std::uint32_t page_size = kDefaultPageSize;
    std::uint32_t page_count = 1;
    PageId free_list_head;
    std::uint32_t free_page_count = 0;
    std::uint64_t change_counter = 0;
    std::array<PageId, kRootSlotCount> roots{};

    bool operator==(const FileHeader &) const = default;
};

// Writes `header` into `page` (a whole page), including its page header but not its checksum.
void EncodeFileHeader(const FileHeader &header, std::span<std::byte> page);

// Checks that `prefix`, the first bytes of a file (at least kMinPageSize), start a MapSQL database
// this build can read, and returns its page size.
Result<std::uint32_t> ReadPageSize(std::span<const std::byte> prefix);

// Reads a header written by EncodeFileHeader, checking that its fields make sense.
Result<FileHeader> DecodeFileHeader(std::span<const std::byte> page);

} // namespace mapsql
