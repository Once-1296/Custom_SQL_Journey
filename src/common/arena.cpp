#include "common/arena.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>

namespace mapsql
{

Arena::Arena(std::size_t block_size) noexcept : block_size_(block_size)
{
    assert(block_size > 0 && "an arena needs a non-zero block size");
}

Arena::Arena(Arena &&other) noexcept
    : block_size_(other.block_size_), blocks_(std::move(other.blocks_)),
      cursor_(std::exchange(other.cursor_, nullptr)),
      remaining_(std::exchange(other.remaining_, 0)),
      bytes_allocated_(std::exchange(other.bytes_allocated_, 0))
{
    other.blocks_.clear(); // a moved-from vector is only "valid but unspecified"
}

Arena &Arena::operator=(Arena &&other) noexcept
{
    if (this != &other)
    {
        block_size_ = other.block_size_;
        blocks_ = std::move(other.blocks_);
        other.blocks_.clear();
        cursor_ = std::exchange(other.cursor_, nullptr);
        remaining_ = std::exchange(other.remaining_, 0);
        bytes_allocated_ = std::exchange(other.bytes_allocated_, 0);
    }
    return *this;
}

void *Arena::Allocate(std::size_t size, std::size_t alignment)
{
    assert(std::has_single_bit(alignment) && "alignment must be a power of two");
    size = std::max<std::size_t>(size, 1); // zero-byte requests still get distinct addresses
    if (size > std::numeric_limits<std::size_t>::max() - alignment)
    {
        throw std::bad_alloc();
    }

    void *memory = TryAllocateFromCurrentBlock(size, alignment);
    if (memory == nullptr)
    {
        // Enough room for `size` bytes wherever the alignment padding ends up.
        const std::size_t needed = size + alignment - 1;
        if (needed > block_size_)
        {
            // A large request gets a block of its own, so the current block keeps serving the
            // small requests that make up most of an arena's traffic.
            void *block = NewBlock(needed);
            std::size_t space = needed;
            memory = std::align(alignment, size, block, space);
        }
        else
        {
            cursor_ = NewBlock(block_size_);
            remaining_ = block_size_;
            memory = TryAllocateFromCurrentBlock(size, alignment);
        }
        assert(memory != nullptr && "a fresh block always has room");
    }
    bytes_allocated_ += size;
    return memory;
}

std::string_view Arena::CopyString(std::string_view text)
{
    if (text.empty())
    {
        return ""; // a static, '\0'-terminated empty string
    }
    auto *copy = static_cast<char *>(Allocate(text.size() + 1, alignof(char)));
    std::memcpy(copy, text.data(), text.size());
    copy[text.size()] = '\0';
    return {copy, text.size()};
}

void Arena::Reset() noexcept
{
    blocks_.clear();
    cursor_ = nullptr;
    remaining_ = 0;
    bytes_allocated_ = 0;
}

void *Arena::TryAllocateFromCurrentBlock(std::size_t size, std::size_t alignment) noexcept
{
    void *memory = cursor_;
    std::size_t space = remaining_;
    if (memory == nullptr || std::align(alignment, size, memory, space) == nullptr)
    {
        return nullptr;
    }
    // std::align moved `memory` to the aligned address and took the padding out of `space`.
    cursor_ = static_cast<std::byte *>(memory) + size;
    remaining_ = space - size;
    return memory;
}

std::byte *Arena::NewBlock(std::size_t size)
{
    // Not zeroed: every byte handed out is written by its user first, and zeroing a fresh 64 KiB
    // block for each parse showed up in profiles.
    blocks_.push_back(std::make_unique_for_overwrite<std::byte[]>(size));
    return blocks_.back().get();
}

} // namespace mapsql
