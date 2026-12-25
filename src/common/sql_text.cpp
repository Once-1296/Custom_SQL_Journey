#include "common/sql_text.h"

#include "common/utf8.h"

namespace mapsql
{

bool IsSqlSpace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

std::string_view TrimSpace(std::string_view text) noexcept
{
    while (!text.empty() && IsSqlSpace(text.front()))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && IsSqlSpace(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

bool EqualsIgnoringCase(std::string_view a, std::string_view b) noexcept
{
    const auto lower = [](char c)
    { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (lower(a[i]) != lower(b[i]))
        {
            return false;
        }
    }
    return true;
}

std::string QuoteSqlString(std::string_view text)
{
    std::string out = "'";
    for (const char c : text)
    {
        out += c;
        if (c == '\'')
        {
            out += '\'';
        }
    }
    return out + "'";
}

std::string TextForMessage(std::string_view text)
{
    constexpr std::size_t kMaxCharacters = 40;
    std::size_t end = 0;
    std::size_t characters = 0;
    while (end < text.size() && characters < kMaxCharacters)
    {
        end += DecodeUtf8(text, end).length;
        ++characters;
    }
    if (end >= text.size())
    {
        return "`" + QuoteSqlString(text) + "`";
    }
    std::string shortened = QuoteSqlString(text.substr(0, end));
    shortened.insert(shortened.size() - 1, "...");
    return "`" + shortened + "`";
}

} // namespace mapsql
