#pragma once

// The query binder: turns a query's syntax tree into a logical plan, resolving table and column
// names through scopes and binding every expression with the expression binder.
//
// A query binds in the order SQL defines: FROM (scans, joins, derived tables and CTEs), WHERE,
// GROUP BY with aggregates, HAVING, the select list, DISTINCT, ORDER BY and LIMIT. Each node that
// makes columns gets a fresh table index, and expressions refer to columns by binding, so the
// optimizer can move them around (see planner/logical_plan.h).
//
// Names resolve in the innermost query first and then in the enclosing ones; a reference to an
// enclosing query's column has a depth, and makes the subquery it appears in correlated.

#include "common/status.h"
#include "parser/ast.h"
#include "planner/logical_plan.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

class Database;
class ScriptNames;
struct ColumnSchema;

// A statement bound to a plan, with the names of its result columns. An INSERT, UPDATE or
// DELETE without RETURNING still has a plan with rows (the changed ones), but returns none.
struct BoundQuery
{
    PlanPtr plan;
    std::vector<std::string> names;
    bool returns_rows = true;
    // For INSERT and UPDATE, the columns given values; for UPDATE and DELETE, the table index of
    // the scan of the rows they change (whose columns are copied, not read). Privilege checks
    // (engine/privileges.h) need them.
    std::vector<std::uint32_t> written = {};
    std::optional<std::uint32_t> target_scan = std::nullopt;
};

class Binder
{
public:
    // `names` are a script's variables and functions, when the statement is part of one.
    explicit Binder(Database &database, const ScriptNames *names = nullptr) noexcept
        : database_(database), names_(names)
    {
    }

    Result<BoundQuery> BindQuery(const ast::Query &query);

    // An expression on its own, as LET, SET, IF, WHILE and RETURN have them: no columns, but
    // the script's variables, and subqueries. With `condition`, it must be a BOOLEAN (or NULL),
    // `clause` naming it in the error.
    Result<ExprPtr> BindExpression(const ast::Expr &expr, bool condition = false,
                                   std::string_view clause = {});

    // INSERT: its source rows become complete rows of the table's column types, with DEFAULT
    // (or NULL) for the columns not listed. Values convert the way CAST converts numbers, and
    // text to VARCHAR; any other mismatch is a type error.
    Result<BoundQuery> BindInsert(const ast::InsertStmt &statement);
    // UPDATE and DELETE: a scan of the target rows (with their row IDs) and the new rows.
    Result<BoundQuery> BindUpdate(const ast::UpdateStmt &statement);
    Result<BoundQuery> BindDelete(const ast::DeleteStmt &statement);

private:
    Database &database_;
    const ScriptNames *names_;
};

// An expression over one row of a table, such as a CHECK condition: its names are the columns,
// bound as {table_index, position}. Aggregates and subqueries aren't allowed; `clause` names the
// expression in errors ("CHECK"). Errors carry no span, since `sql` isn't the statement's text.
Result<ExprPtr> BindRowExpression(Database &database, std::string_view table_name,
                                  std::span<const ColumnSchema> columns, std::string_view sql,
                                  std::uint32_t table_index, std::string_view clause);

} // namespace mapsql
