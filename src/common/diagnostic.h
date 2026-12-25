#pragma once

#include "common/source_text.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace mapsql
{

// A problem found in source text, pointing at the bytes that caused it.
struct Diagnostic
{
    SourceSpan span;
    std::string message;

    bool operator==(const Diagnostic &) const = default;
};

// Renders a diagnostic the way the Rust compiler does, with the source line and a marker under
// the problem:
//
//     error: unterminated string literal
//      --> query.sql:2:14
//       |
//     2 | WHERE name = 'Ada;
//       |              ^
//
// The marker underlines the span on its first line; an empty span (a problem at the end of the
// text) gets a single `^`. Tabs in the shown line become four spaces. The result ends in a line
// break. `first_line` is the line of the file that `source` starts at, for a piece of a longer
// file.
std::string RenderDiagnostic(const Diagnostic &diagnostic, std::string_view source,
                             std::string_view file_name, std::uint32_t first_line = 1);

} // namespace mapsql
