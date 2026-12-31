#include "storage/buffer_pool.h"

#include <algorithm>
#include <cassert>
#include <string>
#include <utility>

namespace mapsql
{

template <Access kAccess>
PageGuard<kAccess>::PageGuard(PageGuard &&other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)), frame_(other.frame_), page_(other.page_),
      data_(other.data_), size_(other.size_)
{
}

template <Access kAccess>
PageGuard<kAccess> &PageGuard<kAccess>::operator=(PageGuard &&other) noexcept
{
    if (this != &other)
    {
        Release();
        pool_ = std::exchange(other.pool_, nullptr);
        frame_ = other.frame_;
        page_ = other.page_;
        data_ = other.data_;
        size_ = other.size_;
    }
    return *this;
}

template <Access kAccess>
void PageGuard<kAccess>::Release() noexcept
{
    if (pool_ != nullptr)
    {
        std::exchange(pool_, nullptr)->Unpin(frame_);
    }
}

template class PageGuard<Access::kRead>;
template class PageGuard<Access::kWrite>;

BufferPool::BufferPool(PageIo &file, std::size_t frame_count)
    : file_(file), page_size_(file.PageSize()), frames_(frame_count), memory_(frame_count),
      page_table_(frame_count)
{
    assert(frame_count > 0);
    empty_frames_.reserve(frame_count);
    dirty_frames_.reserve(2 * frame_count); // NoteDirty never allocates
    for (std::size_t i = frame_count; i > 0; --i)
    {
        empty_frames_.emplace_back(static_cast<std::uint32_t>(i - 1));
    }
}

BufferPool::~BufferPool()
{
    assert(PinnedFrameCount() == 0 && "a page guard outlived its buffer pool");
}

Result<ReadGuard> BufferPool::FetchRead(PageId id)
{
    return Fetch<Access::kRead>(id, true);
}

Result<WriteGuard> BufferPool::FetchWrite(PageId id)
{
    return Fetch<Access::kWrite>(id, true);
}

Result<WriteGuard> BufferPool::FetchNew(PageId id)
{
    return Fetch<Access::kWrite>(id, false);
}

template <Access kAccess>
Result<PageGuard<kAccess>> BufferPool::Fetch(PageId id, bool read_file)
{
    assert(id.IsValid() && id.Value() != 0 && "page 0 doesn't go through the buffer pool");
    [[maybe_unused]] constexpr bool kWrite = kAccess == Access::kWrite;
    if (shared_)
    {
        return FetchShared<kAccess>(id, read_file);
    }
    FrameId frame_id = page_table_.Find(id);
    if (frame_id.IsValid())
    {
        [[maybe_unused]] const Frame &frame = frames_[frame_id.Value()];
        assert(!frame.writer && (!kWrite || frame.pins == 0) &&
               "a page can have one WriteGuard or several ReadGuards, not both");
        if (read_file)
        {
            ++stats_.hits;
        }
        else
        {
            std::ranges::fill(FrameData(frame_id), std::byte{0});
        }
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(frame_id, TakeFrame());
        if (read_file)
        {
            ++stats_.misses;
            if (Status status = file_.ReadPage(id, FrameData(frame_id)); !status.IsOk())
            {
                empty_frames_.push_back(frame_id);
                return status;
            }
        }
        else
        {
            std::ranges::fill(FrameData(frame_id), std::byte{0});
        }
        frames_[frame_id.Value()].page = id;
        page_table_.Insert(id, frame_id);
    }
    return Pin<kAccess>(frame_id, id);
}

template <Access kAccess>
PageGuard<kAccess> BufferPool::Pin(FrameId frame_id, PageId id) noexcept
{
    Frame &frame = frames_[frame_id.Value()];
    frame.pins.fetch_add(1);
    frame.referenced.store(true, std::memory_order_relaxed);
    if constexpr (kAccess == Access::kWrite)
    {
        frame.writer = true;
        if (!frame.dirty)
        {
            frame.dirty = true;
            NoteDirty(frame_id);
        }
    }
    return PageGuard<kAccess>(this, frame_id, id, FrameData(frame_id));
}

template <Access kAccess>
Result<PageGuard<kAccess>> BufferPool::FetchShared(PageId id, bool read_file)
{
    if (read_file && kAccess == Access::kRead)
    {
        // A cached page under the shared lock: eviction, which takes it exclusively, can't take
        // the frame before it is pinned.
        const std::shared_lock shared(mutex_);
        if (const FrameId frame_id = page_table_.Find(id);
            frame_id.IsValid() && !frames_[frame_id.Value()].loading)
        {
            shared_hits_.fetch_add(1, std::memory_order_relaxed);
            return Pin<kAccess>(frame_id, id);
        }
    }
    std::unique_lock lock(mutex_);
    FrameId frame_id = page_table_.Find(id);
    while (frame_id.IsValid() && frames_[frame_id.Value()].loading)
    {
        // Another thread is reading it: wait, then look again (the read may have failed).
        loaded_.wait(lock);
        frame_id = page_table_.Find(id);
    }
    if (frame_id.IsValid())
    {
        if (read_file)
        {
            ++stats_.hits;
        }
        else
        {
            std::ranges::fill(FrameData(frame_id), std::byte{0});
        }
        return Pin<kAccess>(frame_id, id);
    }
    MAPSQL_ASSIGN_OR_RETURN(frame_id, TakeFrame());
    Frame &frame = frames_[frame_id.Value()];
    frame.page = id;
    page_table_.Insert(id, frame_id);
    if (!read_file)
    {
        std::ranges::fill(FrameData(frame_id), std::byte{0});
        return Pin<kAccess>(frame_id, id);
    }
    // Read without the mutex, the frame pinned so that it stays and marked so that others wait.
    ++stats_.misses;
    frame.loading = true;
    frame.pins.fetch_add(1);
    lock.unlock();
    const Status status = file_.ReadPage(id, FrameData(frame_id));
    lock.lock();
    frame.loading = false;
    frame.pins.fetch_sub(1);
    loaded_.notify_all();
    if (!status.IsOk())
    {
        page_table_.Erase(id);
        frame.Clear();
        empty_frames_.push_back(frame_id);
        return status;
    }
    return Pin<kAccess>(frame_id, id);
}

