#pragma once

// How types combine, as docs/reference/types.md defines: which conversions happen implicitly, the
// type two operands widen to, and the types arithmetic produces.

#include "binder/bound_expr.h"
#include "common/status.h"
#include "types/type.h"

#include <optional>

namespace mapsql
{

bool IsNull(const LogicalType &type) noexcept; // the type of an untyped NULL
bool IsNumeric(const LogicalType &type) noexcept;
bool IsFloat(const LogicalType &type) noexcept; // REAL or DOUBLE

// The DECIMAL type that holds an integer type's values: DECIMAL(5, 0) for SMALLINT, DECIMAL(10, 0)
// for INTEGER and DECIMAL(18, 0) for BIGINT (whose largest values don't fit). A DECIMAL is itself.
LogicalType AsDecimal(const LogicalType &type) noexcept;

// The type both values widen to: equal types; numbers along SMALLINT → INTEGER → BIGINT →
// DECIMAL → DOUBLE (and REAL → DOUBLE); TEXT and VARCHAR become TEXT (two VARCHARs the longer);
// DATE and TIMESTAMP become TIMESTAMP; the NULL type becomes the other type. nullopt when the
// types don't mix.
std::optional<LogicalType> CommonType(const LogicalType &a, const LogicalType &b);

// What an arithmetic operator does with operands of two types: the types to convert each operand
// to first, and the result type. kTypeError if the operator doesn't take those types; the message
// names the operator and the types, without the operands' text (the binder adds that).
struct OperatorTypes
{
    LogicalType left;
    LogicalType right;
    LogicalType result;
};
Result<OperatorTypes> ArithmeticTypes(BinaryOp op, const LogicalType &left,
                                      const LogicalType &right);

// The types to convert two operands of a comparison (=, <, IS DISTINCT FROM, IN, ...) to before
// comparing them. Integers and DECIMALs of any scale compare exactly as they are; a float on either
// side makes both DOUBLE (or REAL); a DATE compared with a TIMESTAMP becomes one.
Result<OperatorTypes> ComparisonTypes(const LogicalType &left, const LogicalType &right);

} // namespace mapsql
