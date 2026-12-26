#pragma once

// Binding expressions: turning the syntax tree's expressions into bound expressions with resolved
// names and checked types, as docs/reference/types.md defines them.
//
// The binder inserts the implicit conversions the type rules call for (as BoundCasts marked
// implicit) and rewrites the forms the executor has no node for:
// - BETWEEN becomes x >= a AND x <= b (NOT BETWEEN: x < a OR x > b);
// - the simple CASE x WHEN v ... becomes CASE WHEN x = v ...;
// - coalesce(a, b, ...) becomes CASE WHEN a IS NOT NULL THEN a ... ELSE last END, and nullif(a, b)
//   CASE WHEN a = b THEN NULL ELSE a END;
// - typeof(x) becomes a TEXT constant;
// - a minus sign before a number literal is folded into the literal, so -9223372036854775808 fits.
//
// Errors point at the SQL text they are about (Status::Span).

#include "binder/bound_expr.h"
#include "common/status.h"
#include "parser/ast.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mapsql
{

struct RoutineSchema;

// The names a script adds to those of the query: variables (LET, FOR), the rows FOR loops over,
// the error a CATCH block handles, and the functions written in SQL. The interpreter implements it.
class ScriptNames
{
public:
    virtual ~ScriptNames() = default;

    // A variable's current value (of the variable's type), or nullptr.
    virtual const Value *Variable(std::string_view name) const = 0;
    // A FOR loop's row variable: whether `name` is one, and its field's value (or nullptr).
    virtual bool IsRow(std::string_view name) const = 0;
    virtual const Value *Field(std::string_view row, std::string_view field) const = 0;
    // Inside CATCH, the error being handled.
    virtual const Status *CaughtError() const = 0;
    // A function written in SQL, or nullptr.
    virtual const RoutineSchema *Function(std::string_view name) const = 0;
    // The value of the prepared statement's parameter whose token starts at `offset` (NULL if
    // it wasn't given one), or nullptr outside a prepared statement.
    virtual const Value *Parameter(std::uint32_t /*offset*/) const { return nullptr; }
    // For a plan that is kept between runs: the index (from 0) to bind that parameter as a
    // BoundParameter, which each run gives a value, or nullopt to bind its value as a constant.
    virtual std::optional<std::uint32_t> ParameterSlot(std::uint32_t /*offset*/) const
    {
        return std::nullopt;
    }
    // Binding used a parameter's value (a function's constant argument, a NULL), so the plan
    // can't be kept for other values.
    virtual void NoteParameterValueUsed() const {}
};

// What expression binding needs from the query around it: the columns names refer to, and the
// binding of subqueries. The query binder implements it.
class ExpressionScope
{
public:
    virtual ~ExpressionScope() = default;

    // A column reference: `amount` or `o.amount`. kNotFound or an ambiguity error if it names no
    // single column.
    virtual Result<ExprPtr> BindColumn(const ast::NameRef &name) = 0;

    // A subquery used as a value, in EXISTS, or in IN (with `operand` the bound left side). For
    // IN, the subquery's column must end up with the operand's type, casting one of them.
    virtual Result<ExprPtr> BindSubquery(SubqueryKind kind, const ast::Query &query,
                                         ExprPtr operand, SourceSpan span) = 0;

    // The script's names, when the expression is part of a script; nullptr otherwise.
    virtual const ScriptNames *Names() const noexcept { return nullptr; }
};

class ExpressionBinder
{
public:
    // Without a scope, no names are known and subqueries can't be bound.
    explicit ExpressionBinder(ExpressionScope *scope = nullptr) noexcept : scope_(scope) {}

    // Whether aggregates such as sum(x) may appear, and if not, where the expression is for the
    // error message: "aggregates aren't allowed in WHERE". Not allowed by default.
    void AllowAggregates() noexcept { aggregate_clause_.clear(); }
    void ForbidAggregates(std::string clause) { aggregate_clause_ = std::move(clause); }

    Result<ExprPtr> Bind(const ast::Expr &expr);

    // Binds a condition, which must be a BOOLEAN (or NULL): `clause` names it for the error
    // message, such as "WHERE".
    Result<ExprPtr> BindCondition(const ast::Expr &expr, std::string_view clause);

private:
    Result<ExprPtr> BindLiteral(const ast::Literal &literal, bool negative = false);
    Result<ExprPtr> BindPrefix(const ast::PrefixExpr &prefix);
    Result<ExprPtr> BindBinary(const ast::BinaryExpr &binary);
    Result<ExprPtr> BindCast(const ast::CastExpr &cast);
    Result<ExprPtr> BindCall(const ast::CallExpr &call);
    Result<ExprPtr> BindAggregate(const ast::CallExpr &call, AggregateKind kind);
    Result<ExprPtr> BindCase(const ast::CaseExpr &expr);
    Result<ExprPtr> BindBetween(const ast::BetweenExpr &between);
    Result<ExprPtr> BindIn(const ast::InExpr &in);
    Result<ExprPtr> BindLike(const ast::LikeExpr &like);
    Result<ExprPtr> BindIs(const ast::IsExpr &is);
    Result<ExprPtr> BindSubquery(SubqueryKind kind, const std::optional<ast::Query> &query,
                                 ExprPtr operand, SourceSpan span);

    ExpressionScope *scope_;
    std::string aggregate_clause_ = "this expression";
    bool in_aggregate_ = false;
};

// `expr` converted to `type`: itself if it has that type already, a NULL of the type for a NULL
// constant, and otherwise an implicit BoundCast. The caller has checked that the conversion is
// allowed.
ExprPtr ImplicitCast(ExprPtr expr, const LogicalType &type);

// `value` converted to `type` for an assignment (a column of INSERT or UPDATE, a variable, a
// parameter): as CAST converts numbers to numbers and text to text, and DATE and TIMESTAMP into
// each other; any other type is a kTypeError "<target> is DATE and can't take a TEXT", with a
// hint to CAST when CAST could.
Result<ExprPtr> ConvertForAssignment(ExprPtr value, const LogicalType &type,
                                     std::string_view target);

// A binary operation with its operands converted as the type rules require: arithmetic, `||`,
// bitwise operators, comparisons, IS [NOT] DISTINCT FROM, AND and OR. kTypeError (pointing at
// `span`) when the operator doesn't take the operands' types.
Result<ExprPtr> MakeBinary(BinaryOp op, ExprPtr left, ExprPtr right, SourceSpan span);

} // namespace mapsql
