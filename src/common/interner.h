#pragma once

#include "common/arena.h"
#include "common/strong_id.h"

#include <cstddef>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mapsql
{

struct SymbolTag
{
};
// An interned string: a small integer that stands for one distinct string in an Interner.
using Symbol = StrongId<SymbolTag>;

// Stores each distinct string once and hands out a Symbol for it, so names can be compared,
// hashed and stored as integers.
//
// Symbols are dense: the n-th distinct string gets value n - 1, so symbols can index arrays.
// Interning is case-sensitive; SQL's case rules are applied before a name is interned.
// Not thread-safe.
class Interner
{
public:
    Interner() = default;
    Interner(const Interner &) = delete;
    Interner &operator=(const Interner &) = delete;
    // Symbols and looked-up text stay valid when an interner is moved.
    Interner(Interner &&) noexcept = default;
    Interner &operator=(Interner &&) noexcept = default;
    ~Interner() = default;

    // Returns the symbol for `text`, adding the text if it hasn't been seen before.
    Symbol Intern(std::string_view text);

    // Returns the symbol for `text` if it was interned before. Never adds anything.
    [[nodiscard]] std::optional<Symbol> Find(std::string_view text) const;

    // The text of a symbol from this interner. The view stays valid as long as the interner does,
    // and is followed by a '\0', so data() can be handed to C APIs.
    [[nodiscard]] std::string_view Lookup(Symbol symbol) const;

    // The number of distinct strings interned.
    std::size_t Size() const noexcept { return strings_.size(); }

private:
    Arena arena_;                                          // owns the text
    std::vector<std::string_view> strings_;                // indexed by Symbol::Value()
    std::unordered_map<std::string_view, Symbol> symbols_; // keys point into arena_
};

} // namespace mapsql
