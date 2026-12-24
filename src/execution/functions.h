#pragma once

// The built-in scalar functions (abs, lower, substr, ...) and the names of the aggregates.
//
// A scalar function has a bind step, which checks the argument types and says what to convert
// the arguments to and what type the result has, and a kernel that computes a batch. Every
// function here is strict: a NULL argument makes the result NULL, which the executor handles
// before calling the kernel, so kernels only see rows whose arguments all have values.

#include "binder/bound_expr.h"
#include "common/status.h"
#include "execution/vector.h"
#include "types/type.h"

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace mapsql
{

struct FunctionSignature
{
    std::vector<LogicalType> parameters; // what to convert each argument to
    LogicalType result;
};

// Checks the argument types. `constants` holds the arguments' values where they are constants
// (and NULL values elsewhere), for functions such as round(x, 2) whose result type depends on one.
// kTypeError with a message such as "abs needs a number, not TEXT".
using FunctionBinder = Result<FunctionSignature> (*)(std::span<const LogicalType> arguments,
                                                     std::span<const Value> constants);

// Computes the selected rows; `arguments` have the signature's parameter types and no NULLs on
// those rows, and `result` has the signature's result type.
using ScalarKernel = Status (*)(std::span<const Vector *const> arguments, const Selection &rows,
                                Vector &result);

struct ScalarFunction
{
    std::string_view name;
    FunctionBinder bind;
    ScalarKernel kernel;
};

// The function with that (lowercase) name, or nullptr.
const ScalarFunction *FindScalarFunction(std::string_view name) noexcept;

// The aggregate with that (lowercase) name: count, sum, avg, min or max.
std::optional<AggregateKind> FindAggregate(std::string_view name) noexcept;

// An aggregate's result type for an argument type: count is BIGINT; sum of integers is BIGINT, of
// DECIMAL(p, s) DECIMAL(18, s), of REAL or DOUBLE DOUBLE; avg of DECIMAL(p, s) is
// DECIMAL(18, max(s, 6)) and of other numbers DOUBLE; min and max keep the type. kTypeError when
// the aggregate doesn't take the type.
Result<LogicalType> AggregateType(AggregateKind kind, const LogicalType &argument);

} // namespace mapsql
