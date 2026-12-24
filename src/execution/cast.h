#pragma once

// CAST, as the table in docs/reference/types.md defines it. The binder asks CanCast() whether a
// cast is allowed at all; the executor then converts values, which can fail for a given value
// (text that isn't a number, a number out of the target's range) with kDataError.

#include "common/status.h"
#include "execution/vector.h"
#include "types/type.h"
#include "types/value.h"

namespace mapsql
{

// Whether CAST(x AS to) is allowed for x of type `from`.
bool CanCast(const LogicalType &from, const LogicalType &to);

// Converts the selected rows of `input` into the same rows of `output`, whose type is the target
// and whose size is at least the input's. NULL stays NULL.
Status CastVector(const Vector &input, const Selection &rows, Vector &output);

Result<Value> CastValue(const Value &value, const LogicalType &target);

// The number of characters (code points) of UTF-8 text.
std::size_t CountCharacters(std::string_view text) noexcept;

} // namespace mapsql
