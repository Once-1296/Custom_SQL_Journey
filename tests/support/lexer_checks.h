#pragma once

#include "parser/lexer.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace mapsql::test
{

// Checks the promises Lex() makes for any input: the tokens follow each other without gaps or
// overlaps, rebuild the source byte for byte, and end with a single empty kEndOfInput token;
// every diagnostic is non-empty, lies inside one token, and comes in source order.
inline testing::AssertionResult KeepsLexerPromises(std::string_view source,
                                                   const LexedSource &lexed)
{
    const auto &tokens = lexed.tokens;
    if (tokens.empty() || tokens.back().kind != TokenKind::kEndOfInput)
    {
        return testing::AssertionFailure() << "the last token is not the end of input";
    }
    std::size_t offset = 0;
    std::string rebuilt;
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        const Token &token = tokens[i];
        const bool last = i + 1 == tokens.size();
        if (token.span.offset != offset)
        {
            return testing::AssertionFailure() << "token " << i << " starts at byte "
                                               << token.span.offset << ", not " << offset;
        }
        if (token.span.End() > source.size())
        {
            return testing::AssertionFailure() << "token " << i << " runs past the end";
        }
        if (!last && (token.kind == TokenKind::kEndOfInput || token.span.length == 0))
        {
            return testing::AssertionFailure() << "token " << i << " is empty or ends early";
        }
        if (last && token.span.length != 0)
        {
            return testing::AssertionFailure() << "the end-of-input token is not empty";
        }
        rebuilt += token.Text(source);
        offset = token.span.End();
    }
    if (rebuilt != source)
    {
        return testing::AssertionFailure() << "the tokens don't rebuild the source";
    }

    for (std::size_t i = 0; i < lexed.diagnostics.size(); ++i)
    {
        const SourceSpan &span = lexed.diagnostics[i].span;
        if (i > 0 && span.offset < lexed.diagnostics[i - 1].span.offset)
        {
            return testing::AssertionFailure() << "diagnostic " << i << " is out of order";
        }
        if (span.length == 0)
        {
            return testing::AssertionFailure() << "diagnostic " << i << " points at nothing";
        }
        bool inside_a_token = false;
        for (const Token &token : tokens)
        {
            if (span.offset >= token.span.offset && span.End() <= token.span.End())
            {
                inside_a_token = true;
                break;
            }
        }
        if (!inside_a_token)
        {
            return testing::AssertionFailure()
                   << "diagnostic " << i << " (\"" << lexed.diagnostics[i].message
                   << "\") is not inside a single token";
        }
    }
    return testing::AssertionSuccess();
}

} // namespace mapsql::test
