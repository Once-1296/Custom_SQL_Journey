#pragma once

// LLVM-style RTTI: isa<>, cast<> and dyn_cast<> for class hierarchies that carry their own type
// tag, since MapSQL builds without C++ RTTI (-fno-rtti).
//
// A hierarchy opts in by storing a Kind tag in its base class and giving each derived class
//
//     static bool classof(const Base *node) { return node->GetKind() == Kind::kDerived; }
//
// A class that has subclasses of its own accepts all of their kinds, typically as a range:
//
//     return node->GetKind() >= Kind::kFirstStatement && node->GetKind() <= Kind::kLastStatement;

#include <cassert>
#include <memory>
#include <type_traits>

namespace mapsql
{

namespace internal
{

template <typename To, typename From>
bool IsaImpl(const From *value) noexcept
{
    if constexpr (std::is_base_of_v<To, From>)
    {
        return true; // every From is a To, so no classof() is needed
    }
    else
    {
        return To::classof(value);
    }
}

// To, made const when From is const, so a cast never silently drops constness.
template <typename To, typename From>
using CopyConst = std::conditional_t<std::is_const_v<From>, const To, To>;

} // namespace internal

// True if `value` is one of the To types. Pointers must not be null (see isa_and_present).
template <typename... To, typename From>
[[nodiscard]] bool isa(const From *value) noexcept
{
    static_assert(sizeof...(To) > 0, "isa<> needs at least one type to test for");
    assert(value != nullptr && "isa<> used on a null pointer");
    return (internal::IsaImpl<To>(value) || ...);
}

template <typename... To, typename From>
    requires(!std::is_pointer_v<From>)
[[nodiscard]] bool isa(const From &value) noexcept
{
    return isa<To...>(std::addressof(value));
}

// Like isa<>, but a null pointer is simply not any type.
template <typename... To, typename From>
[[nodiscard]] bool isa_and_present(const From *value) noexcept
{
    return value != nullptr && isa<To...>(value);
}

// Converts to To, which the value must be. Use dyn_cast<> when it might not be.
template <typename To, typename From>
[[nodiscard]] internal::CopyConst<To, From> *cast(From *value) noexcept
{
    assert(isa<To>(value) && "cast<> to a type the value does not have");
    return static_cast<internal::CopyConst<To, From> *>(value);
}

template <typename To, typename From>
    requires(!std::is_pointer_v<From>)
[[nodiscard]] internal::CopyConst<To, From> &cast(From &value) noexcept
{
    assert(isa<To>(value) && "cast<> to a type the value does not have");
    return static_cast<internal::CopyConst<To, From> &>(value);
}

// Converts to To if the value is one, otherwise returns null. The pointer must not be null.
template <typename To, typename From>
[[nodiscard]] internal::CopyConst<To, From> *dyn_cast(From *value) noexcept
{
    return isa<To>(value) ? static_cast<internal::CopyConst<To, From> *>(value) : nullptr;
}

// Like dyn_cast<>, but also accepts a null pointer (and returns null for it).
template <typename To, typename From>
[[nodiscard]] internal::CopyConst<To, From> *dyn_cast_if_present(From *value) noexcept
{
    return value != nullptr ? dyn_cast<To>(value) : nullptr;
}

} // namespace mapsql
