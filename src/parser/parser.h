#pragma once

#include "common/status.h"
#include "parser/syntax_tree.h"

#include <string_view>

namespace mapsql
{

// How deeply expressions, queries and blocks may nest. Deeper text gets one error, and the rest
// of it lands unparsed in an error node; the limit keeps the recursive parser off the stack's edge.
inline constexpr int kMaxNestingDepth = 200;

// Parses a script: any number of statements, as defined in docs/reference/statements.md. Syntax
// errors don't stop the parser: each one becomes a diagnostic, the parser recovers and carries
// on, and the tree still covers every byte of the text. The tree's diagnostics hold the lexer's
// problems too. Fails only for a text of 4 GiB or more.
Result<SyntaxTree> ParseScript(std::string_view source);

// Parses a single expression (docs/reference/expressions.md); the root node holds it.
Result<SyntaxTree> ParseExpression(std::string_view source);

} // namespace mapsql
