#pragma once

// Bytes waiting to be handled: what arrived from a connection and isn't a whole message yet, or
// what is waiting to be sent. Bytes go in at the back and are taken from the front.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mapsql
{

class ByteQueue
{
public:
    void Append(std::span<const std::uint8_t> bytes)
    {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }
    // The bytes not taken yet.
    std::span<const std::uint8_t> Data() const noexcept
    {
        return std::span(bytes_).subspan(start_);
    }
    std::size_t Size() const noexcept { return bytes_.size() - start_; }
    bool Empty() const noexcept { return Size() == 0; }

    // Takes `count` bytes (at most Size()) from the front.
    void Consume(std::size_t count)
    {
        start_ += count;
        if (start_ == bytes_.size())
        {
            bytes_.clear();
            start_ = 0;
        }
        else if (start_ > 65536 && start_ > bytes_.size() / 2)
        {
            // Move the rest to the front once more than half is taken, so memory doesn't grow.
            bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(start_));
            start_ = 0;
        }
    }

    // Where new bytes can be written directly: Append's alternative for large writes.
    std::vector<std::uint8_t> &Back() noexcept { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_;
    std::size_t start_ = 0;
};

} // namespace mapsql
