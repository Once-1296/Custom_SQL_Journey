#include "binder/type_rules.h"

#include <algorithm>

namespace mapsql
{
namespace
{

// Integers widen to DECIMAL, and DECIMAL to DOUBLE; REAL only to DOUBLE.
int Rank(const LogicalType &type) noexcept
{
    switch (type.Id())
    {
    case TypeId::kSmallInt:
        return 1;
    case TypeId::kInteger:
        return 2;
    case TypeId::kBigInt:
        return 3;
    case TypeId::kDecimal:
        return 4;
    case TypeId::kReal:
        return 5;
    case TypeId::kDouble:
        return 6;
    default:
        return 0;
    }
}

// The most digits a DECIMAL computed from these may have: 38 once one is wide.
int DecimalLimit(const LogicalType &a, const LogicalType &b) noexcept
{
    return a.IsWideDecimal() || b.IsWideDecimal() ? kMaxWideDecimalPrecision : kMaxDecimalPrecision;
}

LogicalType CommonDecimal(const LogicalType &a, const LogicalType &b) noexcept
{
    const LogicalType x = AsDecimal(a);
    const LogicalType y = AsDecimal(b);
    const int limit = DecimalLimit(x, y);
    const int scale = std::max(x.Scale(), y.Scale());
    const int whole = std::max(x.Precision() - x.Scale(), y.Precision() - y.Scale());
    return LogicalType::Decimal(std::min(limit, std::max(1, whole + scale)),
                                std::min(scale, limit));
}

std::optional<LogicalType> CommonNumeric(const LogicalType &a, const LogicalType &b)
{
    if (a == b)
    {
        return a;
    }
    if (IsFloat(a) || IsFloat(b))
    {
        // REAL meets only REAL as REAL; anything else makes DOUBLE.
        return a.Id() == TypeId::kReal && b.Id() == TypeId::kReal ? LogicalType::Real()
                                                                  : LogicalType::Double();
    }
    if (a.Id() == TypeId::kDecimal || b.Id() == TypeId::kDecimal)
    {
        return CommonDecimal(a, b);
    }
    return Rank(a) >= Rank(b) ? a : b;
}

std::string Names(BinaryOp op, const LogicalType &left, const LogicalType &right)
{
    return "`" + std::string(BinaryOpText(op)) + "` can't combine " + left.ToString() + " and " +
           right.ToString();
}

} // namespace

bool IsNull(const LogicalType &type) noexcept
{
    return type.Id() == TypeId::kInvalid;
}

bool IsNumeric(const LogicalType &type) noexcept
{
    return Rank(type) > 0;
}

bool IsFloat(const LogicalType &type) noexcept
{
    return type.Id() == TypeId::kReal || type.Id() == TypeId::kDouble;
}

LogicalType AsDecimal(const LogicalType &type) noexcept
{
    switch (type.Id())
    {
    case TypeId::kSmallInt:
        return LogicalType::Decimal(5, 0);
    case TypeId::kInteger:
        return LogicalType::Decimal(10, 0);
    case TypeId::kBigInt:
        return LogicalType::Decimal(kMaxDecimalPrecision, 0);
    default:
        return type;
    }
}

std::optional<LogicalType> CommonType(const LogicalType &a, const LogicalType &b)
{
    if (IsNull(a))
    {
        return b;
    }
    if (IsNull(b))
    {
        return a;
    }
    if (IsNumeric(a) && IsNumeric(b))
    {
        return CommonNumeric(a, b);
    }
    if (a.IsText() && b.IsText())
    {
        if (a.Id() == TypeId::kVarchar && b.Id() == TypeId::kVarchar)
        {
            return LogicalType::Varchar(std::max(a.MaxLength(), b.MaxLength()));
        }
        return LogicalType::Text();
    }
    if ((a.Id() == TypeId::kDate && b.Id() == TypeId::kTimestamp) ||
        (a.Id() == TypeId::kTimestamp && b.Id() == TypeId::kDate))
    {
        return LogicalType::Timestamp();
    }
    if (a.Id() == b.Id())
    {
        return a;
    }
    return std::nullopt;
}

Result<OperatorTypes> ArithmeticTypes(BinaryOp op, const LogicalType &left_type,
                                      const LogicalType &right_type)
{
    // An untyped NULL takes the other operand's type; two of them act as BIGINTs (as TEXTs for
    // `||`).
    LogicalType left = IsNull(left_type) ? right_type : left_type;
    LogicalType right = IsNull(right_type) ? left : right_type;
    if (IsNull(left))
    {
        left = right = op == BinaryOp::kConcat ? LogicalType::Text() : LogicalType::BigInt();
    }
    if (op == BinaryOp::kConcat)
    {
        if (left.IsText() && right.IsText())
        {
            return OperatorTypes{left, right, LogicalType::Text()};
        }
        if (left.Id() == TypeId::kBlob && right.Id() == TypeId::kBlob)
        {
            return OperatorTypes{left, right, LogicalType::Blob()};
        }
        return Status(ErrorCode::kTypeError,
                      Names(op, left_type, right_type) + "; it joins two TEXTs or two BLOBs");
    }
    if (!IsNumeric(left) || !IsNumeric(right))
    {
        return Status(ErrorCode::kTypeError,
                      Names(op, left_type, right_type) + "; it needs numbers");
    }
    const LogicalType common = *CommonNumeric(left, right);
    switch (op)
    {
    case BinaryOp::kPower:
        return OperatorTypes{LogicalType::Double(), LogicalType::Double(), LogicalType::Double()};
    case BinaryOp::kModulo:
    case BinaryOp::kBitAnd:
    case BinaryOp::kBitOr:
    case BinaryOp::kBitXor:
    case BinaryOp::kShiftLeft:
    case BinaryOp::kShiftRight:
        if (!left.IsInteger() || !right.IsInteger())
        {
            return Status(ErrorCode::kTypeError,
                          Names(op, left_type, right_type) + "; it needs integers");
        }
        if (op == BinaryOp::kShiftLeft || op == BinaryOp::kShiftRight)
        {
            return OperatorTypes{left, LogicalType::BigInt(), left};
        }
        return OperatorTypes{common, common, common};
    case BinaryOp::kAdd:
    case BinaryOp::kSubtract:
        if (common.Id() == TypeId::kDecimal)
        {
            // Both at the larger scale; the result has room for a carry.
            const LogicalType l = AsDecimal(left);
            const LogicalType r = AsDecimal(right);
            const int limit = DecimalLimit(l, r);
            const int scale = std::max(l.Scale(), r.Scale());
            const auto widened = [&](const LogicalType &type)
            {
                const int cap =
                    type.IsWideDecimal() ? kMaxWideDecimalPrecision : kMaxDecimalPrecision;
                return LogicalType::Decimal(std::min(cap, type.Precision() - type.Scale() + scale),
                                            scale);
            };
            const int whole = std::max(l.Precision() - l.Scale(), r.Precision() - r.Scale());
            return OperatorTypes{widened(l), widened(r),
                                 LogicalType::Decimal(std::min(limit, whole + scale + 1), scale)};
        }
        return OperatorTypes{common, common, common};
    case BinaryOp::kMultiply:
        if (common.Id() == TypeId::kDecimal)
        {
            const LogicalType l = AsDecimal(left);
            const LogicalType r = AsDecimal(right);
            const int limit = DecimalLimit(l, r);
            return OperatorTypes{
                l, r,
                LogicalType::Decimal(std::min(limit, l.Precision() + r.Precision()),
                                     std::min(limit, l.Scale() + r.Scale()))};
        }
        return OperatorTypes{common, common, common};
    case BinaryOp::kDivide:
        if (common.Id() == TypeId::kDecimal)
        {
            const LogicalType l = AsDecimal(left);
            const LogicalType r = AsDecimal(right);
            const int limit = DecimalLimit(l, r);
            const int scale = std::min(limit, std::max({6, l.Scale(), r.Scale()}));
            return OperatorTypes{l, r, LogicalType::Decimal(limit, scale)};
        }
        return OperatorTypes{common, common, common};
    default:
        return Status(ErrorCode::kInternal, "not an arithmetic operator");
    }
}

Result<OperatorTypes> ComparisonTypes(const LogicalType &left_type, const LogicalType &right_type)
{
    LogicalType left = IsNull(left_type) ? right_type : left_type;
    LogicalType right = IsNull(right_type) ? left : right_type;
    if (IsNull(left))
    {
        left = right = LogicalType::Boolean(); // NULL = NULL: any type will do
    }
    if (IsNumeric(left) && IsNumeric(right))
    {
        // Floats compare as floats, and a wide DECIMAL with the other side made one too (at the
        // larger scale); other numbers compare exactly as they are, whatever their scales.
        if (IsFloat(left) || IsFloat(right) || left.IsWideDecimal() || right.IsWideDecimal())
        {
            LogicalType common = *CommonNumeric(left, right);
            if (common.Id() == TypeId::kDecimal)
            {
                common = LogicalType::Decimal(kMaxWideDecimalPrecision, common.Scale());
            }
            return OperatorTypes{common, common, LogicalType::Boolean()};
        }
        return OperatorTypes{left, right, LogicalType::Boolean()};
    }
    if ((left.IsText() && right.IsText()) || left == right ||
        (left.Id() == right.Id() && left.Id() != TypeId::kInvalid))
    {
        return OperatorTypes{left, right, LogicalType::Boolean()};
    }
    if (const std::optional<LogicalType> common = CommonType(left, right);
        common && common->Id() == TypeId::kTimestamp)
    {
        return OperatorTypes{*common, *common, LogicalType::Boolean()};
    }
    return Status(ErrorCode::kTypeError,
                  "can't compare " + left_type.ToString() + " with " + right_type.ToString());
}

} // namespace mapsql
