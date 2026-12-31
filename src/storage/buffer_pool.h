#pragma once

#include "common/status.h"
#include "common/strong_id.h"
#include "storage/page.h"
#include "storage/page_file.h"
#include "storage/page_table.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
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
    // Each frame that became dirty, listed for DirtyPages; the list is cut back to the frames
    // still dirty when it reaches twice the frames.
    void NoteDirty(FrameId id) noexcept;
    bool IsDirty(PageId id) const;
    // Forgets a cached page, changed or not, without writing it. Nothing may hold a guard on it.
    void Discard(PageId id);
    // Forgets every cached page.
    void DiscardAll();

    // While shared, fetches and releases may come from several threads at once (the workers of a
    // parallel scan, which only read). A fetch of a cached page takes the pool's mutex shared and
    // a release takes nothing (pins are atomic), so readers of cached pages don't wait for each
    // other; a page missing from memory is read without the mutex too, its frame pinned and
    // marked loading meanwhile, and a thread that wants the same page waits for it. A page's
    // bytes are read without the mutex, since a pinned page stays in its frame. Nothing may write
    // meanwhile.
    void SetShared(bool shared) noexcept;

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
        // Atomic for shared use: fetches of cached pages pin and mark them under a shared lock,
        // and releases unpin them with none.
        std::atomic<std::uint32_t> pins = 0;
        std::atomic<bool> referenced = false; // CLOCK's second-chance bit
        bool writer = false;                  // the guard pinning it is a WriteGuard
        bool dirty = false;
        bool loading = false; // being read from the file, by a thread without the mutex

        // Empty again.
        void Clear() noexcept
        {
            page = PageId();
            pins = 0;
            referenced = false;
            writer = dirty = loading = false;
        }
    };

    template <Access kAccess>
    Result<PageGuard<kAccess>> Fetch(PageId id, bool read_file);
    // Fetch while shared: kept apart, so that the one-thread fetch stays small enough to inline.
    template <Access kAccess>
    Result<PageGuard<kAccess>> FetchShared(PageId id, bool read_file);
    // Pins frame `frame_id`, holding page `id`, for a new guard.
    template <Access kAccess>
    PageGuard<kAccess> Pin(FrameId frame_id, PageId id) noexcept;
    Result<FrameId> TakeFrame();
    Status WriteBack(FrameId id);
    void Unpin(FrameId id) noexcept;
    std::span<std::byte> FrameData(FrameId id) noexcept;

    PageIo &file_;
    std::size_t page_size_;
    std::vector<Frame> frames_;
    std::vector<std::unique_ptr<std::byte[]>> memory_; // per frame, once used
    std::vector<FrameId> empty_frames_;
    // The frames that became dirty since DirtyPages last looked (some may be clean again, or
    // hold another page): a commit visits these instead of every frame.
    mutable std::vector<FrameId> dirty_frames_;
    PageTable page_table_;
    std::size_t hand_ = 0;
    BufferPoolStats stats_;
    bool shared_ = false;
    std::shared_mutex mutex_;
    std::condition_variable_any loaded_;         // a frame stopped loading
    std::atomic<std::uint64_t> shared_hits_ = 0; // hits while shared, added to stats_ after
};

} // namespace mapsql
