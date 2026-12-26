#include "binder/bound_expr.h"

#include "common/casting.h"
#include "common/sql_text.h"
#include "execution/functions.h"
#include "planner/logical_plan.h"
#include "types/datetime.h"
#include "types/number.h"

namespace mapsql
{
namespace
{

std::vector<ExprPtr> Two(ExprPtr a, ExprPtr b)
{
    std::vector<ExprPtr> children;
    children.push_back(std::move(a));
    children.push_back(std::move(b));
    return children;
}

std::vector<ExprPtr> One(ExprPtr a)
{
    std::vector<ExprPtr> children;
    children.push_back(std::move(a));
    return children;
}

std::string JoinChildren(std::span<const ExprPtr> children, std::size_t first = 0)
{
    std::string text;
    for (std::size_t i = first; i < children.size(); ++i)
    {
        text += (i > first ? ", " : "") + children[i]->ToString();
    }
    return text;
}

} // namespace

BoundExpr::BoundExpr(const BoundExpr &other)
    : kind_(other.kind_), type_(other.type_), span_(other.span_)
{
    children_.reserve(other.children_.size());
    for (const ExprPtr &child : other.children_)
    {
        children_.push_back(child->Clone());
    }
}

bool BoundExpr::Equals(const BoundExpr &other) const
{
    if (kind_ != other.kind_ || !(type_ == other.type_) ||
        children_.size() != other.children_.size() || !SameAttributes(other))
    {
        return false;
    }
    for (std::size_t i = 0; i < children_.size(); ++i)
    {
        if (!children_[i]->Equals(*other.children_[i]))
        {
            return false;
        }
    }
    return true;
}

std::string BoundConstant::ToString() const
{
    if (value_.IsNull())
    {
        return "NULL";
    }
    switch (value_.Type().Id())
    {
    case TypeId::kText:
    case TypeId::kVarchar:
        return QuoteSqlString(value_.GetBytes());
    case TypeId::kDate:
    case TypeId::kTime:
    case TypeId::kTimestamp:
        return "CAST(" + QuoteSqlString(value_.ToString()) + " AS " + value_.Type().ToString() +
               ")";
    default:
        return value_.ToString();
    }
}

BoundUnary::BoundUnary(UnaryOp op, ExprPtr operand, LogicalType type, SourceSpan span)
    : BoundExprNode(type, span, One(std::move(operand))), op_(op)
{
}

std::string BoundUnary::ToString() const
{
    const std::string operand = Child(0).ToString();
    switch (op_)
    {
    case UnaryOp::kNegate:
        return "(-" + operand + ")";
    case UnaryOp::kBitNot:
        return "(~" + operand + ")";
    case UnaryOp::kNot:
        return "(NOT " + operand + ")";
    case UnaryOp::kIsNull:
        return "(" + operand + " IS NULL)";
    case UnaryOp::kIsNotNull:
        return "(" + operand + " IS NOT NULL)";
    case UnaryOp::kIsTrue:
        return "(" + operand + " IS TRUE)";
    case UnaryOp::kIsNotTrue:
        return "(" + operand + " IS NOT TRUE)";
    case UnaryOp::kIsFalse:
        return "(" + operand + " IS FALSE)";
    case UnaryOp::kIsNotFalse:
        return "(" + operand + " IS NOT FALSE)";
    }
    return operand;
}

std::string_view BinaryOpText(BinaryOp op) noexcept
{
    switch (op)
    {
    case BinaryOp::kAdd:
        return "+";
    case BinaryOp::kSubtract:
        return "-";
    case BinaryOp::kMultiply:
        return "*";
    case BinaryOp::kDivide:
        return "/";
    case BinaryOp::kModulo:
        return "%";
    case BinaryOp::kPower:
        return "**";
    case BinaryOp::kConcat:
        return "||";
    case BinaryOp::kBitAnd:
        return "&";
    case BinaryOp::kBitOr:
        return "|";
    case BinaryOp::kBitXor:
        return "^";
    case BinaryOp::kShiftLeft:
        return "<<";
    case BinaryOp::kShiftRight:
        return ">>";
    case BinaryOp::kEqual:
        return "=";
    case BinaryOp::kNotEqual:
        return "<>";
    case BinaryOp::kLess:
        return "<";
    case BinaryOp::kLessEqual:
        return "<=";
    case BinaryOp::kGreater:
        return ">";
    case BinaryOp::kGreaterEqual:
        return ">=";
    case BinaryOp::kIsDistinctFrom:
        return "IS DISTINCT FROM";
    case BinaryOp::kIsNotDistinctFrom:
        return "IS NOT DISTINCT FROM";
    case BinaryOp::kAnd:
        return "AND";
    case BinaryOp::kOr:
        return "OR";
    }
    return "?";
}

bool IsComparison(BinaryOp op) noexcept
{
    switch (op)
    {
    case BinaryOp::kEqual:
    case BinaryOp::kNotEqual:
    case BinaryOp::kLess:
    case BinaryOp::kLessEqual:
    case BinaryOp::kGreater:
    case BinaryOp::kGreaterEqual:
        return true;
    default:
        return false;
    }
}

BoundBinary::BoundBinary(BinaryOp op, ExprPtr left, ExprPtr right, LogicalType type,
                         SourceSpan span)
    : BoundExprNode(type, span, Two(std::move(left), std::move(right))), op_(op)
{
}

std::string BoundBinary::ToString() const
{
    return "(" + Child(0).ToString() + " " + std::string(BinaryOpText(op_)) + " " +
           Child(1).ToString() + ")";
}

BoundCast::BoundCast(ExprPtr operand, LogicalType target, SourceSpan span, bool implicit)
    : BoundExprNode(target, span, One(std::move(operand))), implicit_(implicit)
{
}

std::string BoundCast::ToString() const
{
    return "CAST(" + Child(0).ToString() + " AS " + Type().ToString() + ")";
}

BoundCase::BoundCase(std::vector<ExprPtr> children, LogicalType type, SourceSpan span)
    : BoundExprNode(type, span, std::move(children))
{
}

std::string BoundCase::ToString() const
{
    std::string text = "CASE";
    for (std::size_t i = 0; i < WhenCount(); ++i)
    {
        text += " WHEN " + Condition(i).ToString() + " THEN " + Result(i).ToString();
    }
    return text + " ELSE " + Else().ToString() + " END";
}

BoundInList::BoundInList(std::vector<ExprPtr> children, bool negated, SourceSpan span)
    : BoundExprNode(LogicalType::Boolean(), span, std::move(children)), negated_(negated)
{
}

std::string BoundInList::ToString() const
{
    return "(" + Child(0).ToString() + (negated_ ? " NOT IN (" : " IN (") +
           JoinChildren(Children(), 1) + "))";
}

BoundLike::BoundLike(std::vector<ExprPtr> children, bool negated, SourceSpan span)
    : BoundExprNode(LogicalType::Boolean(), span, std::move(children)), negated_(negated)
{
}

std::string BoundLike::ToString() const
{
    std::string text =
        "(" + Child(0).ToString() + (negated_ ? " NOT LIKE " : " LIKE ") + Child(1).ToString();
    if (HasEscape())
    {
        text += " ESCAPE " + Child(2).ToString();
    }
    return text + ")";
}

BoundFunction::BoundFunction(const ScalarFunction &function, std::vector<ExprPtr> arguments,
                             LogicalType type, SourceSpan span)
    : BoundExprNode(type, span, std::move(arguments)), function_(&function)
{
}

std::string BoundFunction::ToString() const
{
    return std::string(function_->name) + "(" + JoinChildren(Children()) + ")";
}

std::string BoundUserCall::ToString() const
{
    return name_ + "(" + JoinChildren(Children()) + ")";
}

std::string_view AggregateName(AggregateKind kind) noexcept
{
    switch (kind)
    {
    case AggregateKind::kCountStar:
    case AggregateKind::kCount:
        return "count";
    case AggregateKind::kSum:
        return "sum";
    case AggregateKind::kAvg:
        return "avg";
    case AggregateKind::kMin:
        return "min";
    case AggregateKind::kMax:
        return "max";
    }
    return "?";
}

BoundAggregate::BoundAggregate(AggregateKind aggregate, std::vector<ExprPtr> arguments,
                               bool distinct, LogicalType type, SourceSpan span)
    : BoundExprNode(type, span, std::move(arguments)), aggregate_(aggregate), distinct_(distinct)
{
}

std::string BoundAggregate::ToString() const
{
    if (aggregate_ == AggregateKind::kCountStar)
    {
        return "count(*)";
    }
    return std::string(AggregateName(aggregate_)) + "(" + (distinct_ ? "DISTINCT " : "") +
           JoinChildren(Children()) + ")";
}

BoundSubquery::BoundSubquery(SubqueryKind subquery, std::unique_ptr<LogicalPlan> plan,
                             std::vector<ExprPtr> children, LogicalType type, bool correlated,
                             SourceSpan span)
    : BoundExprNode(type, span, std::move(children)), subquery_(subquery), plan_(std::move(plan)),
      correlated_(correlated)
{
}

BoundSubquery::BoundSubquery(const BoundSubquery &other)
    : BoundExprNode(other), subquery_(other.subquery_), plan_(other.plan_->Clone()),
      correlated_(other.correlated_)
{
}

BoundSubquery::~BoundSubquery() = default;

std::unique_ptr<LogicalPlan> BoundSubquery::TakePlan() noexcept
{
    return std::move(plan_);
}

void BoundSubquery::SetPlan(std::unique_ptr<LogicalPlan> &&plan) noexcept
{
    plan_ = std::move(plan);
}

std::string BoundSubquery::ToString() const
{
    switch (subquery_)
    {
    case SubqueryKind::kScalar:
        return "(subquery)";
    case SubqueryKind::kExists:
        return "EXISTS(subquery)";
    case SubqueryKind::kIn:
        return "(" + Child(0).ToString() + " IN (subquery))";
    case SubqueryKind::kNotIn:
        return "(" + Child(0).ToString() + " NOT IN (subquery))";
    }
    return "(subquery)";
}

bool IsConstantExpr(const BoundExpr &expr)
{
    bool constant = true;
    ForEachExpr(expr,
                [&](const BoundExpr &node)
                {
                    if (const auto *column = dyn_cast<BoundColumnRef>(&node))
                    {
                        constant = constant && column->Depth() > 0;
                    }
                    else if (const auto *subquery = dyn_cast<BoundSubquery>(&node))
                    {
                        constant = constant && !subquery->IsCorrelated();
                    }
                    else if (isa<BoundAggregate>(&node))
                    {
                        constant = false;
                    }
                });
    return constant;
}

void CollectBindings(const BoundExpr &expr, std::vector<ColumnBinding> &out)
{
    ForEachExpr(expr,
                [&](const BoundExpr &node)
                {
                    if (const auto *column = dyn_cast<BoundColumnRef>(&node);
                        column != nullptr && column->Depth() == 0)
                    {
                        out.push_back(column->Binding());
                    }
                });
}

void SplitConjunction(ExprPtr expr, std::vector<ExprPtr> &out)
{
    if (auto *binary = dyn_cast<BoundBinary>(expr.get());
        binary != nullptr && binary->Op() == BinaryOp::kAnd)
    {
        std::vector<ExprPtr> &children = binary->MutableChildren();
        SplitConjunction(std::move(children[0]), out);
        SplitConjunction(std::move(children[1]), out);
        return;
    }
    out.push_back(std::move(expr));
}

ExprPtr JoinConjunction(std::vector<ExprPtr> parts)
{
    ExprPtr result;
    for (ExprPtr &part : parts)
    {
        result = result == nullptr
                     ? std::move(part)
                     : std::make_unique<BoundBinary>(BinaryOp::kAnd, std::move(result),
                                                     std::move(part), LogicalType::Boolean());
    }
    return result;
}

namespace
{

bool ReadsNoRows(const BoundExpr &expr, bool parameters)
{
    bool reads_none = true;
    ForEachExpr(expr,
                [&](const BoundExpr &node)
                {
                    switch (node.Kind())
                    {
                    case BoundExprKind::kParameter:
                        reads_none = reads_none && parameters;
                        break;
                    case BoundExprKind::kColumnRef:
                    case BoundExprKind::kSubquery:
                    case BoundExprKind::kUserCall:
                    case BoundExprKind::kAggregate:
                        reads_none = false;
                        break;
                    default:
                        break;
                    }
                });
    return reads_none;
}

} // namespace

bool IsFoldable(const BoundExpr &expr)
{
    return ReadsNoRows(expr, false);
}

bool IsRunConstant(const BoundExpr &expr)
{
    return ReadsNoRows(expr, true);
}

ExprPtr MakeBoolean(bool value)
{
    return std::make_unique<BoundConstant>(Value::Boolean(value));
}

ExprPtr MakeNull(LogicalType type)
{
    return std::make_unique<BoundConstant>(Value::Null(type));
}

} // namespace mapsql
