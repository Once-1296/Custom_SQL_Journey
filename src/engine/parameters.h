#pragma once

// The parameters of a prepared statement (`?`, `?3`, `:name`; docs/reference/lexical-structure.md),
// numbered as SQLite numbers them, so habits from SQLite drivers carry over:
// - `?N` is parameter N;
// - `?` is one more than the largest number so far;
// - `:name` gets the next number the first time it appears, and the same number after that.
// A parameter that isn't given a value is NULL.

#include "common/status.h"
#include "parser/syntax_tree.h"
#include "types/value.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

inline constexpr std::uint32_t kMaxParameters = 65535;

struct StatementParameters
{
    // The number of each parameter, by the offset of its token in the statement's text.
    std::map<std::uint32_t, std::uint32_t> number_at;
    // For each number (from 1, at index number - 1): its name with the colon (":region"), or
    // empty for a positional parameter.
    std::vector<std::string> names;
    // The values, by number (index number - 1); missing ones are NULL.
    std::vector<Value> values;

    std::uint32_t Count() const noexcept { return static_cast<std::uint32_t>(names.size()); }
    // The number of the parameter named ":name", or 0.
    std::uint32_t Find(std::string_view name) const noexcept;
    // The value of the parameter whose token starts at `offset`, or nullptr if there is none.
    const Value *At(std::uint32_t offset) const noexcept;
};

// Numbers the parameters of a statement (the tokens of a parsed statement node).
// kSyntaxError for a number out of range (?0, ?65536).
Result<StatementParameters> NumberParameters(const SyntaxNode *statement);

} // namespace mapsql
