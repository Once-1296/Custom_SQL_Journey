#pragma once

#include "common/status.h"
#include "storage/buffer_pool.h"
#include "storage/file.h"
#include "storage/page.h"
#include "storage/page_file.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace mapsql
{

struct PagerOptions
{
    // The page size of a new database. An existing database keeps the one it was created with.
    std::uint32_t page_size = kDefaultPageSize;
    // How many pages the buffer pool keeps in memory.
    std::size_t cache_pages = 2048;
};

// A database file as pages: it allocates and frees them, keeps them cached in a buffer pool, and
// owns the file header (page 0). Freed pages go on a free list and are reused before the file
// grows. Not thread-safe.
//
// Changes reach the file only through Flush(), or when the buffer pool evicts a changed page.
// Until the write-ahead log arrives (Part 9), a crash between the two can leave the file
// inconsistent.
class Pager
{
public:
    // Starts a new database in `file`, which must be empty.
    static Result<std::unique_ptr<Pager>> Create(std::unique_ptr<File> file,
                                                 const PagerOptions &options = {});
    // Opens the database in `file`, checking its header. `options.page_size` is ignored.
    static Result<std::unique_ptr<Pager>> Open(std::unique_ptr<File> file,
                                               const PagerOptions &options = {});

    Pager(const Pager &) = delete;
    Pager &operator=(const Pager &) = delete;

    std::uint32_t PageSize() const noexcept { return header_.page_size; }
    // Pages in the file, page 0 and free pages included.
    std::uint32_t PageCount() const noexcept { return header_.page_count; }
    std::uint32_t FreePageCount() const noexcept { return header_.free_page_count; }

    // A new page of type `type`, zeroed after its header. Reuses a free page if there is one.
    Result<WriteGuard> Allocate(PageType type);
    // Puts a page on the free list. Nothing may hold a guard on it.
    Status Free(PageId id);

    // A page in the file. IDs come from pages, so a bad one means a damaged file: kCorruption.
    Result<ReadGuard> Read(PageId id);
    Result<WriteGuard> Write(PageId id);
    // The same, also checking that the page has type `expected`.
    Result<ReadGuard> Read(PageId id, PageType expected);
    Result<WriteGuard> Write(PageId id, PageType expected);

    // The header's root slots, which the layers above use to find their data.
    PageId Root(std::size_t slot) const noexcept;
    void SetRoot(std::size_t slot, PageId id) noexcept;

    // Writes every changed page, syncs, then writes the header and syncs again, so the header
    // never points at pages that aren't on disk.
    Status Flush();

    BufferPool &Cache() noexcept { return pool_; }
    const FileHeader &Header() const noexcept { return header_; }

private:
    Pager(std::unique_ptr<PageFile> file, const FileHeader &header, std::size_t cache_pages);

    Status CheckPageId(PageId id) const;
    Status CheckType(PageId id, std::span<const std::byte> page, PageType expected) const;

    std::unique_ptr<PageFile> file_;
    BufferPool pool_;
    FileHeader header_;
    bool header_changed_ = false;
};

} // namespace mapsql
