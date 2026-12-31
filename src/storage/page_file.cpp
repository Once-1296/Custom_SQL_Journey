#include "storage/page_file.h"

#include "common/crc32c.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <string>
#include <utility>

namespace mapsql
{
namespace
{

constexpr std::array<char, 16> kMagic = {'M', 'a', 'p', 'S', 'Q', 'L', ' ', 'f',
                                         'o', 'r', 'm', 'a', 't', ' ', '2', '\0'};

constexpr std::size_t kMagicOffset = 16;
constexpr std::size_t kVersionOffset = 32;
constexpr std::size_t kPageSizeOffset = 36;
constexpr std::size_t kPageCountOffset = 40;
constexpr std::size_t kFreeHeadOffset = 44;
constexpr std::size_t kFreeCountOffset = 48;
constexpr std::size_t kDatabaseIdOffset = 52;
constexpr std::size_t kChangeCounterOffset = 56;
constexpr std::size_t kRootsOffset = 64;
constexpr std::size_t kSchemaCounterOffset = kRootsOffset + 4 * kRootSlotCount;

} // namespace

std::string_view PageTypeName(PageType type) noexcept
{
    switch (type)
    {
    case PageType::kFileHeader:
        return "file header";
    case PageType::kFree:
        return "free";
    case PageType::kOverflow:
        return "overflow";
    case PageType::kSlotted:
        return "slotted";
    case PageType::kTableRoot:
        return "table root";
    case PageType::kTableDirectory:
        return "table directory";
    case PageType::kRowGroup:
        return "row group";
    case PageType::kRowBlock:
        return "row block";
    case PageType::kColumnBlock:
        return "column block";
    case PageType::kBTreeLeaf:
        return "B+tree leaf";
    case PageType::kBTreeInternal:
        return "B+tree node";
    case PageType::kHashDirectory:
        return "hash directory";
    case PageType::kHashBucket:
        return "hash bucket";
    }
    return "unknown";
}

std::uint32_t ComputePageChecksum(PageId id, std::span<const std::byte> page) noexcept
{
    std::array<std::byte, 4> number;
    StorePageId(number.data(), id);
    return Crc32c(page.subspan(4), Crc32c(number));
}

PageFile::PageFile(std::unique_ptr<File> file, std::uint32_t page_size)
    : file_(std::move(file)), page_size_(page_size)
{
    assert(IsValidPageSize(page_size));
}

Status PageFile::ReadPage(PageId id, std::span<std::byte> out)
{
    assert(id.IsValid() && out.size() == page_size_);
    MAPSQL_RETURN_IF_ERROR(file_->ReadAt(std::uint64_t{id.Value()} * page_size_, out));
    if (LoadLe<std::uint32_t>(out.data()) != ComputePageChecksum(id, out))
    {
        return DamagedFile("page " + std::to_string(id.Value()) + " has a wrong checksum");
    }
    return Status::Ok();
}

Status PageFile::WritePage(PageId id, std::span<std::byte> page)
{
    assert(id.IsValid() && page.size() == page_size_);
    StoreLe(page.data(), ComputePageChecksum(id, page));
    return file_->WriteAt(std::uint64_t{id.Value()} * page_size_, page);
}

Status PageFile::WriteCheckedPages(PageId first, std::span<const std::byte> pages)
{
    assert(first.IsValid() && !pages.empty() && pages.size() % page_size_ == 0);
#ifndef NDEBUG
    for (std::size_t offset = 0; offset < pages.size(); offset += page_size_)
    {
        const PageId id(first.Value() + static_cast<std::uint32_t>(offset / page_size_));
        const std::span<const std::byte> page = pages.subspan(offset, page_size_);
        assert(LoadLe<std::uint32_t>(page.data()) == ComputePageChecksum(id, page));
    }
#endif
    return file_->WriteAt(std::uint64_t{first.Value()} * page_size_, pages);
}

Status PageFile::Sync()
{
    return file_->Sync();
}

void EncodeFileHeader(const FileHeader &header, std::span<std::byte> page)
{
    assert(page.size() == header.page_size);
    std::fill(page.begin(), page.end(), std::byte{0});
    SetPageType(page, PageType::kFileHeader);
    std::memcpy(page.data() + kMagicOffset, kMagic.data(), kMagic.size());
    StoreLe(page.data() + kVersionOffset, header.format_version);
    StoreLe(page.data() + kPageSizeOffset, header.page_size);
    StoreLe(page.data() + kPageCountOffset, header.page_count);
    StorePageId(page.data() + kFreeHeadOffset, header.free_list_head);
    StoreLe(page.data() + kFreeCountOffset, header.free_page_count);
    StoreLe(page.data() + kDatabaseIdOffset, header.database_id);
    StoreLe(page.data() + kChangeCounterOffset, header.change_counter);
    for (std::size_t i = 0; i < kRootSlotCount; ++i)
    {
        StorePageId(page.data() + kRootsOffset + 4 * i, header.roots[i]);
    }
    StoreLe(page.data() + kSchemaCounterOffset, header.schema_counter);
}

Result<std::uint32_t> ReadPageSize(std::span<const std::byte> prefix)
{
    assert(prefix.size() >= kMinPageSize);
    if (std::memcmp(prefix.data() + kMagicOffset, kMagic.data(), kMagic.size()) != 0)
    {
        return Status(ErrorCode::kCorruption, "the file is not a MapSQL database");
    }
    const std::uint32_t version = LoadLe<std::uint32_t>(prefix.data() + kVersionOffset);
    if (version != kFormatVersion)
    {
        return Status(ErrorCode::kNotSupported,
                      "the database uses file format version " + std::to_string(version) +
                          ", but this build of MapSQL reads only version " +
                          std::to_string(kFormatVersion));
    }
    const std::uint32_t page_size = LoadLe<std::uint32_t>(prefix.data() + kPageSizeOffset);
    if (!IsValidPageSize(page_size))
    {
        return DamagedFile("the page size " + std::to_string(page_size) + " is not valid");
    }
    return page_size;
}

std::uint32_t ReadDatabaseId(std::span<const std::byte> prefix) noexcept
{
    return LoadLe<std::uint32_t>(prefix.data() + kDatabaseIdOffset);
}

Result<FileHeader> DecodeFileHeader(std::span<const std::byte> page)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t page_size, ReadPageSize(page));
    if (GetPageType(page) != PageType::kFileHeader)
    {
        return DamagedFile("page 0 is not a file header");
    }
    FileHeader header;
    header.page_size = page_size;
    header.page_count = LoadLe<std::uint32_t>(page.data() + kPageCountOffset);
    header.free_list_head = LoadPageId(page.data() + kFreeHeadOffset);
    header.free_page_count = LoadLe<std::uint32_t>(page.data() + kFreeCountOffset);
    header.database_id = ReadDatabaseId(page);
    header.change_counter = LoadLe<std::uint64_t>(page.data() + kChangeCounterOffset);
    for (std::size_t i = 0; i < kRootSlotCount; ++i)
    {
        header.roots[i] = LoadPageId(page.data() + kRootsOffset + 4 * i);
    }
    header.schema_counter = LoadLe<std::uint64_t>(page.data() + kSchemaCounterOffset);
    const auto in_file = [&](PageId id)
    { return !id.IsValid() || (id.Value() > 0 && id.Value() < header.page_count); };
    if (header.page_count == 0 || header.free_page_count >= header.page_count ||
        header.free_list_head.IsValid() != (header.free_page_count > 0) ||
        !in_file(header.free_list_head) || !std::ranges::all_of(header.roots, in_file))
    {
        return DamagedFile("the file header is inconsistent");
    }
    return header;
}

} // namespace mapsql
