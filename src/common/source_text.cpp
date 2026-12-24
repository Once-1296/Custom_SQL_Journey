#include "common/source_text.h"

#include "common/utf8.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <ostream>

namespace mapsql
{

std::ostream &operator<<(std::ostream &out, LineColumn position)
{
    return out << position.line << ':' << position.column;
}

LineIndex::LineIndex(std::string_view text) : text_(text)
{
    assert(text.size() < std::numeric_limits<std::uint32_t>::max() &&
           "LineIndex supports texts smaller than 4 GiB");
    line_starts_.push_back(0);
    const auto size = static_cast<std::uint32_t>(text.size());
    for (std::uint32_t i = 0; i < size; ++i)
    {
        if (text[i] == '\n')
        {
            line_starts_.push_back(i + 1);
        }
        else if (text[i] == '\r')
        {
            if (i + 1 < size && text[i + 1] == '\n')
            {
                ++i; // CR LF is one line break
            }
            line_starts_.push_back(i + 1);
        }
    }
}

LineColumn LineIndex::Locate(std::uint32_t offset) const
{
    assert(offset <= text_.size() && "Locate() of an offset past the end of the text");
    // The line is the last one that starts at or before the offset.
    const auto next_line = std::upper_bound(line_starts_.begin(), line_starts_.end(), offset);
    const auto line = static_cast<std::uint32_t>(next_line - line_starts_.begin());
    std::uint32_t column = 1;
    for (std::size_t i = line_starts_[line - 1]; i < offset; ++column)
    {
        const Utf8Char character = DecodeUtf8(text_, i);
        if (i + character.length > offset)
        {
            break; // `offset` points inside this character
        }
        i += character.length;
    }
    return {line, column};
}

std::string_view LineIndex::Line(std::uint32_t line) const
{
    assert(line >= 1 && line <= LineCount() && "Line() of a line that doesn't exist");
    const std::uint32_t start = line_starts_[line - 1];
    const std::uint32_t end =
        line < LineCount() ? line_starts_[line] : static_cast<std::uint32_t>(text_.size());
    std::string_view text = text_.substr(start, end - start);
    if (text.ends_with('\n'))
    {
        text.remove_suffix(1);
    }
    if (text.ends_with('\r'))
    {
        text.remove_suffix(1);
    }
    return text;
}

} // namespace mapsql
