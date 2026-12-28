#pragma once

#include "common/strong_id.h"
#include "storage/page.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mapsql
{

struct FrameIdTag
{
};
// A slot in the buffer pool's memory that holds one page.
using FrameId = StrongId<FrameIdTag>;

// The buffer pool's map from page number to frame. A std::unordered_map was a heap node per page,
// so every lookup chased a pointer and every miss allocated; this is one array of
// (page, frame) pairs, at least twice as many slots as there are frames, searched by linear
// probing from a Fibonacci hash of the page number. It never grows, since the pool never holds
// more pages than frames, and erasing moves later entries of the same run back into the gap, so
// there are no tombstones to slow searches down. Page 0 never goes through the pool, so 0 marks
// an empty slot.
class PageTable
{
public:
    explicit PageTable(std::size_t frames)
    {
        std::size_t slots = 16;
        shift_ = 60;
        while (slots < 2 * frames)
        {
            slots *= 2;
            --shift_;
        }
        slots_.resize(slots);
        mask_ = slots - 1;
    }

    // The page's frame, or an invalid FrameId when it isn't cached.
    FrameId Find(PageId page) const noexcept
    {
        const std::uint32_t key = page.Value();
        if (key == kEmpty)
        {
            return FrameId(); // the header page is never cached, though callers may ask
        }
        for (std::size_t i = Home(key);; i = (i + 1) & mask_)
        {
            const Slot &slot = slots_[i];
            if (slot.page == key)
            {
                return FrameId(slot.frame);
            }
            if (slot.page == kEmpty)
            {
                return FrameId();
            }
        }
    }
    bool Contains(PageId page) const noexcept { return Find(page).IsValid(); }

    // `page` must not be in the table.
    void Insert(PageId page, FrameId frame) noexcept
    {
        assert(page.IsValid() && page.Value() != kEmpty && !Contains(page));
        assert(size_ < slots_.size() / 2 && "more pages than frames");
        std::size_t i = Home(page.Value());
        while (slots_[i].page != kEmpty)
        {
            i = (i + 1) & mask_;
        }
        slots_[i] = Slot{page.Value(), frame.Value()};
        ++size_;
    }

    // Does nothing when `page` isn't in the table.
    void Erase(PageId page) noexcept
    {
        const std::uint32_t key = page.Value();
        if (key == kEmpty)
        {
            return;
        }
        std::size_t i = Home(key);
        while (slots_[i].page != key)
        {
            if (slots_[i].page == kEmpty)
            {
                return;
            }
            i = (i + 1) & mask_;
        }
        // Backward-shift deletion: an entry after the gap moves into it when the gap lies on its
        // probe path (between its home slot and where it sits), until an empty slot ends the run.
        std::size_t gap = i;
        for (std::size_t j = (gap + 1) & mask_; slots_[j].page != kEmpty; j = (j + 1) & mask_)
        {
            const std::size_t home = Home(slots_[j].page);
            if (((j - home) & mask_) >= ((j - gap) & mask_))
            {
                slots_[gap] = slots_[j];
                gap = j;
            }
        }
        slots_[gap] = Slot{};
        --size_;
    }

    std::size_t Size() const noexcept { return size_; }
    bool Empty() const noexcept { return size_ == 0; }

private:
    static constexpr std::uint32_t kEmpty = 0;

    struct Slot
    {
        std::uint32_t page = kEmpty;
        std::uint32_t frame = 0;
    };

    std::size_t Home(std::uint32_t page) const noexcept
    {
        return static_cast<std::size_t>((page * 0x9E3779B97F4A7C15ull) >> shift_) & mask_;
    }

    std::vector<Slot> slots_;
    std::size_t mask_ = 0;
    int shift_ = 64;
    std::size_t size_ = 0;
};

} // namespace mapsql
