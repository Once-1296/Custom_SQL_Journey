#include "execution/expression_executor.h"

#include "binder/type_rules.h"
#include "common/casting.h"
#include "common/checked_math.h"
#include "common/int128.h"
#include "common/sql_text.h"
#include "common/uint128.h"
#include "common/utf8.h"
#include "execution/cast.h"
#include "execution/functions.h"
#include "planner/logical_plan.h"
#include "types/number.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <unordered_set>

namespace mapsql
{

inline constexpr std::size_t kNoColumn = std::numeric_limits<std::size_t>::max();

struct ExpressionEvaluator::Node
{
    // A LIKE pattern split into runs of ordinary characters, `_` (one character) and `%` (any
    // run of characters).
    struct LikeToken
    {
        enum class Kind : std::uint8_t
        {
            kText,
            kOne,
            kAny,
        };
        Kind kind;
        std::string text;
    };
    // The last pattern seen, compiled: patterns are usually constants, so they compile once.
    struct LikeCache
    {
        bool valid = false;
        std::string pattern;
        std::string escape;
        std::vector<LikeToken> tokens;
    };
    // What an uncorrelated subquery returned, or a correlated one for the current row.
    struct SubqueryResult
    {
        bool done = false;
        bool any_rows = false;
        Value scalar;
        bool has_null = false;                // IN: whether a NULL came up
        std::unordered_set<std::string> keys; // IN: AppendKey encodings of the other values
    };

    explicit Node(const BoundExpr &e) : expr(&e), result(e.Type()) {}

