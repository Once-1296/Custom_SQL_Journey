#pragma once

// The executor: runs logical plans as trees of physical operators, the "vectorized Volcano" of
// the roadmap. Each operator has Init() and Next(), and Next() hands on a batch of rows (a
// DataChunk) instead of a single row. Expressions refer to columns by binding; an operator
// resolves them to positions in its input batch when it is built.

#include "common/status.h"
#include "execution/expression_executor.h"
#include "execution/vector.h"
#include "planner/logical_plan.h"
#include "table/table_store.h"

#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace mapsql
{

struct KeyFilter;

class PhysicalOperator
{
public:
    virtual ~PhysicalOperator() = default;

    // Prepares the operator and its children; runs before the first Next(). An operator that
    // is Reusable() may be initialized again, for another run of a kept plan.
    virtual Status Init() = 0;
    // Whether Init() can start this operator, and its children, over for another run.
    virtual bool Reusable() const noexcept { return false; }
    // Replaces `out` with the next batch of rows: false when there are no more. A batch may
    // have no rows.
    virtual Result<bool> Next(DataChunk &out) = 0;
    // Tells the root operator that whoever runs it reads only how many rows its batches have,
    // not the rows (a statement without RETURNING): an INSERT, UPDATE or DELETE then hands on
    // no columns, rather than its rows copied for nothing.
    virtual void OnlyCounted() noexcept {}
    // The input whose rows stream through this operator (a filter's or projection's child, a
    // hash join's probe side), for building a worker thread's copy of a pipeline; null for
    // operators that read all their input first, or none.
    virtual PhysicalOperator *Input() noexcept { return nullptr; }
    // Passes a hash join's key filter (executor.cpp) for its key column `binding` down to the
    // scan that reads that column, through operators that keep the column's values as they are;
    // false if it doesn't reach one.
    virtual bool AddKeyFilter(ColumnBinding binding, const KeyFilter *filter)
    {
        (void)binding;
        (void)filter;
        return false;
    }

    // The binding and type of each output column.
    const std::vector<ColumnBinding> &Layout() const noexcept { return layout_; }
    const std::vector<LogicalType> &Types() const noexcept { return types_; }

protected:
    PhysicalOperator(std::vector<ColumnBinding> layout, std::vector<LogicalType> types)
        : layout_(std::move(layout)), types_(std::move(types))
    {
    }

private:
    std::vector<ColumnBinding> layout_;
    std::vector<LogicalType> types_;
};

class Table;

// Applies an INSERT, UPDATE or DELETE once its operator has every row: `ids` are the rows an
// UPDATE replaces or a DELETE removes, `rows` the new rows, and `written` the columns an UPDATE
// assigns (the others keep their stored values). The engine checks constraints here
// (engine/changes.h); without a handler the operator writes the rows itself, checking only each
// row's types and NOT NULL.
using ChangeHandler = std::function<Status(PlanKind kind, Table &table, std::span<const RowId> ids,
                                           std::span<const std::vector<Value>> rows,
                                           std::span<const std::uint32_t> written)>;

// The operator tree that runs `plan`. Expressions in it run with `context`, which must outlive
// the operators, as must `changes`.
Result<std::unique_ptr<PhysicalOperator>> BuildOperator(const LogicalPlan &plan,
                                                        ExecutionContext &context,
                                                        const ChangeHandler *changes = nullptr);

// Runs `plan` to completion, passing each batch with rows to `consume`, which may stop it early.
// With `only_counted`, `consume` reads only each batch's size (PhysicalOperator::OnlyCounted).
Status RunPlan(const LogicalPlan &plan, ExecutionContext &context, const BatchConsumer &consume,
               const ChangeHandler *changes = nullptr, bool only_counted = false);
// The same with operators already built: a kept plan's, when they're Reusable(). The batches
// come in `batch`, which a kept plan keeps too, so its vectors' memory serves every run.
Status RunOperators(PhysicalOperator &root, const BatchConsumer &consume, DataChunk &batch);
Status RunOperators(PhysicalOperator &root, const BatchConsumer &consume);

// A PlanRunner for ExecutionContext that runs subqueries with RunPlan.
PlanRunner ExecutorPlanRunner();

} // namespace mapsql
