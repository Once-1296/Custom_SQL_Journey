#pragma once

#include "common/status.h"
#include "common/strong_id.h"
#include "storage/page.h"
#include "storage/page_file.h"
#include "storage/page_table.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <type_traits>
#include <vector>

namespace mapsql
{

struct BufferPoolStats
{
    std::uint64_t hits = 0;      // fetches served from memory
    std::uint64_t misses = 0;    // fetches that read the file
    std::uint64_t evictions = 0; // pages dropped from memory to make room
    std::uint64_t writes = 0;    // pages written to the file
};

class BufferPool;

enum class Access : std::uint8_t
{
    kRead,
    kWrite,
};

// Keeps a page in memory while it lives: a pinned page is never evicted. A WriteGuard also marks
// the page changed, so it is written back before it leaves memory. Guards are move-only.
//
// A page can have one WriteGuard or any number of ReadGuards at a time, never both, so no guard
// sees its page change underneath it. A pool belongs to one connection, which one thread uses at
// a time, so this is checked with assertions rather than waited for.
template <Access kAccess>
class PageGuard
{
public:
    using Byte = std::conditional_t<kAccess == Access::kWrite, std::byte, const std::byte>;

    PageGuard() noexcept = default;
    PageGuard(PageGuard &&other) noexcept;
    PageGuard &operator=(PageGuard &&other) noexcept;
    PageGuard(const PageGuard &) = delete;
    PageGuard &operator=(const PageGuard &) = delete;
    ~PageGuard() { Release(); }

    bool IsValid() const noexcept { return pool_ != nullptr; }
    PageId Id() const noexcept { return page_; }
    // The whole page, header included.
    std::span<Byte> Data() const noexcept { return {data_, size_}; }

    // Unpins the page now instead of when the guard is destroyed.
    void Release() noexcept;

private:
    friend class BufferPool;
    PageGuard(BufferPool *pool, FrameId frame, PageId page, std::span<std::byte> data) noexcept
        : pool_(pool), frame_(frame), page_(page), data_(data.data()), size_(data.size())
    {
    }

    BufferPool *pool_ = nullptr;
    FrameId frame_;
    PageId page_;
    std::byte *data_ = nullptr;
    std::size_t size_ = 0;
};

using ReadGuard = PageGuard<Access::kRead>;
using WriteGuard = PageGuard<Access::kWrite>;

// Caches pages from a PageIo in up to a fixed number of frames, each frame's memory taken when it
// is first used. When every frame is full, the CLOCK algorithm picks a page to evict: a hand
// sweeps the frames, skipping pinned ones and giving recently used ones a second chance. A
// changed page is written back before it is evicted.
//
// Page 0, the file header, is the Pager's business and never goes through the pool.
class BufferPool
{
public:
    BufferPool(PageIo &file, std::size_t frame_count);
    ~BufferPool();
    BufferPool(const BufferPool &) = delete;
    BufferPool &operator=(const BufferPool &) = delete;

    Result<ReadGuard> FetchRead(PageId id);
    Result<WriteGuard> FetchWrite(PageId id);
    // For a page whose current contents don't matter, such as one just allocated: the page isn't
    // read, and comes back filled with zeros.
    Result<WriteGuard> FetchNew(PageId id);

    // Writes every changed page to the file. Doesn't sync.
    Status FlushAll();
    // Writes one changed page, which nothing may be writing to, if it is cached and changed.
    Status Flush(PageId id);
    // The changed pages, by number.
    std::vector<PageId> DirtyPages() const;
    bool IsDirty(PageId id) const;
    // Forgets a cached page, changed or not, without writing it. Nothing may hold a guard on it.
    void Discard(PageId id);
    // Forgets every cached page.
    void DiscardAll();

    // While shared, fetches and releases may come from several threads at once (the workers of a
    // parallel scan, which only read), each holding the pool's mutex. A page's bytes are read
    // without it, since a pinned page stays in its frame. Nothing may write meanwhile.
    void SetShared(bool shared) noexcept { shared_ = shared; }

    const BufferPoolStats &Stats() const noexcept { return stats_; }
    std::size_t FrameCount() const noexcept { return frames_.size(); }
    // Frames holding a page that has a guard. 0 whenever no operation is in progress.
    std::size_t PinnedFrameCount() const noexcept;
    bool IsCached(PageId id) const { return page_table_.Contains(id); }

private:
    template <Access>
    friend class PageGuard;

    struct Frame
    {
        PageId page; // invalid when the frame is empty
        std::uint32_t pins = 0;
        bool writer = false; // the guard pinning it is a WriteGuard
        bool dirty = false;
        bool referenced = false; // CLOCK's second-chance bit
    };

    template <Access kAccess>
    Result<PageGuard<kAccess>> Fetch(PageId id, bool read_file);
    Result<FrameId> TakeFrame();
    Status WriteBack(FrameId id);
    void Unpin(FrameId id) noexcept;
    std::span<std::byte> FrameData(FrameId id) noexcept;

    PageIo &file_;
    std::size_t page_size_;
    std::vector<Frame> frames_;
    std::vector<std::unique_ptr<std::byte[]>> memory_; // per frame, once used
    std::vector<FrameId> empty_frames_;
    PageTable page_table_;
    std::size_t hand_ = 0;
    BufferPoolStats stats_;
    bool shared_ = false;
    std::mutex mutex_;
};

} // namespace mapsql
