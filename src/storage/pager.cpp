#include "storage/pager.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace mapsql
{
namespace
{

Status CheckCacheSize(std::size_t cache_pages)
{
    if (cache_pages < 2)
    {
        return Status(ErrorCode::kInvalidArgument, "the cache needs at least 2 pages");
    }
    return Status::Ok();
}

} // namespace

Pager::Pager(std::unique_ptr<PageFile> file, const FileHeader &header, std::size_t cache_pages)
    : file_(std::move(file)), pool_(*file_, cache_pages), header_(header)
{
}

Result<std::unique_ptr<Pager>> Pager::Create(std::unique_ptr<File> file,
                                             const PagerOptions &options)
{
    if (!IsValidPageSize(options.page_size))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "the page size must be a power of two from 512 to 65536, not " +
                          std::to_string(options.page_size));
    }
    MAPSQL_RETURN_IF_ERROR(CheckCacheSize(options.cache_pages));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file->Size());
    if (size != 0)
    {
        return Status(ErrorCode::kAlreadyExists, "the file already holds data");
    }
    FileHeader header;
    header.page_size = options.page_size;
    auto page_file = std::make_unique<PageFile>(std::move(file), options.page_size);
    std::vector<std::byte> page(options.page_size);
    EncodeFileHeader(header, page);
    MAPSQL_RETURN_IF_ERROR(page_file->WritePage(PageId(0), page));
    MAPSQL_RETURN_IF_ERROR(page_file->Sync());
    return std::unique_ptr<Pager>(new Pager(std::move(page_file), header, options.cache_pages));
}

Result<std::unique_ptr<Pager>> Pager::Open(std::unique_ptr<File> file, const PagerOptions &options)
{
    MAPSQL_RETURN_IF_ERROR(CheckCacheSize(options.cache_pages));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file->Size());
    if (size < kMinPageSize)
    {
        return Status(ErrorCode::kCorruption,
                      size == 0 ? "the file is empty, not a MapSQL database"
                                : "the file is too small to be a MapSQL database");
    }
    std::vector<std::byte> prefix(kMinPageSize);
    MAPSQL_RETURN_IF_ERROR(file->ReadAt(0, prefix));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t page_size, ReadPageSize(prefix));
    if (size < page_size)
    {
        return Status(ErrorCode::kCorruption, "the database file is damaged: it is truncated");
    }
    auto page_file = std::make_unique<PageFile>(std::move(file), page_size);
    std::vector<std::byte> page(page_size);
    MAPSQL_RETURN_IF_ERROR(page_file->ReadPage(PageId(0), page));
    MAPSQL_ASSIGN_OR_RETURN(const FileHeader header, DecodeFileHeader(page));
    if (size < std::uint64_t{header.page_count} * page_size)
    {
        return Status(ErrorCode::kCorruption, "the database file is damaged: it is truncated");
    }
    return std::unique_ptr<Pager>(new Pager(std::move(page_file), header, options.cache_pages));
}

Result<WriteGuard> Pager::Allocate(PageType type)
{
    if (header_.free_list_head.IsValid())
    {
        const PageId id = header_.free_list_head;
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id, PageType::kFree));
        const std::span<std::byte> page = guard.Data();
        const PageId next = LoadPageId(page.data() + kPageHeaderSize);
        if (header_.free_page_count == 0 || next.IsValid() != (header_.free_page_count > 1) ||
            (next.IsValid() && (next.Value() == 0 || next.Value() >= header_.page_count)))
        {
            return Status(ErrorCode::kCorruption, "the database file is damaged: the free list "
                                                  "is inconsistent");
        }
        header_.free_list_head = next;
        --header_.free_page_count;
        header_changed_ = true;
        std::ranges::fill(page, std::byte{0});
        SetPageType(page, type);
        return guard;
    }
    if (header_.page_count == std::numeric_limits<std::uint32_t>::max())
    {
        return Status(ErrorCode::kResourceExhausted,
                      "the database file has the most pages it can address");
    }
    const PageId id(header_.page_count);
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pool_.FetchNew(id));
    ++header_.page_count;
    header_changed_ = true;
    SetPageType(guard.Data(), type);
    return guard;
}

Status Pager::Free(PageId id)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id));
    const std::span<std::byte> page = guard.Data();
    if (GetPageType(page) == PageType::kFree)
    {
        return Status(ErrorCode::kCorruption, "the database file is damaged: page " +
                                                  std::to_string(id.Value()) + " is freed twice");
    }
    std::ranges::fill(page, std::byte{0});
    SetPageType(page, PageType::kFree);
    StorePageId(page.data() + kPageHeaderSize, header_.free_list_head);
    header_.free_list_head = id;
    ++header_.free_page_count;
    header_changed_ = true;
    return Status::Ok();
}

Status Pager::CheckPageId(PageId id) const
{
    if (!id.IsValid() || id.Value() == 0 || id.Value() >= header_.page_count)
    {
        return Status(ErrorCode::kCorruption,
                      "the database file is damaged: it refers to page " +
                          (id.IsValid() ? std::to_string(id.Value()) : std::string("0xFFFFFFFF")) +
                          ", but has " + std::to_string(header_.page_count) + " pages");
    }
    return Status::Ok();
}

Status Pager::CheckType(PageId id, std::span<const std::byte> page, PageType expected) const
{
    const PageType actual = GetPageType(page);
    if (actual != expected)
    {
        return Status(ErrorCode::kCorruption,
                      "the database file is damaged: page " + std::to_string(id.Value()) +
                          " should be a " + std::string(PageTypeName(expected)) +
                          " page, but is a " + std::string(PageTypeName(actual)) + " page");
    }
    return Status::Ok();
}

Result<ReadGuard> Pager::Read(PageId id)
{
    MAPSQL_RETURN_IF_ERROR(CheckPageId(id));
    return pool_.FetchRead(id);
}

Result<WriteGuard> Pager::Write(PageId id)
{
    MAPSQL_RETURN_IF_ERROR(CheckPageId(id));
    return pool_.FetchWrite(id);
}

Result<ReadGuard> Pager::Read(PageId id, PageType expected)
{
    MAPSQL_ASSIGN_OR_RETURN(ReadGuard guard, Read(id));
    MAPSQL_RETURN_IF_ERROR(CheckType(id, guard.Data(), expected));
    return guard;
}

Result<WriteGuard> Pager::Write(PageId id, PageType expected)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id));
    MAPSQL_RETURN_IF_ERROR(CheckType(id, guard.Data(), expected));
    return guard;
}

PageId Pager::Root(std::size_t slot) const noexcept
{
    assert(slot < kRootSlotCount);
    return header_.roots[slot];
}

void Pager::SetRoot(std::size_t slot, PageId id) noexcept
{
    assert(slot < kRootSlotCount);
    assert(!id.IsValid() || (id.Value() > 0 && id.Value() < header_.page_count));
    header_.roots[slot] = id;
    header_changed_ = true;
}

Status Pager::Flush()
{
    MAPSQL_RETURN_IF_ERROR(pool_.FlushAll());
    if (header_changed_)
    {
        MAPSQL_RETURN_IF_ERROR(file_->Sync());
        FileHeader header = header_;
        ++header.change_counter;
        std::vector<std::byte> page(header.page_size);
        EncodeFileHeader(header, page);
        MAPSQL_RETURN_IF_ERROR(file_->WritePage(PageId(0), page));
        header_ = header;
        header_changed_ = false;
    }
    return file_->Sync();
}

} // namespace mapsql