    const BoundExpr *expr;
    std::vector<std::unique_ptr<Node>> children;
    Vector result;
    std::size_t column = kNoColumn; // where a depth-0 column reference finds its column
    // A constant or parameter: how many rows of `result` already hold its value, which is the
    // same for every row of every batch, so each row is written once.
    std::size_t filled = 0;
    LikeCache like;
    SubqueryResult subquery;
    std::unique_ptr<KeptRun> kept_run; // a correlated subquery's operators, run again per row
};

namespace
{

using Node = ExpressionEvaluator::Node;

// ----- Small helpers --------------------------------------------------------------------------

bool IsTrue(const Vector &vector, std::size_t row) noexcept
{
    return !vector.IsNull(row) && vector.GetInteger(row) != 0;
}

bool IsFalse(const Vector &vector, std::size_t row) noexcept
{
    return !vector.IsNull(row) && vector.GetInteger(row) == 0;
}

template <typename Predicate>
Selection Where(const Selection &rows, Predicate &&keep)
{
    std::vector<std::uint32_t> kept;
    kept.reserve(rows.Count());
    rows.ForEach(
        [&](std::size_t row)
        {
            if (keep(row))
            {
                kept.push_back(static_cast<std::uint32_t>(row));
            }
        });
    return Selection::Of(std::move(kept));
}

// Calls `compute(row)`, which returns a Status, for each selected row until one fails.
template <typename Compute>
Status ForEachRow(const Selection &rows, Compute &&compute)
{
    Status status;
    rows.ForEach(
        [&](std::size_t row)
        {
            if (status.IsOk())
            {
                status = compute(row);
            }
        });
    return status;
}

// Copies the selected rows; `from` has the type of `to`, or is the NULL type (all NULL).
void CopyRows(const Vector &from, const Selection &rows, Vector &to)
{
    if (from.Physical() != to.Physical() || IsNull(from.Type()))
    {
        rows.ForEach([&](std::size_t row) { to.SetNull(row); });
        return;
    }
    rows.ForEach([&](std::size_t row) { to.CopyRow(from, row, row); });
}

std::string Text(const Vector &vector, std::size_t row)
{
    return vector.GetValue(row).ToString();
}

std::uint64_t Magnitude(std::int64_t value) noexcept
{
    return value < 0 ? 0 - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value);
}

int ScaleOf(const LogicalType &type) noexcept
{
    return type.Id() == TypeId::kDecimal ? type.Scale() : 0;
}

// ----- Comparing ------------------------------------------------------------------------------

// Orders x / 10^x_scale and y / 10^y_scale exactly.
int CompareScaled(std::int64_t x, int x_scale, std::int64_t y, int y_scale) noexcept
{
    if (x_scale > y_scale)
    {
        return -CompareScaled(y, y_scale, x, x_scale);
    }
    const int x_sign = (x > 0) - (x < 0);
    const int y_sign = (y > 0) - (y < 0);
    if (x_sign != y_sign)
    {
        return x_sign < y_sign ? -1 : 1;
    }
    if (x_sign == 0)
    {
        return 0;
    }
    // Same sign: compare the magnitudes, x's scaled up to y's scale, in 128 bits.
    const UInt128 x_magnitude =
        UInt128::Multiply(Magnitude(x), static_cast<std::uint64_t>(PowerOfTen(y_scale - x_scale)));
    const UInt128 y_magnitude{0, Magnitude(y)};
    const int order = x_magnitude < y_magnitude ? -1 : x_magnitude > y_magnitude ? 1 : 0;
    return x_sign < 0 ? -order : order;
}

// Orders two non-NULL values of comparable types: the same physical type, with integers and
// DECIMALs of any scale mixing.
int CompareValues(const Vector &a, std::size_t a_row, const Vector &b, std::size_t b_row) noexcept
{
    if (a.Physical() == PhysicalType::kInteger && b.Physical() == PhysicalType::kInteger)
    {
        const int a_scale = ScaleOf(a.Type());
        const int b_scale = ScaleOf(b.Type());
        if (a_scale != b_scale)
        {
            return CompareScaled(a.GetInteger(a_row), a_scale, b.GetInteger(b_row), b_scale);
        }
    }
    return CompareRows(a, a_row, b, b_row);
}

bool ComparisonHolds(BinaryOp op, int order) noexcept
{
    switch (op)
    {
    case BinaryOp::kEqual:
        return order == 0;
    case BinaryOp::kNotEqual:
        return order != 0;
    case BinaryOp::kLess:
        return order < 0;
    case BinaryOp::kLessEqual:
        return order <= 0;
    case BinaryOp::kGreater:
        return order > 0;
    case BinaryOp::kGreaterEqual:
        return order >= 0;
    default:
        return false;
    }
}

// A comparison's loop for one type and one operator: `holds` turns CompareRows' order into the
// answer.
template <typename Get, typename Holds>
void CompareLoop(const Vector &left, const Vector &right, const Selection &rows, Vector &out,
                 Get get, Holds holds)
{
    rows.ForEach(
        [&](std::size_t row)
        {
            if (left.IsNull(row) || right.IsNull(row))
            {
                out.SetNull(row);
                return;
            }
            const auto x = get(left, row);
            const auto y = get(right, row);
            if constexpr (std::is_same_v<decltype(x), const std::string_view>)
            {
                const int order = x.compare(y); // once, where x < y and y < x compared twice
                out.SetInteger(row, holds(order < 0 ? -1 : order > 0 ? 1 : 0) ? 1 : 0);
            }
            else
            {
                out.SetInteger(row, holds(x < y ? -1 : y < x ? 1 : 0) ? 1 : 0);
            }
        });
}

// = and <> on strings: unequal lengths answer without reading the bytes.
void StringEqualityLoop(const Vector &left, const Vector &right, const Selection &rows, Vector &out,
                        bool equal)
{
    rows.ForEach(
        [&](std::size_t row)
        {
            if (left.IsNull(row) || right.IsNull(row))
            {
                out.SetNull(row);
                return;
            }
            const std::string &x = left.GetString(row);
            const std::string &y = right.GetString(row);
            bool same = x.size() == y.size();
            if (same && x.size() <= 16)
            {
                // Short strings, most values: a loop of byte compares beats calling memcmp.
                for (std::size_t i = 0; i < x.size() && same; ++i)
                {
                    same = x[i] == y[i];
                }
            }
            else if (same)
            {
                same = std::memcmp(x.data(), y.data(), x.size()) == 0;
            }
            out.SetInteger(row, same == equal ? 1 : 0);
        });
}

template <typename Get>
void CompareLoopFor(BinaryOp op, const Vector &left, const Vector &right, const Selection &rows,
                    Vector &out, Get get)
{
    switch (op)
    {
    case BinaryOp::kEqual:
        return CompareLoop(left, right, rows, out, get, [](int order) { return order == 0; });
    case BinaryOp::kNotEqual:
        return CompareLoop(left, right, rows, out, get, [](int order) { return order != 0; });
    case BinaryOp::kLess:
        return CompareLoop(left, right, rows, out, get, [](int order) { return order < 0; });
    case BinaryOp::kLessEqual:
        return CompareLoop(left, right, rows, out, get, [](int order) { return order <= 0; });
    case BinaryOp::kGreater:
        return CompareLoop(left, right, rows, out, get, [](int order) { return order > 0; });
    default:
        return CompareLoop(left, right, rows, out, get, [](int order) { return order >= 0; });
    }
}

// A comparison of two vectors stored alike (one physical type and, for numbers stored as
// integers, one scale), in one loop with no per-row dispatch: what CompareValues would give.
// False if the vectors aren't alike or `op` isn't a comparison.
bool CompareAlike(BinaryOp op, const Vector &left, const Vector &right, const Selection &rows,
                  Vector &out)
{
    switch (op)
    {
    case BinaryOp::kEqual:
    case BinaryOp::kNotEqual:
    case BinaryOp::kLess:
    case BinaryOp::kLessEqual:
    case BinaryOp::kGreater:
    case BinaryOp::kGreaterEqual:
        break;
    default:
        return false;
    }
    if (left.Physical() != right.Physical())
    {
        return false;
    }
    switch (left.Physical())
    {
    case PhysicalType::kInteger:
        if (ScaleOf(left.Type()) != ScaleOf(right.Type()))
        {
            return false;
        }
        CompareLoopFor(op, left, right, rows, out,
                       [](const Vector &v, std::size_t row) { return v.GetInteger(row); });
        return true;
    case PhysicalType::kFloat:
        CompareLoopFor(op, left, right, rows, out,
                       [](const Vector &v, std::size_t row) { return v.GetFloat(row); });
        return true;
    case PhysicalType::kString:
        if (op == BinaryOp::kEqual || op == BinaryOp::kNotEqual)
        {
            StringEqualityLoop(left, right, rows, out, op == BinaryOp::kEqual);
            return true;
        }
        CompareLoopFor(op, left, right, rows, out,
                       [](const Vector &v, std::size_t row) -> std::string_view
                       { return v.GetString(row); });
        return true;
    }
    return false;
}

// ----- Arithmetic -----------------------------------------------------------------------------

Status DivisionByZero()
{
    return Status(ErrorCode::kDataError, "division by zero");
}

std::string Operation(const Vector &left, std::size_t row, BinaryOp op, const Vector &right)
{
    return Text(left, row) + " " + std::string(BinaryOpText(op)) + " " + Text(right, row);
}

// + - * / % on SMALLINT, INTEGER or BIGINT operands of the result's type.
Status IntegerArithmetic(BinaryOp op, const Vector &left, const Vector &right, std::size_t row,
                         Vector &out)
{
    const std::int64_t a = left.GetInteger(row);
    const std::int64_t b = right.GetInteger(row);
    std::int64_t result = 0;
    bool fits = true;
    switch (op)
    {
    case BinaryOp::kAdd:
        fits = CheckedAdd(a, b, result);
        break;
    case BinaryOp::kSubtract:
        fits = CheckedSubtract(a, b, result);
        break;
    case BinaryOp::kMultiply:
        fits = CheckedMultiply(a, b, result);
        break;
    case BinaryOp::kDivide:
        if (b == 0)
        {
            return DivisionByZero();
        }
        // C++ division truncates toward zero, as SQL's does; only MIN / -1 overflows.
        fits = !(a == std::numeric_limits<std::int64_t>::min() && b == -1);
        result = fits ? a / b : 0;
        break;
    case BinaryOp::kModulo:
        if (b == 0)
        {
            return DivisionByZero();
        }
        // The remainder has the sign of `a`, as in C++; MIN % -1 is 0 but overflows in C++.
        result = b == -1 ? 0 : a % b;
        break;
    default:
        return Status(ErrorCode::kInternal, "not an integer operator");
    }
    const TypeId type = out.Type().Id();
    if (!fits || result < MinOf(type) || result > MaxOf(type))
    {
        return OutOfRangeError(Operation(left, row, op, right), out.Type());
    }
    out.SetInteger(row, result);
    return Status::Ok();
}

// x + 1 for a 128-bit number.
UInt128 PlusOne(UInt128 x) noexcept
{
    return UInt128{x.low == std::numeric_limits<std::uint64_t>::max() ? x.high + 1 : x.high,
                   x.low + 1};
}

// + - * / on DECIMALs. For + and - the binder brought both operands to the result's scale; for *
// and / they keep their own scales and the result has the scale of its type.
Status DecimalArithmetic(BinaryOp op, const Vector &left, const Vector &right, std::size_t row,
                         Vector &out)
{
    const std::int64_t a = left.GetInteger(row);
    const std::int64_t b = right.GetInteger(row);
    const LogicalType &type = out.Type();
    const auto limit = static_cast<std::uint64_t>(PowerOfTen(type.Precision()));
    const bool negative = (a < 0) != (b < 0);
    std::uint64_t magnitude = 0; // of the result
    bool fits = true;
    switch (op)
    {
    case BinaryOp::kAdd:
    case BinaryOp::kSubtract:
    {
        std::int64_t sum = 0;
        fits = op == BinaryOp::kAdd ? CheckedAdd(a, b, sum) : CheckedSubtract(a, b, sum);
        if (fits && Magnitude(sum) < limit)
        {
            out.SetInteger(row, sum);
            return Status::Ok();
        }
        fits = false;
        break;
    }
    case BinaryOp::kMultiply:
    {
        // The exact product has scale s1 + s2; drop the digits beyond the result's scale,
        // rounding half away from zero.
        UInt128 product = UInt128::Multiply(Magnitude(a), Magnitude(b));
        const int drop = ScaleOf(left.Type()) + ScaleOf(right.Type()) - type.Scale();
        if (drop > 0)
        {
            const auto divisor = static_cast<std::uint64_t>(PowerOfTen(drop));
            std::uint64_t remainder = 0;
            product = product.Divide(divisor, remainder);
            if (remainder >= divisor - remainder)
            {
                product = PlusOne(product);
            }
        }
        fits = product.FitsIn64Bits() && product.low < limit;
        magnitude = product.low;
        break;
    }
    case BinaryOp::kDivide:
    {
        if (b == 0)
        {
            return DivisionByZero();
        }
        std::int64_t quotient = 0;
        if (!DivideDecimal(a, ScaleOf(left.Type()), b, ScaleOf(right.Type()), type, quotient))
        {
            return OutOfRangeError(Operation(left, row, op, right), type);
        }
        out.SetInteger(row, quotient);
        return Status::Ok();
    }
    default:
        return Status(ErrorCode::kInternal, "not a DECIMAL operator");
    }
    if (!fits)
    {
        return OutOfRangeError(Operation(left, row, op, right), type);
    }
    const auto value = static_cast<std::int64_t>(magnitude);
    out.SetInteger(row, negative ? -value : value);
    return Status::Ok();
}

// A DECIMAL operand's unscaled number, wide or not.
Int128 WideOperand(const Vector &operand, std::size_t row)
{
    return operand.Physical() == PhysicalType::kString ? Int128::Decode(operand.GetString(row))
                                                       : Int128(operand.GetInteger(row));
}

// + - * / on DECIMALs where an operand or the result is wide (more than 18 digits): the same as
// DecimalArithmetic, in 128 bits.
Status WideDecimalArithmetic(BinaryOp op, const Vector &left, const Vector &right, std::size_t row,
                             Vector &out)
{
    const Int128 a = WideOperand(left, row);
    const Int128 b = WideOperand(right, row);
    const LogicalType &type = out.Type();
    Int128 result;
    bool fits = true;
    switch (op)
    {
    case BinaryOp::kAdd:
        fits = Int128::Add(a, b, result);
        break;
    case BinaryOp::kSubtract:
        fits = Int128::Subtract(a, b, result);
        break;
    case BinaryOp::kMultiply:
    {
        fits = Int128::Multiply(a, b, result);
        const int drop = ScaleOf(left.Type()) + ScaleOf(right.Type()) - type.Scale();
        if (fits && drop > 0)
        {
            fits = Int128::DivideRounded(result, Int128::PowerOfTen(drop), result);
        }
        break;
    }
    case BinaryOp::kDivide:
    {
        if (b.IsZero())
        {
            return DivisionByZero();
        }
        // a / b at the result's scale: a × 10^(scale - a's scale + b's scale) / b, rounded.
        const int shift = type.Scale() - ScaleOf(left.Type()) + ScaleOf(right.Type());
        fits = Int128::Multiply(a, Int128::PowerOfTen(shift), result) &&
               Int128::DivideRounded(result, b, result);
        break;
    }
    default:
        return Status(ErrorCode::kInternal, "not a DECIMAL operator");
    }
    if (!fits || !result.HasAtMostDigits(type.Precision()))
    {
        return OutOfRangeError(Operation(left, row, op, right), type);
    }
    if (out.Physical() == PhysicalType::kString)
    {
        out.SetString(row, result.Encode());
    }
    else
    {
        out.SetInteger(row, result.ToInt64());
    }
    return Status::Ok();
}

// + - * / on REAL or DOUBLE operands of the result's type.
Status FloatArithmetic(BinaryOp op, const Vector &left, const Vector &right, std::size_t row,
                       Vector &out)
{
    const double a = left.GetFloat(row);
    const double b = right.GetFloat(row);
    double result = 0;
    switch (op)
    {
    case BinaryOp::kAdd:
        result = a + b;
        break;
    case BinaryOp::kSubtract:
        result = a - b;
        break;
    case BinaryOp::kMultiply:
        result = a * b;
        break;
    case BinaryOp::kDivide:
        if (b == 0)
        {
            return DivisionByZero();
        }
        result = a / b;
        break;
    default:
        return Status(ErrorCode::kInternal, "not a floating-point operator");
    }
    if (!std::isfinite(result))
    {
        return OutOfRangeError(Operation(left, row, op, right), out.Type());
    }
    if (out.Type().Id() == TypeId::kReal)
    {
        const Result<double> real = FloatToReal(result);
        if (!real.IsOk())
        {
            return OutOfRangeError(Operation(left, row, op, right), out.Type());
        }
        result = *real;
    }
    out.SetFloat(row, result == 0 ? 0.0 : result); // no negative zero
    return Status::Ok();
}

// The width of an integer type in bits.
int BitsOf(TypeId type) noexcept
{
    switch (type)
    {
    case TypeId::kSmallInt:
        return 16;
    case TypeId::kInteger:
        return 32;
    default:
        return 64;
    }
}

// x << n or x >> n, as SQLite shifts: a negative n shifts the other way, and shifting by 64 or
// more leaves 0 (or -1, for a negative x shifted right). A left shift wraps around to the type's
// width, so SMALLINT 1 << 15 is -32768.
std::int64_t Shift(std::int64_t x, std::int64_t n, bool left, TypeId type) noexcept
{
    if (n < 0)
    {
        left = !left;
        n = n == std::numeric_limits<std::int64_t>::min() ? 64 : -n;
    }
    if (!left)
    {
        return n >= 64 ? (x < 0 ? -1 : 0) : x >> n; // C++20 shifts signed numbers arithmetically
    }
    if (n >= 64)
    {
        return 0;
    }
    std::uint64_t bits = static_cast<std::uint64_t>(x) << n;
    const int width = BitsOf(type);
    if (width < 64)
    {
        // Keep the low `width` bits and extend their sign.
        const std::uint64_t mask = (std::uint64_t{1} << width) - 1;
        bits &= mask;
        if ((bits >> (width - 1)) != 0)
        {
            bits |= ~mask;
        }
    }
    return static_cast<std::int64_t>(bits);
}

Status ComputeBinary(BinaryOp op, const Vector &left, const Vector &right, std::size_t row,
                     Vector &out)
{
    switch (op)
    {
    case BinaryOp::kAdd:
    case BinaryOp::kSubtract:
    case BinaryOp::kMultiply:
    case BinaryOp::kDivide:
    case BinaryOp::kModulo:
        switch (out.Type().Id())
        {
        case TypeId::kDecimal:
            if (out.Physical() == PhysicalType::kString ||
                left.Physical() == PhysicalType::kString ||
                right.Physical() == PhysicalType::kString)
            {
                return WideDecimalArithmetic(op, left, right, row, out);
            }
            return DecimalArithmetic(op, left, right, row, out);
        case TypeId::kReal:
        case TypeId::kDouble:
            return FloatArithmetic(op, left, right, row, out);
        default:
            return IntegerArithmetic(op, left, right, row, out);
        }
    case BinaryOp::kPower:
    {
        MAPSQL_ASSIGN_OR_RETURN(const double result,
                                PowerOf(left.GetFloat(row), right.GetFloat(row)));
        out.SetFloat(row, result);
        return Status::Ok();
    }
    case BinaryOp::kConcat:
        out.SetString(row, left.GetString(row) + right.GetString(row));
        return Status::Ok();
    case BinaryOp::kBitAnd:
        out.SetInteger(row, left.GetInteger(row) & right.GetInteger(row));
        return Status::Ok();
    case BinaryOp::kBitOr:
        out.SetInteger(row, left.GetInteger(row) | right.GetInteger(row));
        return Status::Ok();
    case BinaryOp::kBitXor:
        out.SetInteger(row, left.GetInteger(row) ^ right.GetInteger(row));
        return Status::Ok();
    case BinaryOp::kShiftLeft:
    case BinaryOp::kShiftRight:
        out.SetInteger(row, Shift(left.GetInteger(row), right.GetInteger(row),
                                  op == BinaryOp::kShiftLeft, out.Type().Id()));
        return Status::Ok();
    case BinaryOp::kEqual:
    case BinaryOp::kNotEqual:
    case BinaryOp::kLess:
    case BinaryOp::kLessEqual:
    case BinaryOp::kGreater:
    case BinaryOp::kGreaterEqual:
        out.SetInteger(row, ComparisonHolds(op, CompareValues(left, row, right, row)) ? 1 : 0);
        return Status::Ok();
    case BinaryOp::kIsDistinctFrom:
    case BinaryOp::kIsNotDistinctFrom:
    case BinaryOp::kAnd:
    case BinaryOp::kOr:
        break;
    }
    return Status(ErrorCode::kInternal, "an operator evaluated as a strict one");
}

// ----- LIKE -----------------------------------------------------------------------------------

using LikeToken = Node::LikeToken;

Result<std::vector<LikeToken>> CompileLike(std::string_view pattern, const std::string *escape)
{
    std::string_view escape_char;
    if (escape != nullptr)
    {
        if (escape->empty() || DecodeUtf8(*escape, 0).length != escape->size())
        {
            return Status(ErrorCode::kDataError, "the ESCAPE of LIKE must be one character, not " +
                                                     TextForMessage(*escape));
        }
        escape_char = *escape;
    }
    std::vector<LikeToken> tokens;
    const auto add_text = [&](std::string_view text)
    {
        if (tokens.empty() || tokens.back().kind != LikeToken::Kind::kText)
        {
            tokens.push_back({LikeToken::Kind::kText, {}});
        }
        tokens.back().text += text;
    };
    for (std::size_t i = 0; i < pattern.size();)
    {
        const std::size_t length = DecodeUtf8(pattern, i).length;
        const std::string_view c = pattern.substr(i, length);
        i += length;
        if (!escape_char.empty() && c == escape_char)
        {
            if (i == pattern.size())
            {
                return Status(ErrorCode::kDataError, "the LIKE pattern " + TextForMessage(pattern) +
                                                         " ends with its escape character");
            }
            const std::size_t next_length = DecodeUtf8(pattern, i).length;
            const std::string_view next = pattern.substr(i, next_length);
            if (next != "%" && next != "_" && next != escape_char)
            {
                return Status(ErrorCode::kDataError,
                              "in the LIKE pattern " + TextForMessage(pattern) +
                                  ", the escape character must come before `%`, `_` or itself");
            }
            add_text(next);
            i += next_length;
        }
        else if (c == "%")
        {
            if (tokens.empty() || tokens.back().kind != LikeToken::Kind::kAny)
            {
                tokens.push_back({LikeToken::Kind::kAny, {}});
            }
        }
        else if (c == "_")
        {
            tokens.push_back({LikeToken::Kind::kOne, {}});
        }
        else
        {
            add_text(c);
        }
    }
    return tokens;
}

// Whether the whole of `text` matches. Greedy matching that backtracks only to the last `%` seen,
// which is enough: a later `%` can absorb whatever an earlier one would have. Positions stay on
// character boundaries, since `_` and the backtracking step move by whole characters.
bool MatchLike(std::string_view text, std::span<const LikeToken> tokens) noexcept
{
    std::size_t at = 0;    // in text
    std::size_t token = 0; // in tokens
    std::size_t star = tokens.size();
    std::size_t star_at = 0;
    while (at < text.size() || token < tokens.size())
    {
        if (token < tokens.size())
        {
            const LikeToken &t = tokens[token];
            switch (t.kind)
            {
            case LikeToken::Kind::kAny:
                star = token++;
                star_at = at;
                continue;
            case LikeToken::Kind::kOne:
                if (at < text.size())
                {
                    at += DecodeUtf8(text, at).length;
                    ++token;
                    continue;
                }
                break;
            case LikeToken::Kind::kText:
                if (text.substr(at).starts_with(t.text))
                {
                    at += t.text.size();
                    ++token;
                    continue;
                }
                break;
            }
        }
        // A mismatch: let the last `%` take one more character, or fail.
        if (star == tokens.size() || star_at >= text.size())
        {
            return false;
        }
        star_at += DecodeUtf8(text, star_at).length;
        at = star_at;
        token = star + 1;
    }
    return true;
}

// ----- The evaluation of one batch -------------------------------------------------------------

class Evaluation
{
public:
    Evaluation(const DataChunk &input, std::span<const ColumnBinding> layout,
               ExecutionContext &context)
        : input_(input), layout_(layout), context_(context)
    {
    }

