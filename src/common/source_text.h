#pragma once

#include <cstdint>
#include <iosfwd>
#include <string_view>
#include <vector>

namespace mapsql
{

// A range of bytes in a source text.
struct SourceSpan
{
    std::uint32_t offset = 0; // the first byte
    std::uint32_t length = 0; // in bytes

    std::uint32_t End() const noexcept { return offset + length; }
    bool operator==(const SourceSpan &) const = default;
};

// A position as people count it: line and column, both from 1. Columns count Unicode code
// points, so "é" and a tab are one column each.
struct LineColumn
{
    std::uint32_t line = 1;
    std::uint32_t column = 1;
    bool operator==(const LineColumn &) const = default;
};

// Prints "line:column", e.g. "2:14".
std::ostream &operator<<(std::ostream &out, LineColumn position);

// Finds the line and column of byte offsets in a text. Lines end at LF, at CR LF or at a lone
// CR. The index keeps a view of the text, which must outlive it, and the text must be smaller
// than 4 GiB.
class LineIndex
{
public:
    explicit LineIndex(std::string_view text);

    // The position of the character that contains byte `offset`. An offset equal to the text's
    // size gives the position just after the last character.
    LineColumn Locate(std::uint32_t offset) const;

    // The number of lines. An empty text has one empty line, and so does the end of a text that
    // finishes with a line break.
    std::uint32_t LineCount() const noexcept
    {
        return static_cast<std::uint32_t>(line_starts_.size());
    }

    // The text of a line (from 1 to LineCount()), without its line break.
    std::string_view Line(std::uint32_t line) const;

private:
    std::string_view text_;
    std::vector<std::uint32_t> line_starts_; // the offset where each line starts
};

} // namespace mapsql
