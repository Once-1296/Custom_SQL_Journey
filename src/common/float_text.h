#pragma once

#include <string_view>

namespace mapsql
{

// The double nearest to `text`, a number written as
//
//     [-] digits [. digits] [(e | E) [+ | -] digits]
//
// with at least one digit before or after the point, which the caller has checked. The result is
// the same in every locale. A number too large for a double gives an infinity and one too small
// gives zero (or a subnormal), keeping the sign; callers that need finite numbers check
// std::isfinite.
//
// This stands in for std::from_chars on floating point, which some standard libraries (Apple's
// libc++) don't have.
double ParseFloatText(std::string_view text);

// The same for a float, rounded once from the text (not through a double).
float ParseFloatTextAsFloat(std::string_view text);

} // namespace mapsql
