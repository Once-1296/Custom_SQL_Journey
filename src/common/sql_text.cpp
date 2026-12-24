#include "common/sql_text.h"

#include "common/utf8.h"

namespace mapsql
{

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