    Result<const Vector *> Evaluate(Node &node, const Selection &rows)
    {
        node.result.Resize(input_.size);
        // A constant's rows are filled once (Fill), but a node with no rows to compute returns
        // before filling: a batch smaller than the last one would then leave `filled` past the
        // vector's end, and the rows a bigger batch brings back would read as filled, and NULL.
        node.filled = std::min(node.filled, node.result.Size());
        Result<const Vector *> result = Dispatch(node, rows);
        if (!result.IsOk() && node.expr->Span().length > 0)
        {
            return std::move(result).GetStatus().WithSpan(node.expr->Span());
        }
        return result;
    }

private:
    Result<const Vector *> Dispatch(Node &node, const Selection &rows)
    {
        if (node.column != kNoColumn)
        {
            return &input_.columns[node.column];
        }
        if (rows.Count() == 0)
        {
            return &node.result; // nothing to compute, and no subquery to run
        }
        switch (node.expr->Kind())
        {
        case BoundExprKind::kConstant:
            return Constant(node, rows);
        case BoundExprKind::kParameter:
            return Parameter(node, rows);
        case BoundExprKind::kColumnRef:
            return OuterColumn(node, rows);
        case BoundExprKind::kUnary:
            return Unary(node, rows);
        case BoundExprKind::kBinary:
            return Binary(node, rows);
        case BoundExprKind::kCast:
            return CastExpr(node, rows);
        case BoundExprKind::kCase:
            return Case(node, rows);
        case BoundExprKind::kInList:
            return InList(node, rows);
        case BoundExprKind::kLike:
            return Like(node, rows);
        case BoundExprKind::kFunction:
            return Function(node, rows);
        case BoundExprKind::kSubquery:
            return Subquery(node, rows);
        case BoundExprKind::kUserCall:
            return UserCall(node, rows);
        case BoundExprKind::kAggregate:
            break;
        }
        return Status(ErrorCode::kInternal, "an aggregate evaluated as an expression");
    }

