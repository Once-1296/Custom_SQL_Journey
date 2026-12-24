#pragma once

#include <cstddef>
#include <memory>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace mapsql
{

// A bump allocator for many small objects that share one lifetime, such as syntax tree nodes.
// Allocating is a pointer increment; everything is freed at once when the arena is destroyed or
// Reset(). The arena never runs destructors, so it only creates trivially destructible types.
// Not thread-safe.
class Arena
{
public:
    static constexpr std::size_t kDefaultBlockSize = std::size_t{64} * 1024;

    // Memory is reserved in blocks of `block_size` bytes; larger requests get a block of their
    // own. `block_size` must not be zero.
    explicit Arena(std::size_t block_size = kDefaultBlockSize) noexcept;

    Arena(const Arena &) = delete;
    Arena &operator=(const Arena &) = delete;
    // The memory moves with the arena: pointers it handed out stay valid. The moved-from arena is
    // left empty and usable.
    Arena(Arena &&other) noexcept;
    Arena &operator=(Arena &&other) noexcept;
    ~Arena() = default;

    // Returns `size` bytes aligned to `alignment`, which must be a power of two. The memory is
    // valid until the arena is destroyed or reset. Distinct calls never return overlapping
    // memory, even for a size of zero. Throws std::bad_alloc when out of memory.
    [[nodiscard]] void *Allocate(std::size_t size,
                                 std::size_t alignment = alignof(std::max_align_t));

    // Constructs a T in the arena.
    template <typename T, typename... Args>
        requires std::is_trivially_destructible_v<T>
    [[nodiscard]] T *Create(Args &&...args)
    {
        return ::new (Allocate(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
    }

    // Copies `text` into the arena and returns a view of the copy. The copy is followed by a
    // '\0', so data() is also a C string.
    [[nodiscard]] std::string_view CopyString(std::string_view text);

    // Frees everything at once. Every pointer the arena handed out becomes invalid.
    void Reset() noexcept;

    // The total number of bytes handed out since construction or the last Reset().
    std::size_t BytesAllocated() const noexcept { return bytes_allocated_; }

private:
    // Carves `size` bytes from the current block, or returns null if they don't fit.
    void *TryAllocateFromCurrentBlock(std::size_t size, std::size_t alignment) noexcept;
    std::byte *NewBlock(std::size_t size);

    std::size_t block_size_;
    std::vector<std::unique_ptr<std::byte[]>> blocks_;
    std::byte *cursor_ = nullptr; // the next free byte of the current block
    std::size_t remaining_ = 0;   // free bytes from cursor_ to the end of the current block
    std::size_t bytes_allocated_ = 0;
};

} // namespace mapsql