void BufferPool::SetShared(bool shared) noexcept
{
    shared_ = shared;
    stats_.hits += shared_hits_.exchange(0);
}

Result<FrameId> BufferPool::TakeFrame()
{
    if (!empty_frames_.empty())
    {
        const FrameId id = empty_frames_.back();
        empty_frames_.pop_back();
        if (memory_[id.Value()] == nullptr)
        {
            memory_[id.Value()] = std::make_unique<std::byte[]>(page_size_);
        }
        return id;
    }
    // Two sweeps are enough: the first clears every unpinned frame's second-chance bit.
    for (std::size_t step = 0; step < 2 * frames_.size(); ++step)
    {
        const FrameId id(static_cast<std::uint32_t>(hand_));
        hand_ = (hand_ + 1) % frames_.size();
        Frame &frame = frames_[id.Value()];
        if (frame.pins > 0)
        {
            continue;
        }
        if (frame.referenced)
        {
            frame.referenced = false;
            continue;
        }
        if (frame.dirty)
        {
            MAPSQL_RETURN_IF_ERROR(WriteBack(id));
        }
        page_table_.Erase(frame.page);
        frame.Clear();
        ++stats_.evictions;
        return id;
    }
    return Status(ErrorCode::kResourceExhausted, "every page in the cache is in use (" +
                                                     std::to_string(frames_.size()) +
                                                     " pages); the operation needs a bigger cache");
}

Status BufferPool::WriteBack(FrameId id)
{
    Frame &frame = frames_[id.Value()];
    MAPSQL_RETURN_IF_ERROR(file_.WritePage(frame.page, FrameData(id)));
    frame.dirty = false;
    ++stats_.writes;
    return Status::Ok();
}

Status BufferPool::FlushAll()
{
    for (std::size_t i = 0; i < frames_.size(); ++i)
    {
        if (frames_[i].page.IsValid() && frames_[i].dirty)
        {
            MAPSQL_RETURN_IF_ERROR(WriteBack(FrameId(static_cast<std::uint32_t>(i))));
        }
    }
    return Status::Ok();
}

Status BufferPool::Flush(PageId id)
{
    const FrameId frame = page_table_.Find(id);
    if (!frame.IsValid() || !frames_[frame.Value()].dirty)
    {
        return Status::Ok();
    }
    assert(!frames_[frame.Value()].writer && "a page is written back while being changed");
    return WriteBack(frame);
}

void BufferPool::NoteDirty(FrameId id) noexcept
{
    if (dirty_frames_.size() == dirty_frames_.capacity())
    {
        std::erase_if(dirty_frames_, [&](FrameId frame) { return !frames_[frame.Value()].dirty; });
        std::sort(dirty_frames_.begin(), dirty_frames_.end());
        dirty_frames_.erase(std::unique(dirty_frames_.begin(), dirty_frames_.end()),
                            dirty_frames_.end());
    }
    dirty_frames_.push_back(id); // at most every frame is listed after the cut: room is left
}

std::vector<PageId> BufferPool::DirtyPages() const
{
    std::vector<PageId> pages;
    std::vector<FrameId> still;
    for (const FrameId id : dirty_frames_)
    {
        const Frame &frame = frames_[id.Value()];
        if (frame.page.IsValid() && frame.dirty)
        {
            pages.push_back(frame.page);
            still.push_back(id);
        }
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    std::sort(still.begin(), still.end());
    still.erase(std::unique(still.begin(), still.end()), still.end());
    dirty_frames_.assign(still.begin(), still.end());
    return pages;
}

bool BufferPool::IsDirty(PageId id) const
{
    const FrameId frame = page_table_.Find(id);
    return frame.IsValid() && frames_[frame.Value()].dirty;
}

void BufferPool::Discard(PageId id)
{
    const FrameId frame = page_table_.Find(id);
    if (!frame.IsValid())
    {
        return;
    }
    assert(frames_[frame.Value()].pins == 0 && "a page is discarded while in use");
    page_table_.Erase(id);
    frames_[frame.Value()].Clear();
    empty_frames_.push_back(frame);
}

void BufferPool::DiscardAll()
{
    for (const Frame &frame : frames_)
    {
        if (frame.page.IsValid())
        {
            Discard(frame.page);
        }
    }
}

std::size_t BufferPool::PinnedFrameCount() const noexcept
{
    return static_cast<std::size_t>(
        std::ranges::count_if(frames_, [](const Frame &frame) { return frame.pins > 0; }));
}

void BufferPool::Unpin(FrameId id) noexcept
{
    // No lock even while shared: only a writer, which is alone, clears `writer`, and eviction
    // looks at pins under the exclusive lock, so a page unpinned meanwhile just waits a sweep.
    // `writer` is read while the pin still keeps the frame from being emptied.
    Frame &frame = frames_[id.Value()];
    assert(frame.pins > 0);
    const bool writer = frame.writer;
    if (frame.pins.fetch_sub(1) == 1 && writer)
    {
        frame.writer = false;
    }
}

std::span<std::byte> BufferPool::FrameData(FrameId id) noexcept
{
    return {memory_[id.Value()].get(), page_size_};
}

} // namespace mapsql
