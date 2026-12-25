#pragma once

// Reads the readable "golden" test files used by the lexer and parser tests. The format is
// described in tests/lexer/README.md: "=== title [options]", the input, "---", then the expected
// output. Lines starting with '#' outside inputs are comments.

#include "common/source_text.h"
#include "common/utf8.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql::test
{

struct GoldenCase
{
    std::string file; // the .test file
    int line = 0;     // the line of the case's "===" header
    std::string name; // a GoogleTest name: <file stem>__<title in snake case>
    std::string title;
    std::string header; // the "===" line as written
    std::string input;
    std::set<std::string> options; // from "[a, b]" at the end of the title
    std::string expected;          // the expected lines, each ending in '\n'
    std::string problem;           // set when the case itself is malformed

    bool HasOption(const std::string &option) const { return options.contains(option); }
};

// GoogleTest prints parameters in its messages; the title is all that's useful.
inline void PrintTo(const GoldenCase &golden, std::ostream *out)
{
    *out << golden.title;
}

inline std::string ToHex(std::uint32_t value, int digits)
{
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string hex(static_cast<std::size_t>(digits), '0');
    for (int i = digits - 1; i >= 0; --i, value >>= 4)
    {
        hex[static_cast<std::size_t>(i)] = kDigits[value & 0xFu];
    }
    return hex;
}

// "1:8" for a span starting at line 1, column 8; "1:8-11" if it runs to column 11 of the same
// line; "1:8-2:3" if it ends on line 2, column 3.
inline std::string DescribeSpan(const LineIndex &lines, SourceSpan span)
{
    const LineColumn first = lines.Locate(span.offset);
    std::string where = std::to_string(first.line) + ":" + std::to_string(first.column);
    if (span.length == 0)
    {
        return where;
    }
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

namespace golden_detail
{

// Parses 1 to 6 hex digits. Test files are read while GoogleTest registers tests, so nothing here
// may throw: a bad escape fails its case instead of aborting the test binary.
inline std::optional<std::uint32_t> ParseHex(std::string_view digits)
{
    if (digits.empty() || digits.size() > 6)
    {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    for (const char c : digits)
    {
        const auto byte = static_cast<unsigned char>(c);
        const int digit = std::isdigit(byte)    ? c - '0'
                          : std::isxdigit(byte) ? (c | 0x20) - 'a' + 10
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
inline bool DecodeEscapes(std::string_view text, std::string &out)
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
inline std::string SnakeCase(std::string_view title)
{
    std::string name;
    for (const char c : title)
    {
        const auto byte = static_cast<unsigned char>(c);
        if (std::isalnum(byte))
        {
            name += static_cast<char>(std::tolower(byte));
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

inline std::set<std::string> ParseOptions(std::string_view text)
{
    std::set<std::string> options;
    std::string option;
    for (const char c : text)
    {
        if (c == ',')
        {
            options.insert(option);
            option.clear();
        }
        else if (c != ' ')
        {
            option += c;
        }
    }
    if (!option.empty())
    {
        options.insert(option);
    }
    return options;
}

inline std::vector<GoldenCase> LoadFile(const std::filesystem::path &path)
{
    std::vector<GoldenCase> cases;
    const std::string stem = SnakeCase(path.stem().string());
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        GoldenCase broken;
        broken.file = path.string();
        broken.name = stem + "__unreadable";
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
        if (!golden.HasOption("escapes"))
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
            golden.header = line;
            std::string title = line.substr(4);
            const std::size_t open = title.rfind(" [");
            if (title.ends_with(']') && open != std::string::npos)
            {
                golden.options = ParseOptions(title.substr(open + 2, title.size() - open - 3));
                title.resize(open);
            }
            golden.title = title;
            golden.name = stem + "__" + SnakeCase(title);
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
                broken.name = stem + "__preamble";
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

} // namespace golden_detail

// Every case of every .test file in `directory`, files in name order, with unique names.
inline std::vector<GoldenCase> LoadGoldenCases(const std::filesystem::path &directory)
{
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
        for (GoldenCase &golden : golden_detail::LoadFile(file))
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

// Whether MAPSQL_UPDATE_GOLDEN=1 asks golden tests to write their actual output into the files
// instead of comparing. Review the changes with `git diff` before committing them.
inline bool UpdatingGolden()
{
    const char *update = std::getenv("MAPSQL_UPDATE_GOLDEN");
    return update != nullptr && std::string_view(update) == "1";
}

// Replaces the expected lines of `golden` in its file with `actual`. The case is found by its
// "===" line (the one nearest its original line, as earlier updates may have moved it); comments
// and blank lines after the expected lines stay, since they usually belong to the next case.
inline void RewriteExpected(const GoldenCase &golden, const std::string &actual)
{
    std::vector<std::string> lines;
    {
        std::ifstream in(golden.file, std::ios::binary);
        for (std::string line; std::getline(in, line);)
        {
            lines.push_back(line);
        }
    }
    std::size_t header = lines.size();
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        const auto line = static_cast<std::size_t>(golden.line);
        const auto distance = [&](std::size_t at) { return at > line ? at - line : line - at; };
        if (lines[i] == golden.header && (header == lines.size() || distance(i) < distance(header)))
        {
            header = i;
        }
    }
    std::size_t dashes = header;
    while (dashes < lines.size() && lines[dashes] != "---")
    {
        ++dashes;
    }
    if (dashes == lines.size())
    {
        ADD_FAILURE() << "can't find the case to update: " << golden.header;
        return;
    }
    std::size_t next = dashes + 1;
    while (next < lines.size() && !lines[next].starts_with("=== "))
    {
        ++next;
    }
    std::size_t end = next; // just past the last expected line
    while (end > dashes + 1 && (lines[end - 1].empty() || lines[end - 1].starts_with('#')))
    {
        --end;
    }
    std::vector<std::string> replacement;
    for (std::size_t start = 0; start < actual.size();)
    {
        const std::size_t stop = actual.find('\n', start);
        replacement.push_back(actual.substr(start, stop - start));
        start = stop == std::string::npos ? actual.size() : stop + 1;
    }
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(dashes + 1),
                lines.begin() + static_cast<std::ptrdiff_t>(end));
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(dashes + 1), replacement.begin(),
                 replacement.end());
    std::ofstream out(golden.file, std::ios::binary | std::ios::trunc);
    for (const std::string &line : lines)
    {
        out << line << '\n';
    }
}

// Compares a golden case's actual output with the expected one, or under MAPSQL_UPDATE_GOLDEN=1
// writes the actual output into the file.
inline void ExpectGolden(const GoldenCase &golden, const std::string &actual)
{
    if (UpdatingGolden())
    {
        if (actual != golden.expected)
        {
            RewriteExpected(golden, actual);
        }
        return;
    }
    EXPECT_EQ(actual, golden.expected);
}

} // namespace mapsql::test