    Result<const Vector *> Constant(Node &node, const Selection &)
    {
        return Fill(node, cast<BoundConstant>(node.expr)->GetValue());
    }

    Result<const Vector *> Parameter(Node &node, const Selection &)
    {
        return Fill(node, context_.Parameter(*cast<BoundParameter>(node.expr)));
    }

    // Every row of a constant's vector holds its value; only rows a bigger batch adds are new.
    const Vector *Fill(Node &node, const Value &value)
    {
        Vector &out = node.result;
        node.filled = std::min(node.filled, out.Size());
        for (std::size_t row = node.filled; row < out.Size(); ++row)
        {
            out.SetValue(row, value);
        }
        node.filled = out.Size();
        return &out;
    }

    // A column of an enclosing query's current row: the same value for every row.
    Result<const Vector *> OuterColumn(Node &node, const Selection &rows)
    {
        const auto *ref = cast<BoundColumnRef>(node.expr);
        const std::span<const OuterRow> outer = context_.OuterRows();
        if (ref->Depth() > outer.size())
        {
            return Status(ErrorCode::kInternal, "no enclosing row for " + ref->Name());
        }
        const OuterRow &frame = outer[outer.size() - ref->Depth()];
        for (std::size_t i = 0; i < frame.layout.size(); ++i)
        {
            if (frame.layout[i] == ref->Binding())
            {
                const Vector &column = frame.chunk->columns[i];
                rows.ForEach([&](std::size_t row) { node.result.CopyRow(column, frame.row, row); });
                return &node.result;
            }
        }
        return Status(ErrorCode::kInternal, "the enclosing row has no column " + ref->Name());
    }

