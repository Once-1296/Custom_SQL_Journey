#pragma once

// CAST, as the table in docs/reference/types.md defines it. The binder asks CanCast() whether a
// cast is allowed at all; the executor then converts values, which can fail for a given value
// (text that isn't a number, a number out of the target's range) with kDataError.

#include "common/status.h"
#include "execution/vector.h"
#include "types/type.h"
#include "types/value.h"

#include <optional>

namespace mapsql
{

// Whether CAST(x AS to) is allowed for x of type `from`.
bool CanCast(const LogicalType &from, const LogicalType &to);

// Converts the selected rows of `input` into the same rows of `output`, whose type is the target
// and whose size is at least the input's. NULL stays NULL.
Status CastVector(const Vector &input, const Selection &rows, Vector &output);

Result<Value> CastValue(const Value &value, const LogicalType &target);

// `value` as a value of `target` if it converts exactly, so that converting it back gives the
// same value; nullopt if it doesn't (then no value of `target` equals it). NULL converts.
// Index lookups use it: a key is looked up in its column's own type.
Result<std::optional<Value>> CastExactly(const Value &value, const LogicalType &target);

// The number of characters (code points) of UTF-8 text.
std::size_t CountCharacters(std::string_view text) noexcept;

} // namespace mapsql
