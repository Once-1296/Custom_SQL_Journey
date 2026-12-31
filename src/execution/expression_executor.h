#pragma once

// Evaluating bound expressions over batches of rows.
//
// An ExpressionEvaluator is built once per expression and operator, and then evaluates batch after
// batch. It mirrors the bound expression with a tree of nodes, each with its own result Vector,
// and resolves every column reference to a position in the input batch when it is built, so the
// per-batch work is only the arithmetic.
//
// Evaluation computes only the rows of a Selection, and the rows outside it are unspecified. This
// is how AND, OR, CASE and IN evaluate a part only for the rows that reach it: in
// CASE WHEN x = 0 THEN 0 ELSE 1 / x END the division never sees a row where x is 0.

#include "binder/bound_expr.h"
#include "common/status.h"
#include "execution/vector.h"
#include "types/value.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace mapsql
{

class Database;
class LogicalPlan;
class ExecutionContext;

// The current row of an enclosing query, which a correlated subquery reads through column
// references with a depth.
struct OuterRow
{
    const DataChunk *chunk = nullptr;
    std::size_t row = 0;
    std::span<const ColumnBinding> layout; // the binding of each column of `chunk`
};

// Receives the batches a plan produces. Returns whether it wants more: false stops the plan.
using BatchConsumer = std::function<Result<bool>(const DataChunk &batch)>;
// What a plan runner may keep between runs of one subquery (the executor: the operators it
// built, when they can run again), held by the evaluator that runs it.
class KeptRun
{
public:
    virtual ~KeptRun() = default;
};
// Runs a plan to completion (or until the consumer says stop), with `context` available to the
// plan's expressions. The executor provides this, which keeps expressions independent of the
// operators that run them. `kept`, if not null, is the caller's place for a KeptRun of this
// plan, the same each time it runs the plan with the same context.
using PlanRunner = std::function<Status(const LogicalPlan &plan, ExecutionContext &context,
                                        BatchConsumer, std::unique_ptr<KeptRun> *kept)>;
// Calls a function written in SQL with the arguments of one row. The engine's interpreter
// provides this.
using FunctionCaller =
    std::function<Result<Value>(std::string_view name, std::span<const Value> arguments)>;

// What evaluation needs beyond the input batch: the database, the enclosing queries' current
// rows, and a way to run subqueries.
class ExecutionContext
{
public:
    explicit ExecutionContext(Database *database = nullptr, PlanRunner run_plan = {})
        : database_(database), run_plan_(std::move(run_plan))
    {
    }

    Database *GetDatabase() const noexcept { return database_; }

    // A column reference of depth d reads OuterRows()[size - d]: depth 1 is the innermost
    // enclosing query.
    std::span<const OuterRow> OuterRows() const noexcept { return outer_rows_; }
    void PushOuterRow(OuterRow row) { outer_rows_.push_back(row); }
    void PopOuterRow() noexcept { outer_rows_.pop_back(); }

    // kInternal when no runner was given.
    Status RunPlan(const LogicalPlan &plan, BatchConsumer consume,
                   std::unique_ptr<KeptRun> *kept = nullptr);

    // A kept plan's parameter values for this run (BoundParameter). Without them, a parameter
    // has the value it was bound with, which is what binding computes with.
    void SetParameters(std::span<const Value> values) noexcept
    {
        parameters_ = values;
        has_parameters_ = true;
    }
    const Value &Parameter(const BoundParameter &parameter) const noexcept;
    // A batch's rows of parameter values (Session::ExecuteBatch): a VALUES makes its row once
    // for each, with the row as the parameters. Empty outside a batch.
    void SetParameterRows(std::span<const std::vector<Value>> rows) noexcept
    {
        parameter_rows_ = rows;
    }
    std::span<const std::vector<Value>> ParameterRows() const noexcept { return parameter_rows_; }

    void SetFunctionCaller(FunctionCaller call) { call_function_ = std::move(call); }
    const FunctionCaller &GetFunctionCaller() const noexcept { return call_function_; }
    // kInternal when no caller was given.
    Result<Value> CallFunction(std::string_view name, std::span<const Value> arguments);

private:
    Database *database_;
    PlanRunner run_plan_;
    FunctionCaller call_function_;
    std::vector<OuterRow> outer_rows_;
    std::span<const Value> parameters_;
    bool has_parameters_ = false;
    std::span<const std::vector<Value>> parameter_rows_;
};

class ExpressionEvaluator
{
public:
    // Prepares `expr` (which must outlive the evaluator) for batches whose columns have the
    // bindings `layout`. kInternal if the expression reads a column the layout lacks, or holds an
    // aggregate (the planner replaces those with columns of an aggregate node).
    static Result<ExpressionEvaluator>
    Create(const BoundExpr &expr, std::span<const ColumnBinding> layout, ExecutionContext &context);

    ExpressionEvaluator(ExpressionEvaluator &&) noexcept;
    ExpressionEvaluator &operator=(ExpressionEvaluator &&) noexcept;
    ~ExpressionEvaluator();

    const LogicalType &Type() const noexcept;
    // Forgets what one run kept (parameters' values, subqueries' results), so the evaluator can
    // serve the next run of a kept plan.
    void Reset() noexcept;

    // The expression's value for the selected rows of `input`. The vector belongs to the
    // evaluator (or is a column of `input`) and stays valid until the next call. Errors such as
    // a division by zero point at the SQL text of the operation that failed.
    Result<const Vector *> Evaluate(const DataChunk &input, const Selection &rows);
    Result<const Vector *> Evaluate(const DataChunk &input)
    {
        return Evaluate(input, Selection::All(input.size));
    }

    struct Node;

private:
    ExpressionEvaluator(std::unique_ptr<Node> root, std::span<const ColumnBinding> layout,
                        ExecutionContext &context);

    std::unique_ptr<Node> root_;
    std::vector<ColumnBinding> layout_;
    ExecutionContext *context_;
};

// The value of an expression that reads no input columns, such as a DEFAULT, a LIMIT or a
// constant the optimizer folds, evaluated for a single row.
Result<Value> EvaluateConstant(const BoundExpr &expr, ExecutionContext &context);

// Keeps the rows of `rows` where the BOOLEAN `condition` is TRUE (not FALSE or NULL), which is
// what WHERE, HAVING and ON keep.
void KeepTrue(const Vector &condition, Selection &rows);

} // namespace mapsql