    Result<const Vector *> Unary(Node &node, const Selection &rows)
    {
        const auto *unary = cast<BoundUnary>(node.expr);
        MAPSQL_ASSIGN_OR_RETURN(const Vector *operand, Evaluate(*node.children[0], rows));
        const Vector &in = *operand;
        Vector &out = node.result;
        const LogicalType &type = out.Type();
        MAPSQL_RETURN_IF_ERROR(
            ForEachRow(rows,
                       [&](std::size_t row) -> Status
                       {
                           switch (unary->Op())
                           {
                           case UnaryOp::kIsNull:
                               out.SetInteger(row, in.IsNull(row) ? 1 : 0);
                               return Status::Ok();
                           case UnaryOp::kIsNotNull:
                               out.SetInteger(row, in.IsNull(row) ? 0 : 1);
                               return Status::Ok();
                           case UnaryOp::kIsTrue:
                               out.SetInteger(row, IsTrue(in, row) ? 1 : 0);
                               return Status::Ok();
                           case UnaryOp::kIsNotTrue:
                               out.SetInteger(row, IsTrue(in, row) ? 0 : 1);
                               return Status::Ok();
                           case UnaryOp::kIsFalse:
                               out.SetInteger(row, IsFalse(in, row) ? 1 : 0);
                               return Status::Ok();
                           case UnaryOp::kIsNotFalse:
                               out.SetInteger(row, IsFalse(in, row) ? 0 : 1);
                               return Status::Ok();
                           default:
                               break;
                           }
                           if (in.IsNull(row))
                           {
                               out.SetNull(row);
                               return Status::Ok();
                           }
                           switch (unary->Op())
                           {
                           case UnaryOp::kNot:
                               out.SetInteger(row, in.GetInteger(row) != 0 ? 0 : 1);
                               return Status::Ok();
                           case UnaryOp::kBitNot:
                               out.SetInteger(row, ~in.GetInteger(row));
                               return Status::Ok();
                           case UnaryOp::kNegate:
                               if (out.Physical() == PhysicalType::kFloat)
                               {
                                   const double value = in.GetFloat(row);
                                   out.SetFloat(row, value == 0 ? 0.0 : -value);
                                   return Status::Ok();
                               }
                               if (out.Physical() == PhysicalType::kString) // a wide DECIMAL
                               {
                                   Int128 negated;
                                   Int128::Subtract(0, Int128::Decode(in.GetString(row)), negated);
                                   out.SetString(row, negated.Encode());
                                   return Status::Ok();
                               }
                               // A DECIMAL's range is symmetric; an integer type's minimum has no
                               // opposite.
                               if (type.IsInteger() && in.GetInteger(row) == MinOf(type.Id()))
                               {
                                   return OutOfRangeError("-(" + Text(in, row) + ")", type);
                               }
                               out.SetInteger(row, -in.GetInteger(row));
                               return Status::Ok();
                           default:
                               return Status(ErrorCode::kInternal, "an unknown unary operator");
                           }
                       }));
        return &out;
    }

