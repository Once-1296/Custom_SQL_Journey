#include "common/interner.h"

#include <cassert>

namespace mapsql
{

Symbol Interner::Intern(std::string_view text)
{
    if (const auto found = symbols_.find(text); found != symbols_.end())
    {
        return found->second;
    }
    assert(strings_.size() < Symbol::kInvalidValue && "too many distinct strings for a Symbol");

    const std::string_view stored = arena_.CopyString(text);
    const Symbol symbol(static_cast<Symbol::RepType>(strings_.size()));
    strings_.push_back(stored);
    try
    {
        symbols_.emplace(stored, symbol);
    }
    catch (...)
    {
        strings_.pop_back(); // keep strings_ and symbols_ in step if the map runs out of memory
        throw;
    }
    return symbol;
}

std::optional<Symbol> Interner::Find(std::string_view text) const
{
    if (const auto found = symbols_.find(text); found != symbols_.end())
    {
        return found->second;
    }
    return std::nullopt;
}

std::string_view Interner::Lookup(Symbol symbol) const
{
    assert(symbol.IsValid() && symbol.Value() < strings_.size() &&
           "Lookup() of a symbol that this interner did not create");
    return strings_.at(symbol.Value()); // at(): defined behavior even in release builds
}

} // namespace mapsql
