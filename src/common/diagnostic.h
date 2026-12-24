#pragma once

#include "common/source_text.h"

#include <string>

namespace mapsql
{

// A problem found in source text, pointing at the bytes that caused it.
struct Diagnostic
{
    SourceSpan span;
    std::string message;

    bool operator==(const Diagnostic &) const = default;
};

} // namespace mapsql
