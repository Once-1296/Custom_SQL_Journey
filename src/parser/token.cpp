#include "parser/token.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <ostream>

namespace mapsql
{
namespace
{

struct KeywordEntry
{
    std::string_view spelling;
    TokenKind kind;
};

constexpr KeywordEntry kKeywords[] = {
#define MAPSQL_KEYWORD(name, spelling) {spelling, TokenKind::kKw##name},
#include "parser/token_kinds.def"
};

constexpr bool KeywordsAreSorted()
{
    return std::is_sorted(std::begin(kKeywords), std::end(kKeywords),
                          [](const KeywordEntry &a, const KeywordEntry &b)
                          { return a.spelling < b.spelling; });
}
static_assert(KeywordsAreSorted(), "keep the keywords in token_kinds.def in alphabetical order");

constexpr std::size_t LongestKeyword()
{
    std::size_t longest = 0;
    for (const KeywordEntry &entry : kKeywords)
    {
        longest = std::max(longest, entry.spelling.size());
    }
    return longest;
}

char ToAsciiUpper(char c) noexcept
{
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

char ToAsciiLower(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

int HexValue(char c) noexcept
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

// The text between the quotes of a string or quoted name, reading a doubled quote as one. A
// missing closing quote (an unterminated literal) is tolerated.
std::string Unquote(std::string_view text, char quote)
{
    std::string value;
    for (std::size_t i = 1; i < text.size(); ++i)
    {
        if (text[i] == quote)
        {
            if (i + 1 >= text.size() || text[i + 1] != quote)
            {
                break; // the closing quote
            }
            ++i; // a doubled quote stands for one
        }
        value += text[i];
    }
    return value;
}

} // namespace

std::string_view TokenKindName(TokenKind kind) noexcept
{
    switch (kind)
    {
#define MAPSQL_TOKEN(name, display)                                                                \
    case TokenKind::k##name:                                                                       \
        return display;
#include "parser/token_kinds.def"
    }
    return "unknown";
}

std::ostream &operator<<(std::ostream &out, TokenKind kind)
{
    return out << TokenKindName(kind);
}

std::ostream &operator<<(std::ostream &out, const Token &token)
{
    return out << token.kind << '@' << token.span.offset << '+' << token.span.length;
}

bool IsTrivia(TokenKind kind) noexcept
{
    return kind == TokenKind::kWhitespace || kind == TokenKind::kLineComment ||
           kind == TokenKind::kBlockComment;
}

bool IsPunctuator(TokenKind kind) noexcept
{
    switch (kind)
    {
#define MAPSQL_PUNCTUATOR(name, spelling) case TokenKind::k##name:
#include "parser/token_kinds.def"
        return true;
    default:
        return false;
    }
}

bool IsKeyword(TokenKind kind) noexcept
{
    switch (kind)
    {
#define MAPSQL_KEYWORD(name, spelling) case TokenKind::kKw##name:
#include "parser/token_kinds.def"
        return true;
    default:
        return false;
    }
}

std::optional<TokenKind> LookupKeyword(std::string_view word) noexcept
{
    constexpr std::size_t kLongest = LongestKeyword();
    if (word.empty() || word.size() > kLongest)
    {
        return std::nullopt;
    }
    char upper[kLongest];
    std::transform(word.begin(), word.end(), upper, ToAsciiUpper);
    const std::string_view key(upper, word.size());
    const auto *found = std::lower_bound(std::begin(kKeywords), std::end(kKeywords), key,
                                         [](const KeywordEntry &entry, std::string_view k)
                                         { return entry.spelling < k; });
    if (found != std::end(kKeywords) && found->spelling == key)
    {
        return found->kind;
    }
    return std::nullopt;
}

std::string FoldName(std::string_view text)
{
    std::string folded(text);
    std::transform(folded.begin(), folded.end(), folded.begin(), ToAsciiLower);
    return folded;
}

std::string UnquoteName(std::string_view text)
{
    return Unquote(text, '"');
}

std::string UnquoteString(std::string_view text)
{
    return Unquote(text, '\'');
}

std::string DecodeBlob(std::string_view text)
{
    std::string bytes;
    int high = -1; // the first digit of a pair, while waiting for the second
    for (std::size_t i = 2; i < text.size() && text[i] != '\''; ++i) // skip X'
    {
        const int digit = HexValue(text[i]);
        if (digit < 0)
        {
            continue;
        }
        if (high < 0)
        {
            high = digit;
        }
        else
        {
            bytes += static_cast<char>(high * 16 + digit);
            high = -1;
        }
    }
    return bytes;
}

} // namespace mapsql
