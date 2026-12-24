// Runs the readable lexer tests in tests/lexer/*.test; the format is described in
// tests/lexer/README.md. Each case becomes its own test, named <file>__<title>.

#include "common/source_text.h"
#include "common/utf8.h"
#include "parser/lexer.h"
#include "support/lexer_checks.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{
namespace
{

struct GoldenCase
{
    std::string file; // the .test file
    int line = 0;     // the line of the case's "===" header
    std::string name; // a GoogleTest name: <file stem>__<title in snake case>
    std::string title;
    std::string input;
    bool show_whitespace = false;
    std::string expected; // the expected lines, each ending in '\n'
    std::string problem;  // set when the case itself is malformed
};

// GoogleTest prints parameters in its messages; the title is all that's useful.
void PrintTo(const GoldenCase &golden, std::ostream *out)
{
    *out << golden.title;
}

std::string ToHex(std::uint32_t value, int digits)
{
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string hex(static_cast<std::size_t>(digits), '0');
    for (int i = digits - 1; i >= 0; --i, value >>= 4)
    {
        hex[static_cast<std::size_t>(i)] = kDigits[value & 0xFu];
    }
    return hex;
}

// ----- Reading .test files -----

// Parses 1 to 6 hex digits. (Test files are read while GoogleTest registers tests, so this must
// not throw: a bad escape should fail its case, not abort the test binary.)
std::optional<std::uint32_t> ParseHex(std::string_view digits)
{
    if (digits.empty() || digits.size() > 6)
    {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    for (const char c : digits)
    {
        const int digit = std::isdigit(static_cast<unsigned char>(c))    ? c - '0'
                          : std::isxdigit(static_cast<unsigned char>(c)) ? (c | 0x20) - 'a' + 10
                                                                         : -1;
        if (digit < 0)
        {
            return std::nullopt;
        }
        value = value * 16 + static_cast<std::uint32_t>(digit);
    }
    return value;
}

// Decodes the escapes allowed in "[escapes]" inputs: \n \r \t \f \v \0 \s (space) \\ \xHH and
// \u{H...}. Returns false for an unknown or malformed escape.
bool DecodeEscapes(std::string_view text, std::string &out)
{
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] != '\\')
        {
            out += text[i];
            continue;
        }
        if (++i == text.size())
        {
            return false;
        }
        switch (text[i])
        {
        case 'n':
            out += '\n';
            break;
        case 'r':
            out += '\r';
            break;
        case 't':
            out += '\t';
            break;
        case 'f':
            out += '\f';
            break;
        case 'v':
            out += '\v';
            break;
        case '0':
            out += '\0';
            break;
        case 's':
            out += ' ';
            break;
        case '\\':
            out += '\\';
            break;
        case 'x':
        {
            const std::optional<std::uint32_t> byte =
                i + 2 < text.size() ? ParseHex(text.substr(i + 1, 2)) : std::nullopt;
            if (!byte)
            {
                return false;
            }
            out += static_cast<char>(*byte);
            i += 2;
            break;
        }
        case 'u':
        {
            const std::size_t close = text.find('}', i);
            if (i + 1 >= text.size() || text[i + 1] != '{' || close == std::string_view::npos)
            {
                return false;
            }
            const std::optional<std::uint32_t> code_point =
                ParseHex(text.substr(i + 2, close - i - 2));
            if (!code_point || *code_point > 0x10FFFF ||
                (*code_point >= 0xD800 && *code_point <= 0xDFFF))
            {
                return false;
            }
            AppendUtf8(out, static_cast<char32_t>(*code_point));
            i = close;
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

// "Unquoted names fold to lowercase" -> "unquoted_names_fold_to_lowercase".
std::string SnakeCase(std::string_view title)
{
    std::string name;
    for (const char c : title)
    {
        if (std::isalnum(static_cast<unsigned char>(c)))
        {
            name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        else if (!name.empty() && name.back() != '_')
        {
            name += '_';
        }
    }
    while (!name.empty() && name.back() == '_')
    {
        name.pop_back();
    }
    return name;
}

std::vector<GoldenCase> LoadFile(const std::filesystem::path &path)
{
    std::vector<GoldenCase> cases;
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        GoldenCase broken;
        broken.file = path.string();
        broken.name = SnakeCase(path.stem().string()) + "__unreadable";
        broken.problem = "can't read the file";
        return {broken};
    }
    enum class Section
    {
        kPreamble,
        kInput,
        kExpected
    };
    Section section = Section::kPreamble;
    std::vector<std::string> input_lines;
    bool escapes = false;

    const auto finish_case = [&]
    {
        if (cases.empty() || section == Section::kPreamble)
        {
            return;
        }
        GoldenCase &golden = cases.back();
        if (section == Section::kInput)
        {
            golden.problem = "the case has no \"---\" line";
            return;
        }
        std::string joined;
        for (std::size_t i = 0; i < input_lines.size(); ++i)
        {
            joined += (i > 0 ? "\n" : "") + input_lines[i];
        }
        if (!escapes)
        {
            golden.input = joined;
        }
        else if (!DecodeEscapes(joined, golden.input))
        {
            golden.problem = "the input has an unknown or malformed escape";
        }
    };

    std::string line;
    for (int number = 1; std::getline(in, line); ++number)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back(); // tolerate a checkout with CR LF line endings
        }
        if (line.starts_with("=== "))
        {
            finish_case();
            GoldenCase golden;
            golden.file = path.string();
            golden.line = number;
            std::string title = line.substr(4);
            escapes = false;
            if (title.ends_with(']') && title.find(" [") != std::string::npos)
            {
                const std::size_t open = title.rfind(" [");
                const std::string options = title.substr(open + 2, title.size() - open - 3);
                escapes = options.find("escapes") != std::string::npos;
                golden.show_whitespace = options.find("whitespace") != std::string::npos;
                title.resize(open);
            }
            golden.title = title;
            golden.name = SnakeCase(path.stem().string()) + "__" + SnakeCase(title);
            cases.push_back(golden);
            input_lines.clear();
            section = Section::kInput;
            continue;
        }
        switch (section)
        {
        case Section::kPreamble:
            if (!line.empty() && !line.starts_with('#'))
            {
                GoldenCase broken;
                broken.file = path.string();
                broken.line = number;
                broken.name = SnakeCase(path.stem().string()) + "__preamble";
                broken.problem = "text before the first case: " + line;
                cases.push_back(broken);
                section = Section::kExpected;
            }
            break;
        case Section::kInput:
            if (line == "---")
            {
                section = Section::kExpected;
            }
            else
            {
                input_lines.push_back(line);
            }
            break;
        case Section::kExpected:
            if (!line.empty() && !line.starts_with('#'))
            {
                cases.back().expected += line + "\n";
            }
            break;
        }
    }
    finish_case();
    return cases;
}

std::vector<GoldenCase> LoadAllCases()
{
    const std::filesystem::path directory = MAPSQL_SOURCE_DIR "/tests/lexer";
    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(directory, error))
    {
        if (entry.path().extension() == ".test")
        {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    std::vector<GoldenCase> cases;
    for (const auto &file : files)
    {
        for (GoldenCase &golden : LoadFile(file))
        {
            cases.push_back(std::move(golden));
        }
    }
    if (cases.empty())
    {
        GoldenCase missing;
        missing.name = "no_cases";
        missing.problem = "no .test files found in " + directory.string();
        cases.push_back(missing);
    }
    // Test names must be unique.
    std::set<std::string> seen;
    for (GoldenCase &golden : cases)
    {
        const std::string base = golden.name;
        for (int n = 2; !seen.insert(golden.name).second; ++n)
        {
            golden.name = base + "_" + std::to_string(n);
        }
    }
    return cases;
}

// ----- Rendering what the lexer produced -----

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

std::string Where(const LineIndex &lines, const SourceSpan &span)
{
    const LineColumn first = lines.Locate(span.offset);
    std::string where = std::to_string(first.line) + ":" + std::to_string(first.column);
    const LineColumn last = lines.Locate(span.End() - 1);
    if (last.line != first.line)
    {
        where += "-" + std::to_string(last.line) + ":" + std::to_string(last.column);
    }
    else if (last.column != first.column)
    {
        where += "-" + std::to_string(last.column);
    }
    return where;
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
            out += "! " + Where(lines, diagnostic.span) + " " + diagnostic.message + "\n";
        }
    }
    return out;
}

// ----- The test -----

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
    EXPECT_EQ(Render(golden.input, *lexed, golden.show_whitespace), golden.expected);
}

INSTANTIATE_TEST_SUITE_P(Files, LexerGoldenTest, testing::ValuesIn(LoadAllCases()),
                         [](const testing::TestParamInfo<GoldenCase> &case_info)
                         { return case_info.param.name; });

} // namespace
} // namespace mapsql
