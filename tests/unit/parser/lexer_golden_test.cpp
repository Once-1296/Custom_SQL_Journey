// Runs the readable lexer tests in tests/lexer/*.test; the format is described in
// tests/lexer/README.md. Each case becomes its own test, named <file>__<title>.

#include "common/source_text.h"
#include "common/utf8.h"
#include "parser/lexer.h"
#include "support/golden.h"
#include "support/lexer_checks.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>

namespace mapsql
{
namespace
{

using test::GoldenCase;
using test::ToHex;

// Makes token text visible on one line: line breaks, tabs, control characters, invalid UTF-8
// and space-like characters become escapes. In whitespace tokens a space is shown as "·".
std::string Visible(std::string_view text, bool whitespace_token)
{
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        const auto byte = static_cast<unsigned char>(text[i]);
        if (byte >= 0x80)
        {
            const Utf8Char character = DecodeUtf8(text, i);
            if (!character.valid)
            {
                out += "\\x" + ToHex(byte, 2);
            }
            else if (whitespace_token || IsNonAsciiSpace(character.code_point) ||
                     character.code_point < 0xA0)
            {
                out += "\\u{" + ToHex(character.code_point, 4) + "}";
            }
            else
            {
                out += text.substr(i, character.length);
            }
            i += character.length;
            continue;
        }
        switch (byte)
        {
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\v':
            out += "\\v";
            break;
        case ' ':
            out += whitespace_token ? "·" : " ";
            break;
        default:
            if (byte < 0x20 || byte == 0x7F)
            {
                out += "\\x" + ToHex(byte, 2);
            }
            else
            {
                out += static_cast<char>(byte);
            }
        }
        ++i;
    }
    return out;
}

// The value a token stands for, when it differs from its text.
std::optional<std::string> ValueOf(const Token &token, std::string_view text)
{
    std::string value;
    switch (token.kind)
    {
    case TokenKind::kName:
        value = FoldName(text);
        break;
    case TokenKind::kQuotedName:
        value = UnquoteName(text);
        break;
    case TokenKind::kString:
        value = UnquoteString(text);
        break;
    case TokenKind::kBlob:
        for (const char byte : DecodeBlob(text))
        {
            value += (value.empty() ? "" : " ") + ToHex(static_cast<unsigned char>(byte), 2);
        }
        break;
    case TokenKind::kParameter:
    case TokenKind::kNamedParameter:
        value = text.substr(1);
        break;
    default:
        return std::nullopt;
    }
    if (value == text || (token.kind == TokenKind::kParameter && value.empty()))
    {
        return std::nullopt;
    }
    return value.empty() ? "(empty)" : Visible(value, false);
}

std::size_t Width(std::string_view text)
{
    std::size_t width = 0;
    for (std::size_t i = 0; i < text.size(); i += DecodeUtf8(text, i).length)
    {
        ++width;
    }
    return width;
}

std::string PadTo(std::string text, std::size_t width)
{
    const std::size_t current = Width(text);
    text.append(current < width ? width - current : 1, ' ');
    return text;
}

std::string Render(std::string_view source, const LexedSource &lexed, bool show_whitespace)
{
    const LineIndex lines(source);
    std::string out;
    std::size_t next = 0; // the next diagnostic to print
    for (const Token &token : lexed.tokens)
    {
        if (token.kind == TokenKind::kEndOfInput)
        {
            break;
        }
        const bool has_problem = next < lexed.diagnostics.size() &&
                                 lexed.diagnostics[next].span.offset < token.span.End();
        if (show_whitespace || token.kind != TokenKind::kWhitespace)
        {
            const std::string_view text = token.Text(source);
            std::string line = PadTo(std::string(TokenKindName(token.kind)), 16);
            const std::string shown = Visible(text, token.kind == TokenKind::kWhitespace);
            const std::optional<std::string> value =
                has_problem ? std::nullopt : ValueOf(token, text);
            line += value ? PadTo(shown, 18) + "→ " + *value : shown;
            out += line + "\n";
        }
        while (next < lexed.diagnostics.size() &&
               lexed.diagnostics[next].span.offset < token.span.End())
        {
            const Diagnostic &diagnostic = lexed.diagnostics[next++];
            out +=
                "! " + test::DescribeSpan(lines, diagnostic.span) + " " + diagnostic.message + "\n";
        }
    }
    return out;
}

class LexerGoldenTest : public testing::TestWithParam<GoldenCase>
{
};

TEST_P(LexerGoldenTest, Tokens)
{
    const GoldenCase &golden = GetParam();
    const testing::ScopedTrace trace(golden.file.c_str(), golden.line, golden.title);
    ASSERT_EQ(golden.problem, "") << "the test case is malformed";
    const Result<LexedSource> lexed = Lex(golden.input);
    ASSERT_TRUE(lexed.IsOk()) << lexed.GetStatus();
    EXPECT_TRUE(test::KeepsLexerPromises(golden.input, *lexed));
    EXPECT_EQ(Render(golden.input, *lexed, golden.HasOption("whitespace")), golden.expected);
}

INSTANTIATE_TEST_SUITE_P(Files, LexerGoldenTest,
                         testing::ValuesIn(test::LoadGoldenCases(MAPSQL_SOURCE_DIR "/tests/lexer")),
                         [](const testing::TestParamInfo<GoldenCase> &case_info)
                         { return case_info.param.name; });

} // namespace
} // namespace mapsql