    Result<const Vector *> Binary(Node &node, const Selection &rows)
    {
        const BinaryOp op = cast<BoundBinary>(node.expr)->Op();
        if (op == BinaryOp::kAnd || op == BinaryOp::kOr)
        {
            return Logical(node, rows, op == BinaryOp::kAnd);
        }
        MAPSQL_ASSIGN_OR_RETURN(const Vector *left, Evaluate(*node.children[0], rows));
        MAPSQL_ASSIGN_OR_RETURN(const Vector *right, Evaluate(*node.children[1], rows));
        Vector &out = node.result;
        if (op == BinaryOp::kIsDistinctFrom || op == BinaryOp::kIsNotDistinctFrom)
        {
            rows.ForEach(
                [&](std::size_t row)
                {
                    const bool same = left->IsNull(row) || right->IsNull(row)
                                          ? left->IsNull(row) && right->IsNull(row)
                                          : CompareValues(*left, row, *right, row) == 0;
                    out.SetInteger(row, same == (op == BinaryOp::kIsNotDistinctFrom) ? 1 : 0);
                });
            return &out;
        }
        if (CompareAlike(op, *left, *right, rows, out))
        {
            return &out;
        }
        MAPSQL_RETURN_IF_ERROR(ForEachRow(rows,
                                          [&](std::size_t row)
                                          {
                                              if (left->IsNull(row) || right->IsNull(row))
                                              {
                                                  out.SetNull(row);
                                                  return Status::Ok();
                                              }
                                              return ComputeBinary(op, *left, *right, row, out);
                                          }));
        return &out;
    }

    // AND evaluates its right side only where the left isn't FALSE, and OR only where it isn't
    // TRUE: elsewhere the left side decides.
    Result<const Vector *> Logical(Node &node, const Selection &rows, bool is_and)
    {
        MAPSQL_ASSIGN_OR_RETURN(const Vector *left, Evaluate(*node.children[0], rows));
        const auto decides = [&](std::size_t row)
        { return is_and ? IsFalse(*left, row) : IsTrue(*left, row); };
        const Selection undecided = Where(rows, [&](std::size_t row) { return !decides(row); });
        MAPSQL_ASSIGN_OR_RETURN(const Vector *right, Evaluate(*node.children[1], undecided));
        Vector &out = node.result;
        rows.ForEach(
            [&](std::size_t row)
            {
                if (decides(row) || (is_and ? IsFalse(*right, row) : IsTrue(*right, row)))
                {
                    out.SetInteger(row, is_and ? 0 : 1);
                }
                else if (left->IsNull(row) || right->IsNull(row))
                {
                    out.SetNull(row);
                }
                else
                {
                    out.SetInteger(row, is_and ? 1 : 0);
                }
            });
        return &out;
    }

    Result<const Vector *> CastExpr(Node &node, const Selection &rows)
    {
        MAPSQL_ASSIGN_OR_RETURN(const Vector *operand, Evaluate(*node.children[0], rows));
        MAPSQL_RETURN_IF_ERROR(CastVector(*operand, rows, node.result));
        return &node.result;
    }

