#pragma once

// Bound expressions: expressions after the binder has resolved their names and types. Each node
// knows its type, where it came from in the SQL text, and its children. The planner arranges them
// in logical plans, the optimizer rewrites them, and the executor evaluates them over batches.
//
// The hierarchy is owned through std::unique_ptr and uses LLVM-style RTTI (isa/cast/dyn_cast on
// the Kind tag). Every concrete class derives from BoundExprNode<Derived, Kind>, a CRTP base that
// supplies classof() and a Clone() returning std::unique_ptr<BoundExpr>: children live in the
// base class, whose copy constructor clones them, so each class's own copy constructor is all
// Clone() needs.

#include "common/source_text.h"
#include "types/type.h"
#include "types/value.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace mapsql
{

class LogicalPlan;
struct ScalarFunction;

// A column of some plan node's output: the node's table index and the column's position. Nodes
// that make columns (scans, projections, aggregates, ...) each get their own table index from the
// binder, so a column keeps its binding however the optimizer rearranges the plan.
struct ColumnBinding
{
    std::uint32_t table = 0;
    std::uint32_t column = 0;

    auto operator<=>(const ColumnBinding &) const = default;
};

enum class BoundExprKind : std::uint8_t
{
    kConstant,
    kParameter,
    kColumnRef,
    kUnary,
    kBinary,
    kCast,
    kCase,
    kInList,
    kLike,
    kFunction,
    kAggregate,
    kSubquery,
    kUserCall,
};

class BoundExpr
{
public:
    virtual ~BoundExpr() = default;
    BoundExpr &operator=(const BoundExpr &) = delete;

    BoundExprKind Kind() const noexcept { return kind_; }
    const LogicalType &Type() const noexcept { return type_; }
    void SetType(LogicalType type) noexcept { type_ = type; }
    // The SQL text the expression was bound from, for error messages.
    SourceSpan Span() const noexcept { return span_; }

    std::span<const std::unique_ptr<BoundExpr>> Children() const noexcept { return children_; }
    std::vector<std::unique_ptr<BoundExpr>> &MutableChildren() noexcept { return children_; }
    const BoundExpr &Child(std::size_t i) const noexcept { return *children_[i]; }

    virtual std::unique_ptr<BoundExpr> Clone() const = 0;

    // Whether the two compute the same thing: the same kind, the same attributes and equal
    // children. GROUP BY uses this to recognize grouped expressions in the select list.
    bool Equals(const BoundExpr &other) const;

    // The expression as SQL-like text, for EXPLAIN and messages: (o.amount * 2).
    virtual std::string ToString() const = 0;

protected:
    BoundExpr(BoundExprKind kind, LogicalType type, SourceSpan span,
              std::vector<std::unique_ptr<BoundExpr>> children) noexcept
        : kind_(kind), type_(type), span_(span), children_(std::move(children))
    {
    }
    // Copies the node and clones its children.
    BoundExpr(const BoundExpr &other);

    // The attributes beyond kind, type and children; `other` has the same kind.
    virtual bool SameAttributes(const BoundExpr &other) const = 0;

private:
    BoundExprKind kind_;
    LogicalType type_;
    SourceSpan span_;
    std::vector<std::unique_ptr<BoundExpr>> children_;
};

using ExprPtr = std::unique_ptr<BoundExpr>;

// The CRTP base of every concrete bound expression.
template <typename Derived, BoundExprKind K>
class BoundExprNode : public BoundExpr
{
public:
    static constexpr BoundExprKind kKind = K;

    static bool classof(const BoundExpr *expr) noexcept { return expr->Kind() == K; }

    std::unique_ptr<BoundExpr> Clone() const final
    {
        return std::make_unique<Derived>(static_cast<const Derived &>(*this));
    }

protected:
    BoundExprNode(LogicalType type, SourceSpan span, std::vector<ExprPtr> children = {})
        : BoundExpr(K, type, span, std::move(children))
    {
    }
    BoundExprNode(const BoundExprNode &) = default;

    bool SameAttributes(const BoundExpr &other) const final
    {
        return static_cast<const Derived &>(*this).SameAs(static_cast<const Derived &>(other));
    }
};

// ----- The expressions --------------------------------------------------------------------------

class BoundConstant final : public BoundExprNode<BoundConstant, BoundExprKind::kConstant>
{
public:
    BoundConstant(Value value, SourceSpan span = {})
        : BoundExprNode(value.Type(), span), value_(std::move(value))
    {
    }
    const Value &GetValue() const noexcept { return value_; }
    bool SameAs(const BoundConstant &other) const { return value_ == other.value_; }
    std::string ToString() const override;

private:
    Value value_;
};

// A prepared statement's parameter in a plan that is kept between runs: each run gives it a
// value (ExecutionContext::Parameter). It has the type of the value it was bound with, which a
// kept plan's later values must have too. The bound value is kept for what binding itself has to
// compute (a function's constant arguments); running reads the run's value.
class BoundParameter final : public BoundExprNode<BoundParameter, BoundExprKind::kParameter>
{
public:
    BoundParameter(std::uint32_t index, Value bound_value, SourceSpan span = {})
        : BoundExprNode(bound_value.Type(), span), index_(index),
          bound_value_(std::move(bound_value))
    {
    }
    // From 0: the statement's parameter number minus 1.
    std::uint32_t Index() const noexcept { return index_; }
    const Value &BoundValue() const noexcept { return bound_value_; }
    bool SameAs(const BoundParameter &other) const { return index_ == other.index_; }
    std::string ToString() const override { return "?" + std::to_string(index_ + 1); }

private:
    std::uint32_t index_;
    Value bound_value_;
};

// A column of the input, or (with depth > 0) of an enclosing query's current row, which is how
// a correlated subquery sees the outer query.
class BoundColumnRef final : public BoundExprNode<BoundColumnRef, BoundExprKind::kColumnRef>
{
public:
    BoundColumnRef(ColumnBinding binding, LogicalType type, std::string name, SourceSpan span = {},
                   std::uint32_t depth = 0)
        : BoundExprNode(type, span), binding_(binding), name_(std::move(name)), depth_(depth)
    {
    }
    ColumnBinding Binding() const noexcept { return binding_; }
    void SetBinding(ColumnBinding binding) noexcept { binding_ = binding; }
    const std::string &Name() const noexcept { return name_; }
    std::uint32_t Depth() const noexcept { return depth_; }
    void SetDepth(std::uint32_t depth) noexcept { depth_ = depth; }
    bool SameAs(const BoundColumnRef &other) const
    {
        return binding_ == other.binding_ && depth_ == other.depth_;
    }
    std::string ToString() const override { return name_; }

private:
    ColumnBinding binding_;
    std::string name_; // as the query wrote it, for EXPLAIN: o.amount
    std::uint32_t depth_;
};

enum class UnaryOp : std::uint8_t
{
    kNegate,
    kBitNot,
    kNot,
    kIsNull,
    kIsNotNull,
    kIsTrue,
    kIsNotTrue,
    kIsFalse,
    kIsNotFalse,
};

class BoundUnary final : public BoundExprNode<BoundUnary, BoundExprKind::kUnary>
{
public:
    BoundUnary(UnaryOp op, ExprPtr operand, LogicalType type, SourceSpan span = {});
    UnaryOp Op() const noexcept { return op_; }
    bool SameAs(const BoundUnary &other) const { return op_ == other.op_; }
    std::string ToString() const override;

private:
    UnaryOp op_;
};

enum class BinaryOp : std::uint8_t
{
    kAdd,
    kSubtract,
    kMultiply,
    kDivide,
    kModulo,
    kPower,
    kConcat,
    kBitAnd,
    kBitOr,
    kBitXor,
    kShiftLeft,
    kShiftRight,
    kEqual,
    kNotEqual,
    kLess,
    kLessEqual,
    kGreater,
    kGreaterEqual,
    kIsDistinctFrom,
    kIsNotDistinctFrom,
    kAnd,
    kOr,
};

// How the operator is written: "+", "IS DISTINCT FROM", "AND".
std::string_view BinaryOpText(BinaryOp op) noexcept;
bool IsComparison(BinaryOp op) noexcept;

class BoundBinary final : public BoundExprNode<BoundBinary, BoundExprKind::kBinary>
{
public:
    BoundBinary(BinaryOp op, ExprPtr left, ExprPtr right, LogicalType type, SourceSpan span = {});
    BinaryOp Op() const noexcept { return op_; }
    bool SameAs(const BoundBinary &other) const { return op_ == other.op_; }
    std::string ToString() const override;

private:
    BinaryOp op_;
};

// CAST(x AS type), written by the query or added by the binder to widen a number.
class BoundCast final : public BoundExprNode<BoundCast, BoundExprKind::kCast>
{
public:
    BoundCast(ExprPtr operand, LogicalType target, SourceSpan span = {}, bool implicit = false);
    bool IsImplicit() const noexcept { return implicit_; }
    bool SameAs(const BoundCast &) const { return true; } // the target is the type
    std::string ToString() const override;

private:
    bool implicit_;
};

// CASE WHEN c1 THEN r1 ... ELSE e END. Children: c1, r1, c2, r2, ..., e (a NULL constant when
// the query has no ELSE). The simple form CASE x WHEN v ... is bound as CASE WHEN x = v ...
class BoundCase final : public BoundExprNode<BoundCase, BoundExprKind::kCase>
{
public:
    BoundCase(std::vector<ExprPtr> children, LogicalType type, SourceSpan span = {});
    std::size_t WhenCount() const noexcept { return (Children().size() - 1) / 2; }
    const BoundExpr &Condition(std::size_t i) const noexcept { return Child(2 * i); }
    const BoundExpr &Result(std::size_t i) const noexcept { return Child(2 * i + 1); }
    const BoundExpr &Else() const noexcept { return Child(Children().size() - 1); }
    bool SameAs(const BoundCase &) const { return true; }
    std::string ToString() const override;
};

// x [NOT] IN (a, b, ...). Children: x, then the list.
class BoundInList final : public BoundExprNode<BoundInList, BoundExprKind::kInList>
{
public:
    BoundInList(std::vector<ExprPtr> children, bool negated, SourceSpan span = {});
    bool IsNegated() const noexcept { return negated_; }
    bool SameAs(const BoundInList &other) const { return negated_ == other.negated_; }
    std::string ToString() const override;

private:
    bool negated_;
};

// x [NOT] LIKE pattern [ESCAPE e]. Children: x, pattern, and e if written.
class BoundLike final : public BoundExprNode<BoundLike, BoundExprKind::kLike>
{
public:
    BoundLike(std::vector<ExprPtr> children, bool negated, SourceSpan span = {});
    bool IsNegated() const noexcept { return negated_; }
    bool HasEscape() const noexcept { return Children().size() == 3; }
    bool SameAs(const BoundLike &other) const { return negated_ == other.negated_; }
    std::string ToString() const override;

private:
    bool negated_;
};

// A call of a scalar function such as abs(x) or lower(name).
class BoundFunction final : public BoundExprNode<BoundFunction, BoundExprKind::kFunction>
{
public:
    BoundFunction(const ScalarFunction &function, std::vector<ExprPtr> arguments, LogicalType type,
                  SourceSpan span = {});
    const ScalarFunction &Function() const noexcept { return *function_; }
    bool SameAs(const BoundFunction &other) const { return function_ == other.function_; }
    std::string ToString() const override;

private:
    const ScalarFunction *function_;
};

enum class AggregateKind : std::uint8_t
{
    kCountStar,
    kCount,
    kSum,
    kAvg,
    kMin,
    kMax,
};

std::string_view AggregateName(AggregateKind kind) noexcept;

// An aggregate call: count(*), sum(DISTINCT x), ... Children: the argument (none for count(*)).
// The planner moves aggregates into an aggregate node, leaving column references in their place.
class BoundAggregate final : public BoundExprNode<BoundAggregate, BoundExprKind::kAggregate>
{
public:
    BoundAggregate(AggregateKind aggregate, std::vector<ExprPtr> arguments, bool distinct,
                   LogicalType type, SourceSpan span = {});
    AggregateKind Aggregate() const noexcept { return aggregate_; }
    bool IsDistinct() const noexcept { return distinct_; }
    bool SameAs(const BoundAggregate &other) const
    {
        return aggregate_ == other.aggregate_ && distinct_ == other.distinct_;
    }
    std::string ToString() const override;

private:
    AggregateKind aggregate_;
    bool distinct_;
};

enum class SubqueryKind : std::uint8_t
{
    kScalar, // (SELECT ...) as a value
    kExists, // EXISTS (SELECT ...)
    kIn,     // x IN (SELECT ...); x is the only child
    kNotIn,  // x NOT IN (SELECT ...)
};

// A subquery used in an expression. It may refer to the enclosing queries' columns (through
// column references with a depth), in which case it is evaluated again for every row.
class BoundSubquery final : public BoundExprNode<BoundSubquery, BoundExprKind::kSubquery>
{
public:
    BoundSubquery(SubqueryKind subquery, std::unique_ptr<LogicalPlan> plan,
                  std::vector<ExprPtr> children, LogicalType type, bool correlated,
                  SourceSpan span = {});
    BoundSubquery(const BoundSubquery &other);
    ~BoundSubquery() override;

    SubqueryKind Subquery() const noexcept { return subquery_; }
    const LogicalPlan &Plan() const noexcept { return *plan_; }
    LogicalPlan &MutablePlan() noexcept { return *plan_; }
    // Takes the plan out, for a pass that rewrites it; put the result back with SetPlan().
    std::unique_ptr<LogicalPlan> TakePlan() noexcept;
    void SetPlan(std::unique_ptr<LogicalPlan> &&plan) noexcept;
    bool IsCorrelated() const noexcept { return correlated_; }
    bool SameAs(const BoundSubquery &other) const { return this == &other; }
    std::string ToString() const override;

private:
    SubqueryKind subquery_;
    std::unique_ptr<LogicalPlan> plan_;
    bool correlated_;
};

// A call of a function written in SQL (CREATE FUNCTION). The arguments have the parameters'
// types; the executor runs the function's body for each row through ExecutionContext.
class BoundUserCall final : public BoundExprNode<BoundUserCall, BoundExprKind::kUserCall>
{
public:
    BoundUserCall(std::string name, std::vector<ExprPtr> arguments, LogicalType type,
                  SourceSpan span = {})
        : BoundExprNode(type, span, std::move(arguments)), name_(std::move(name))
    {
    }
    const std::string &Name() const noexcept { return name_; }
    bool SameAs(const BoundUserCall &other) const { return name_ == other.name_; }
    std::string ToString() const override;

private:
    std::string name_;
};

// ----- Helpers ------------------------------------------------------------------------------

// Calls `visit` on `expr` and every expression below it (subquery plans excluded), parents
// before children.
template <typename Visit>
void ForEachExpr(const BoundExpr &expr, Visit &&visit)
{
    visit(expr);
    for (const ExprPtr &child : expr.Children())
    {
        ForEachExpr(*child, visit);
    }
}

// Whether the expression reads no columns of its input (no depth-0 column references), so it
// has one value for every row. Subqueries count as reading input when they are correlated.
bool IsConstantExpr(const BoundExpr &expr);

// The bindings of the depth-0 column references in `expr`.
void CollectBindings(const BoundExpr &expr, std::vector<ColumnBinding> &out);

// Splits a condition into the parts joined by AND: a AND (b AND c) gives a, b, c.
void SplitConjunction(ExprPtr expr, std::vector<ExprPtr> &out);
// Joins conditions with AND; nullptr for none.
ExprPtr JoinConjunction(std::vector<ExprPtr> parts);

// Whether the expression can be evaluated while binding: no columns at any depth, no subqueries,
// no user functions and no aggregates.
bool IsFoldable(const BoundExpr &expr);
// Whether an expression is the same for every row of one run: foldable, or made of parameters
// and constants (`? + 1`), so an index can look it up.
bool IsRunConstant(const BoundExpr &expr);

// A BOOLEAN constant, and the NULL of a type.
ExprPtr MakeBoolean(bool value);
ExprPtr MakeNull(LogicalType type);

} // namespace mapsql
