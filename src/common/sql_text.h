#pragma once

#include <string>
#include <string_view>

namespace mapsql
{

// SQL's white space: space, tab, newline, carriage return, form feed and vertical tab.
bool IsSqlSpace(char c) noexcept;
// `text` without SQL white space at either end.
std::string_view TrimSpace(std::string_view text) noexcept;
// Whether two names are equal ignoring ASCII case.
bool EqualsIgnoringCase(std::string_view a, std::string_view b) noexcept;

// `text` as an SQL string literal: it's -> 'it''s'.
std::string QuoteSqlString(std::string_view text);

// A piece of user data for an error message: the SQL string literal in backticks, shortened to
// its first 40 characters when it is longer: `'2026-02-30'`, `'a very long text...'`.
std::string TextForMessage(std::string_view text);

} // namespace mapsql
