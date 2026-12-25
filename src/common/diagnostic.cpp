#include "common/diagnostic.h"

#include "common/utf8.h"

#include <algorithm>
#include <string>

namespace mapsql
{
namespace
{

constexpr std::size_t kTabWidth = 4;

// The columns `text` takes on screen: a tab takes kTabWidth, every other character one.
std::size_t DisplayWidth(std::string_view text)
{
    std::size_t width = 0;
    for (std::size_t i = 0; i < text.size(); i += DecodeUtf8(text, i).length)
    {
        width += text[i] == '\t' ? kTabWidth : 1;
    }
    return width;
}

std::string ExpandTabs(std::string_view text)
{
    std::string out;
    for (const char c : text)
    {
        if (c == '\t')
        {
            out.append(kTabWidth, ' ');
        }
        else
        {
            out += c;
        }
    }
    return out;
}

} // namespace

std::string RenderDiagnostic(const Diagnostic &diagnostic, std::string_view source,
                             std::string_view file_name, std::uint32_t first_line)
{
    const LineIndex lines(source);
    const LineColumn where = lines.Locate(diagnostic.span.offset);
    const std::string_view line = lines.Line(where.line);

    // Byte offsets of the span within its first line.
    const std::size_t line_start = static_cast<std::size_t>(line.data() - source.data());
    const std::size_t start = diagnostic.span.offset - line_start;
    const std::size_t end = std::min<std::size_t>(diagnostic.span.End() - line_start, line.size());

    const std::string number = std::to_string(where.line + first_line - 1);
    const std::string gutter(number.size(), ' ');
    const std::size_t indent = DisplayWidth(line.substr(0, std::min(start, line.size())));
    const std::size_t marker =
        end > start ? std::max<std::size_t>(1, DisplayWidth(line.substr(start, end - start))) : 1;

    std::string out = "error: " + diagnostic.message + "\n";
    out += gutter + "--> " + std::string(file_name) + ":" + number + ":" +
           std::to_string(where.column) + "\n";
    out += gutter + " |\n";
    out += number + " | " + ExpandTabs(line) + "\n";
    out += gutter + " | " + std::string(indent, ' ') + std::string(marker, '^') + "\n";
    return out;
}

} // namespace mapsql