    // Each condition is evaluated on the rows no earlier condition took, and each result (and
    // the ELSE) only on the rows it gives the value of.
    Result<const Vector *> Case(Node &node, const Selection &rows)
    {
        const auto *expr = cast<BoundCase>(node.expr);
        Selection remaining = rows;
        for (std::size_t i = 0; i < expr->WhenCount() && remaining.Count() > 0; ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *condition,
                                    Evaluate(*node.children[2 * i], remaining));
            const Selection taken =
                Where(remaining, [&](std::size_t row) { return IsTrue(*condition, row); });
            if (taken.Count() == 0)
            {
                continue;
            }
            remaining = Where(remaining, [&](std::size_t row) { return !IsTrue(*condition, row); });
            MAPSQL_ASSIGN_OR_RETURN(const Vector *result,
                                    Evaluate(*node.children[2 * i + 1], taken));
            CopyRows(*result, taken, node.result);
        }
        if (remaining.Count() > 0)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *otherwise,
                                    Evaluate(*node.children.back(), remaining));
            CopyRows(*otherwise, remaining, node.result);
        }
        return &node.result;
    }

    // x IN (a, b, ...): TRUE on a match; otherwise NULL if x or an element is NULL, else FALSE.
    // Each element is evaluated only on the rows no earlier element matched.
    Result<const Vector *> InList(Node &node, const Selection &rows)
    {
        const bool negated = cast<BoundInList>(node.expr)->IsNegated();
        MAPSQL_ASSIGN_OR_RETURN(const Vector *operand, Evaluate(*node.children[0], rows));
        Vector &out = node.result;
        std::vector<std::uint8_t> saw_null(input_.size, 0);
        rows.ForEach(
            [&](std::size_t row)
            {
                if (operand->IsNull(row))
                {
                    out.SetNull(row);
                }
            });
        Selection undecided = Where(rows, [&](std::size_t row) { return !operand->IsNull(row); });
        for (std::size_t i = 1; i < node.children.size() && undecided.Count() > 0; ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *element, Evaluate(*node.children[i], undecided));
            undecided = Where(undecided,
                              [&](std::size_t row)
                              {
                                  if (element->IsNull(row))
                                  {
                                      saw_null[row] = 1;
                                      return true;
                                  }
                                  if (CompareValues(*operand, row, *element, row) == 0)
                                  {
                                      out.SetInteger(row, negated ? 0 : 1);
                                      return false;
                                  }
                                  return true;
                              });
        }
        undecided.ForEach(
            [&](std::size_t row)
            {
                if (saw_null[row] != 0)
                {
                    out.SetNull(row);
                }
                else
                {
                    out.SetInteger(row, negated ? 1 : 0);
                }
            });
        return &out;
    }

    Result<const Vector *> Like(Node &node, const Selection &rows)
    {
        const auto *like = cast<BoundLike>(node.expr);
        MAPSQL_ASSIGN_OR_RETURN(const Vector *text, Evaluate(*node.children[0], rows));
        MAPSQL_ASSIGN_OR_RETURN(const Vector *pattern, Evaluate(*node.children[1], rows));
        const Vector *escape = nullptr;
        if (like->HasEscape())
        {
            MAPSQL_ASSIGN_OR_RETURN(escape, Evaluate(*node.children[2], rows));
        }
        Vector &out = node.result;
        Node::LikeCache &cache = node.like;
        MAPSQL_RETURN_IF_ERROR(ForEachRow(
            rows,
            [&](std::size_t row) -> Status
            {
                if (text->IsNull(row) || pattern->IsNull(row) ||
                    (escape != nullptr && escape->IsNull(row)))
                {
                    out.SetNull(row);
                    return Status::Ok();
                }
                const std::string &p = pattern->GetString(row);
                const std::string *e = escape != nullptr ? &escape->GetString(row) : nullptr;
                if (!cache.valid || cache.pattern != p || (e != nullptr && cache.escape != *e))
                {
                    cache.valid = false;
                    MAPSQL_ASSIGN_OR_RETURN(cache.tokens, CompileLike(p, e));
                    cache.pattern = p;
                    cache.escape = e != nullptr ? *e : std::string();
                    cache.valid = true;
                }
                const bool match = MatchLike(text->GetString(row), cache.tokens);
                out.SetInteger(row, match != like->IsNegated() ? 1 : 0);
                return Status::Ok();
            }));
        return &out;
    }

    // A function written in SQL, called for each row with that row's arguments (NULLs too: such
    // functions decide for themselves what NULL means).
    Result<const Vector *> UserCall(Node &node, const Selection &rows)
    {
        std::vector<const Vector *> arguments;
        for (const std::unique_ptr<Node> &child : node.children)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *argument, Evaluate(*child, rows));
            arguments.push_back(argument);
        }
        const std::string &name = cast<BoundUserCall>(node.expr)->Name();
        Vector &out = node.result;
        MAPSQL_RETURN_IF_ERROR(ForEachRow(
            rows,
            [&](std::size_t row) -> Status
            {
                std::vector<Value> values;
                for (const Vector *argument : arguments)
                {
                    values.push_back(argument->GetValue(row));
                }
                MAPSQL_ASSIGN_OR_RETURN(const Value result, context_.CallFunction(name, values));
                out.SetValue(row, result);
                return Status::Ok();
            }));
        return &out;
    }

    // Functions are strict: NULL where an argument is NULL, the kernel on the other rows.
    Result<const Vector *> Function(Node &node, const Selection &rows)
    {
        std::vector<const Vector *> arguments;
        for (const std::unique_ptr<Node> &child : node.children)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *argument, Evaluate(*child, rows));
            arguments.push_back(argument);
        }
        const auto has_null = [&](std::size_t row)
        {
            for (const Vector *argument : arguments)
            {
                if (argument->IsNull(row))
                {
                    return true;
                }
            }
            return false;
        };
        Vector &out = node.result;
        const Selection valid = Where(rows,
                                      [&](std::size_t row)
                                      {
                                          if (has_null(row))
                                          {
                                              out.SetNull(row);
                                              return false;
                                          }
                                          return true;
                                      });
        if (valid.Count() > 0)
        {
            const ScalarFunction &function = cast<BoundFunction>(node.expr)->Function();
            MAPSQL_RETURN_IF_ERROR(function.kernel(arguments, valid, out));
        }
        return &out;
    }

    Status RunSubquery(Node &node)
    {
        const auto *subquery = cast<BoundSubquery>(node.expr);
        Node::SubqueryResult &result = node.subquery;
        result = Node::SubqueryResult();
        result.scalar = Value::Null(subquery->Type());
        const SubqueryKind kind = subquery->Subquery();
        MAPSQL_RETURN_IF_ERROR(context_.RunPlan(
            subquery->Plan(),
            [&](const DataChunk &batch) -> Result<bool>
            {
                if (batch.size == 0)
                {
                    return true;
                }
                switch (kind)
                {
                case SubqueryKind::kScalar:
                    if (result.any_rows || batch.size > 1)
                    {
                        return Status(ErrorCode::kDataError,
                                      "a subquery used as a value returned more than one row");
                    }
                    result.scalar = batch.columns[0].GetValue(0);
                    break;
                case SubqueryKind::kExists:
                    result.any_rows = true;
                    return false;
                case SubqueryKind::kIn:
                case SubqueryKind::kNotIn:
                    for (std::size_t row = 0; row < batch.size; ++row)
                    {
                        if (batch.columns[0].IsNull(row))
                        {
                            result.has_null = true;
                            continue;
                        }
                        std::string key;
                        AppendKey(batch.columns[0], row, key);
                        result.keys.insert(std::move(key));
                    }
                    break;
                }
                result.any_rows = true;
                return true;
            },
            &node.kept_run));
        result.done = true;
        return Status::Ok();
    }

    // Sets the row's value from the subquery's result (and, for IN, the operand's value).
    void SubqueryValue(Node &node, const Vector *operand, std::size_t row)
    {
        const Node::SubqueryResult &result = node.subquery;
        Vector &out = node.result;
        switch (cast<BoundSubquery>(node.expr)->Subquery())
        {
        case SubqueryKind::kScalar:
            out.SetValue(row, result.scalar);
            return;
        case SubqueryKind::kExists:
            out.SetInteger(row, result.any_rows ? 1 : 0);
            return;
        case SubqueryKind::kIn:
        case SubqueryKind::kNotIn:
        {
            const bool negated = cast<BoundSubquery>(node.expr)->Subquery() == SubqueryKind::kNotIn;
            if (!result.any_rows)
            {
                out.SetInteger(row, negated ? 1 : 0); // nothing to match, even for a NULL
                return;
            }
            if (operand->IsNull(row))
            {
                out.SetNull(row);
                return;
            }
            std::string key;
            AppendKey(*operand, row, key);
            if (result.keys.contains(key))
            {
                out.SetInteger(row, negated ? 0 : 1);
            }
            else if (result.has_null)
            {
                out.SetNull(row);
            }
            else
            {
                out.SetInteger(row, negated ? 1 : 0);
            }
            return;
        }
        }
    }

    // An uncorrelated subquery runs once and keeps its result; a correlated one runs again for
    // every row, with that row visible to it as the innermost enclosing row.
    Result<const Vector *> Subquery(Node &node, const Selection &rows)
    {
        const Vector *operand = nullptr;
        if (!node.children.empty())
        {
            MAPSQL_ASSIGN_OR_RETURN(operand, Evaluate(*node.children[0], rows));
        }
        if (!cast<BoundSubquery>(node.expr)->IsCorrelated())
        {
            if (!node.subquery.done)
            {
                MAPSQL_RETURN_IF_ERROR(RunSubquery(node));
            }
            rows.ForEach([&](std::size_t row) { SubqueryValue(node, operand, row); });
            return &node.result;
        }
        MAPSQL_RETURN_IF_ERROR(ForEachRow(rows,
                                          [&](std::size_t row)
                                          {
                                              context_.PushOuterRow({&input_, row, layout_});
                                              Status status = RunSubquery(node);
                                              context_.PopOuterRow();
                                              if (status.IsOk())
                                              {
                                                  SubqueryValue(node, operand, row);
                                              }
                                              return status;
                                          }));
        return &node.result;
    }

    const DataChunk &input_;
    std::span<const ColumnBinding> layout_;
    ExecutionContext &context_;
};

