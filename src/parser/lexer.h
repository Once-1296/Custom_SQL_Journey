#pragma once

#include "common/diagnostic.h"
#include "common/status.h"
#include "parser/token.h"

#include <cstddef>
#include <string_view>
#include <vector>

namespace mapsql
{

// The longest a name may be, in bytes (docs/reference/lexical-structure.md#names).
inline constexpr std::size_t kMaxNameBytes = 255;

// What the lexer makes of a source text.
struct LexedSource
{
    // Every token in order, trivia included, ending with one empty kEndOfInput token. The tokens
    // cover the source exactly: joining their texts gives back the source, byte for byte.
    std::vector<Token> tokens;
    // The problems found, in source order. Each one lies inside a single token.
    std::vector<Diagnostic> diagnostics;
};

// Splits `source` into tokens, following docs/reference/lexical-structure.md. Bad input never
// stops the lexer: each problem becomes a diagnostic, and lexing carries on. The one failure is a
// source of 4 GiB or more, which token offsets can't address (ErrorCode::kInvalidArgument).
Result<LexedSource> Lex(std::string_view source);

} // namespace mapsql
