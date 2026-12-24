#pragma once

#include "common/source_text.h"

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

namespace mapsql
{

// Every kind of token; the list lives in token_kinds.def. Keywords are kKwSelect, kKwFrom, ...
enum class TokenKind : std::uint8_t
{
#define MAPSQL_TOKEN(name, display) k##name,
#include "parser/token_kinds.def"
};

inline constexpr int kTokenKindCount = static_cast<int>(TokenKind::kEndOfInput) + 1;

// How tests and debug output name a kind: "name", "<=", "SELECT", ...
std::string_view TokenKindName(TokenKind kind) noexcept;

// Whitespace and comments, which tools keep and the parser skips.
bool IsTrivia(TokenKind kind) noexcept;
bool IsPunctuator(TokenKind kind) noexcept;
bool IsKeyword(TokenKind kind) noexcept;

// The reserved keyword spelled by `word` in any letter case, if it is one.
std::optional<TokenKind> LookupKeyword(std::string_view word) noexcept;

// A token: its kind and where it is in the source.
struct Token
{
    TokenKind kind = TokenKind::kEndOfInput;
    SourceSpan span;

    std::string_view Text(std::string_view source) const
    {
        return source.substr(span.offset, span.length);
    }
    bool operator==(const Token &) const = default;
};

// Print a kind by its name, and a token as kind@offset+length, e.g. "SELECT@0+6".
std::ostream &operator<<(std::ostream &out, TokenKind kind);
std::ostream &operator<<(std::ostream &out, const Token &token);

// The values that tokens stand for. Each function takes the text of a well-formed token of the
// right kind; for a malformed token (which always comes with a diagnostic) it does its best.

// An unquoted name folded to lowercase: Users -> users.
std::string FoldName(std::string_view text);
// The name a quoted name stands for: "say ""hi""" -> say "hi".
std::string UnquoteName(std::string_view text);
// The value of a string literal: 'it''s' -> it's.
std::string UnquoteString(std::string_view text);
// The bytes of a blob literal: X'CAFE' -> the two bytes CA FE.
std::string DecodeBlob(std::string_view text);

} // namespace mapsql