Result<std::unique_ptr<Node>> Build(const BoundExpr &expr, std::span<const ColumnBinding> layout)
{
    auto node = std::make_unique<Node>(expr);
    switch (expr.Kind())
    {
    case BoundExprKind::kColumnRef:
    {
        const auto *ref = cast<BoundColumnRef>(&expr);
        if (ref->Depth() > 0)
        {
            break;
        }
        for (std::size_t i = 0; i < layout.size(); ++i)
        {
            if (layout[i] == ref->Binding())
            {
                node->column = i;
            }
        }
        if (node->column == kNoColumn)
        {
            return Status(ErrorCode::kInternal, "the input has no column " + ref->Name() + " (#" +
                                                    std::to_string(ref->Binding().table) + "." +
                                                    std::to_string(ref->Binding().column) + ")");
        }
        break;
    }
    case BoundExprKind::kAggregate:
        return Status(ErrorCode::kInternal,
                      "the aggregate " + expr.ToString() + " was left in an expression");
    default:
        break;
    }
    for (const ExprPtr &child : expr.Children())
    {
        MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<Node> built, Build(*child, layout));
        node->children.push_back(std::move(built));
    }
    return node;
}

} // namespace

const Value &ExecutionContext::Parameter(const BoundParameter &parameter) const noexcept
{
    if (!has_parameters_)
    {
        return parameter.BoundValue();
    }
    // A run gives every parameter of the statement a value (missing ones are NULL), so a kept
    // plan's index is always in range; a NULL of the bound type guards a run that didn't.
    static const Value kMissing;
    return parameter.Index() < parameters_.size() ? parameters_[parameter.Index()] : kMissing;
}

Status ExecutionContext::RunPlan(const LogicalPlan &plan, BatchConsumer consume,
                                 std::unique_ptr<KeptRun> *kept)
{
    if (!run_plan_)
    {
        return Status(ErrorCode::kInternal, "subqueries can't run without an executor");
    }
    return run_plan_(plan, *this, std::move(consume), kept);
}

Result<Value> ExecutionContext::CallFunction(std::string_view name,
                                             std::span<const Value> arguments)
{
    if (!call_function_)
    {
        return Status(ErrorCode::kInternal,
                      "the function " + std::string(name) + " can't be called here");
    }
    return call_function_(name, arguments);
}

Result<ExpressionEvaluator> ExpressionEvaluator::Create(const BoundExpr &expr,
                                                        std::span<const ColumnBinding> layout,
                                                        ExecutionContext &context)
{
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<Node> root, Build(expr, layout));
    return ExpressionEvaluator(std::move(root), layout, context);
}

ExpressionEvaluator::ExpressionEvaluator(std::unique_ptr<Node> root,
                                         std::span<const ColumnBinding> layout,
                                         ExecutionContext &context)
    : root_(std::move(root)), layout_(layout.begin(), layout.end()), context_(&context)
{
}

ExpressionEvaluator::ExpressionEvaluator(ExpressionEvaluator &&) noexcept = default;
ExpressionEvaluator &ExpressionEvaluator::operator=(ExpressionEvaluator &&) noexcept = default;
ExpressionEvaluator::~ExpressionEvaluator() = default;

const LogicalType &ExpressionEvaluator::Type() const noexcept
{
    return root_->expr->Type();
}

namespace
{

// Recursive, as evaluating is: no list of nodes to allocate on every run of a kept plan.
void ResetNode(Node &node) noexcept
{
    node.filled = 0;
    node.subquery = {};
    for (const std::unique_ptr<Node> &child : node.children)
    {
        ResetNode(*child);
    }
}

} // namespace

void ExpressionEvaluator::Reset() noexcept
{
    ResetNode(*root_);
}

Result<const Vector *> ExpressionEvaluator::Evaluate(const DataChunk &input, const Selection &rows)
{
    Evaluation evaluation(input, layout_, *context_);
    return evaluation.Evaluate(*root_, rows);
}

Result<Value> EvaluateConstant(const BoundExpr &expr, ExecutionContext &context)
{
    // The usual index key, `id = ?` or `id = 42`, needs no evaluator.
    if (const auto *constant = dyn_cast<BoundConstant>(&expr))
    {
        return constant->GetValue();
    }
    if (const auto *parameter = dyn_cast<BoundParameter>(&expr))
    {
        return context.Parameter(*parameter);
    }
    // A correlated subquery's key: the enclosing row's column.
    if (const auto *ref = dyn_cast<BoundColumnRef>(&expr); ref != nullptr && ref->Depth() > 0)
    {
        const std::span<const OuterRow> outer = context.OuterRows();
        if (ref->Depth() <= outer.size())
        {
            const OuterRow &frame = outer[outer.size() - ref->Depth()];
            for (std::size_t i = 0; i < frame.layout.size(); ++i)
            {
                if (frame.layout[i] == ref->Binding())
                {
                    return frame.chunk->columns[i].GetValue(frame.row);
                }
            }
        }
    }
    MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator evaluator,
                            ExpressionEvaluator::Create(expr, {}, context));
    DataChunk one_row;
    one_row.size = 1;
    MAPSQL_ASSIGN_OR_RETURN(const Vector *result, evaluator.Evaluate(one_row));
    return result->GetValue(0);
}

void KeepTrue(const Vector &condition, Selection &rows)
{
    rows.KeepIf([&](std::size_t row) { return IsTrue(condition, row); });
}

} // namespace mapsql
