#pragma once

// The executor: runs logical plans as trees of physical operators, the "vectorized Volcano" of
// the roadmap. Each operator has Init() and Next(), and Next() hands on a batch of rows (a
// DataChunk) instead of a single row. Expressions refer to columns by binding; an operator
// resolves them to positions in its input batch when it is built.

#include "common/status.h"
#include "execution/expression_executor.h"
#include "execution/vector.h"
#include "planner/logical_plan.h"

#include <memory>
#include <vector>

namespace mapsql
{

class PhysicalOperator
{
public:
    virtual ~PhysicalOperator() = default;

    // Prepares the operator and its children; runs before the first Next().
    virtual Status Init() = 0;
    // Replaces `out` with the next batch of rows: false when there are no more. A batch may
    // have no rows.
    virtual Result<bool> Next(DataChunk &out) = 0;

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

// The operator tree that runs `plan`. Expressions in it run with `context`, which must outlive
// the operators.
Result<std::unique_ptr<PhysicalOperator>> BuildOperator(const LogicalPlan &plan,
                                                        ExecutionContext &context);

// Runs `plan` to completion, passing each batch with rows to `consume`, which may stop it early.
Status RunPlan(const LogicalPlan &plan, ExecutionContext &context, const BatchConsumer &consume);

// A PlanRunner for ExecutionContext that runs subqueries with RunPlan.
PlanRunner ExecutorPlanRunner();

} // namespace mapsql
