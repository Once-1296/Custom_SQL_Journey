#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <ostream>
#include <type_traits>

namespace mapsql
{

// A type-safe integer ID. Each Tag makes a distinct type, so a PageId can't be passed where a
// FrameId is expected even though both are 32-bit integers:
//
//     struct PageIdTag {};
//     using PageId = StrongId<PageIdTag>;
//
// The largest Rep value is reserved as the invalid ID, which is also the default. A StrongId is
// exactly as big as Rep and trivially copyable, so it can be stored in pages as-is.
template <typename Tag, typename Rep = std::uint32_t>
class StrongId
{
    static_assert(std::is_integral_v<Rep> && std::is_unsigned_v<Rep>,
                  "a StrongId is represented by an unsigned integer");

public:
    using RepType = Rep;
    static constexpr Rep kInvalidValue = std::numeric_limits<Rep>::max();

    // The invalid ID.
    constexpr StrongId() noexcept = default;
    constexpr explicit StrongId(Rep value) noexcept : value_(value) {}

    static constexpr StrongId Invalid() noexcept { return StrongId(); }

    constexpr Rep Value() const noexcept { return value_; }
    constexpr bool IsValid() const noexcept { return value_ != kInvalidValue; }

    constexpr bool operator==(const StrongId &) const noexcept = default;
    constexpr auto operator<=>(const StrongId &) const noexcept = default;

private:
    Rep value_ = kInvalidValue;
};

// Prints the number, or "invalid".
template <typename Tag, typename Rep>
std::ostream &operator<<(std::ostream &out, StrongId<Tag, Rep> id)
{
    if (!id.IsValid())
    {
        return out << "invalid";
    }
    return out << +id.Value(); // unary + prints an 8-bit Rep as a number, not a character
}

} // namespace mapsql

namespace std
{

template <typename Tag, typename Rep>
struct hash<mapsql::StrongId<Tag, Rep>>
{
    std::size_t operator()(mapsql::StrongId<Tag, Rep> id) const noexcept
    {
        return std::hash<Rep>{}(id.Value());
    }
};

} // namespace std
