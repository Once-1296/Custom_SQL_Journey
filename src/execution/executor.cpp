#include "execution/executor.h"

#include "binder/type_rules.h"
#include "catalog/database.h"
#include "common/casting.h"
#include "common/checked_math.h"
#include "execution/cast.h"
#include "types/number.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace mapsql
{
namespace
{

using OperatorPtr = std::unique_ptr<PhysicalOperator>;

// Copies rows `rows` of `input` (in that order) into `out`, replacing its contents.
void Gather(const DataChunk &input, std::span<const std::uint32_t> rows, DataChunk &out)
{
    out.columns.clear();
    for (const Vector &column : input.columns)
    {
        Vector copy(column.Type(), rows.size());
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            copy.CopyRow(column, rows[i], i);
        }
        out.columns.push_back(std::move(copy));
    }
    out.size = rows.size();
}

std::vector<std::uint32_t> RowList(const Selection &rows)
{
    std::vector<std::uint32_t> list;
    list.reserve(rows.Count());
    rows.ForEach([&](std::size_t row) { list.push_back(static_cast<std::uint32_t>(row)); });
    return list;
}

// The key that puts equal rows together for DISTINCT and the set operations: NULLs equal.
std::string RowKey(const DataChunk &chunk, std::size_t row)
{
    std::string key;
    for (const Vector &column : chunk.columns)
    {
        AppendKey(column, row, key);
    }
    return key;
}

Result<std::vector<ExpressionEvaluator>> MakeEvaluators(std::span<const ExprPtr> exprs,
                                                        std::span<const ColumnBinding> layout,
                                                        ExecutionContext &context)
{
    std::vector<ExpressionEvaluator> evaluators;
    for (const ExprPtr &expr : exprs)
    {
        MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator evaluator,
                                ExpressionEvaluator::Create(*expr, layout, context));
        evaluators.push_back(std::move(evaluator));
    }
    return evaluators;
}

// ----- Sources --------------------------------------------------------------------------------

// Whether `columns` (from `first` on) are vectors of exactly `types`.
bool ColumnsAre(const std::vector<Vector> &columns, std::span<const LogicalType> types,
                std::size_t first = 0)
{
    return columns.size() == first + types.size() &&
           std::equal(columns.begin() + static_cast<std::ptrdiff_t>(first), columns.end(),
                      types.begin(), [](const Vector &column, const LogicalType &type)
                      { return column.Type() == type; });
}

// Reads a table one row group at a time, applying its pushed-down filters to each batch; or,
// with an index (ScanPlan::Access), only the rows the index finds, or only the row groups a zone
// map doesn't rule out. Either way every filter is checked on every row read.
class ScanOperator final : public PhysicalOperator
{
public:
    ScanOperator(const ScanPlan &plan, ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), context_(context)
    {
    }

    Status Init() override
    {
        group_ = 0;
        found_.reset();
        next_found_ = 0;
        zone_map_ = nullptr;
        zones_.clear();
        covered_ = nullptr;
        if (!prepared_)
        {
            for (const std::uint32_t column : plan_.Columns())
            {
                if (column != kRowIdColumn)
                {
                    stored_columns_.push_back(column);
                }
            }
            MAPSQL_ASSIGN_OR_RETURN(filters_,
                                    MakeEvaluators(plan_.Filters().Get(), Layout(), context_));
            prepared_ = true;
        }
        for (ExpressionEvaluator &filter : filters_)
        {
            filter.Reset();
        }
        if (const std::optional<IndexAccess> &access = plan_.Access())
        {
            MAPSQL_RETURN_IF_ERROR(Prepare(*access));
        }
        return Status::Ok();
    }

    // Asked, before each row group the scan would read, whether its rows are already accounted
    // for (an aggregate added the group's totals); true skips it.
    using CoveredGroups = std::function<Result<bool>(std::uint32_t)>;
    void SetCoveredGroups(CoveredGroups covered) { covered_ = std::move(covered); }

    bool Reusable() const noexcept override { return true; }

    Result<bool> Next(DataChunk &out) override
    {
        TableStore &store = plan_.GetTable().Store();
        if (found_)
        {
            while (next_found_ < found_->size())
            {
                const std::size_t count = std::min(kFoundBatch, found_->size() - next_found_);
                std::vector<std::vector<Value>> rows(count);
                // An index only holds live rows (a delete removes its entries first), so a scan
                // that needs no column of them, such as count(*), needn't read them.
                for (std::size_t i = 0; i < count && !stored_columns_.empty(); ++i)
                {
                    MAPSQL_RETURN_IF_ERROR(
                        store.Get((*found_)[next_found_ + i], stored_columns_, rows[i]));
                }
                out.columns.clear();
                std::size_t stored = 0;
                for (std::size_t c = 0; c < plan_.Columns().size(); ++c)
                {
                    Vector column(Types()[c], count);
                    for (std::size_t i = 0; i < count; ++i)
                    {
                        if (plan_.Columns()[c] == kRowIdColumn)
                        {
                            column.SetInteger(
                                i, static_cast<std::int64_t>((*found_)[next_found_ + i].Value()));
                        }
                        else
                        {
                            column.SetValue(i, rows[i][stored]);
                        }
                    }
                    if (plan_.Columns()[c] != kRowIdColumn)
                    {
                        ++stored;
                    }
                    out.columns.push_back(std::move(column));
                }
                next_found_ += count;
                out.size = count;
                MAPSQL_ASSIGN_OR_RETURN(const bool any, KeepMatching(out));
                if (any)
                {
                    return true;
                }
            }
            return false;
        }
        while (group_ < store.RowGroupCount())
        {
            if (RuledOut(group_))
            {
                ++group_;
                continue;
            }
            if (covered_)
            {
                MAPSQL_ASSIGN_OR_RETURN(const bool covered, covered_(group_));
                if (covered)
                {
                    ++group_;
                    continue;
                }
            }
            // Straight into the batch's vectors, which keep their memory from batch to batch.
            if (!HasColumnsOf(out))
            {
                out.Initialize(Types());
            }
            targets_.clear();
            for (std::size_t c = 0; c < plan_.Columns().size(); ++c)
            {
                if (plan_.Columns()[c] != kRowIdColumn)
                {
                    targets_.push_back(&out.columns[c]);
                }
            }
            MAPSQL_RETURN_IF_ERROR(
                store.ReadRowGroupInto(group_++, stored_columns_, targets_, row_ids_));
            const std::size_t count = row_ids_.size();
            if (count == 0)
            {
                continue;
            }
            for (std::size_t c = 0; c < plan_.Columns().size(); ++c)
            {
                if (plan_.Columns()[c] == kRowIdColumn)
                {
                    Vector &column = out.columns[c];
                    column.Reset(count);
                    for (std::size_t i = 0; i < count; ++i)
                    {
                        column.SetInteger(i, static_cast<std::int64_t>(row_ids_[i].Value()));
                    }
                }
            }
            out.size = count;
            MAPSQL_ASSIGN_OR_RETURN(const bool any, KeepMatching(out));
            if (any)
            {
                return true;
            }
        }
        return false;
    }

private:
    static constexpr std::size_t kFoundBatch = 1024;

    // Whether `out` has a vector of the right type for each of the scan's columns.
    bool HasColumnsOf(const DataChunk &out) const
    {
        if (out.columns.size() != Types().size())
        {
            return false;
        }
        for (std::size_t c = 0; c < Types().size(); ++c)
        {
            if (out.columns[c].Type() != Types()[c])
            {
                return false;
            }
        }
        return true;
    }

    // A zone map condition, its bounds evaluated.
    struct Zone
    {
        std::size_t column = 0;
        std::optional<KeyBound> low;
        std::optional<KeyBound> high;
    };

    // Applies the filters to `out`, keeping the rows that meet them all; false if none does.
    Result<bool> KeepMatching(DataChunk &out)
    {
        if (filters_.empty())
        {
            return true;
        }
        Selection rows = Selection::All(out.size);
        for (ExpressionEvaluator &filter : filters_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *condition, filter.Evaluate(out, rows));
            rows = SelectTrue(*condition, rows);
        }
        if (rows.Count() == 0)
        {
            return false;
        }
        if (rows.Count() < out.size)
        {
            DataChunk all = std::move(out);
            Gather(all, RowList(rows), out);
        }
        return true;
    }

    bool RuledOut(std::uint32_t group) const
    {
        for (const Zone &zone : zones_)
        {
            if (!zone_map_->MayContain(group, zone.column, zone.low, zone.high))
            {
                return true;
            }
        }
        return false;
    }

    // Evaluates the access path's constants, in the index columns' types, and finds the rows.
    Status Prepare(const IndexAccess &access)
    {
        const IndexSchema &schema = access.index->Schema();
        const auto type_of = [&](std::size_t i) -> const LogicalType &
        { return plan_.GetTable().Columns()[schema.columns[i]].type; };
        const auto exactly = [&](const BoundExpr &expr,
                                 std::size_t column) -> Result<std::optional<Value>>
        {
            MAPSQL_ASSIGN_OR_RETURN(const Value value, EvaluateConstant(expr, context_));
            return CastExactly(value, type_of(column));
        };
        if (auto *zones = dyn_cast<ZoneMapIndex>(access.index))
        {
            zone_map_ = zones;
            for (const ZoneCondition &condition : access.zones)
            {
                Zone zone{condition.column, std::nullopt, std::nullopt};
                bool usable = true;
                if (condition.low)
                {
                    MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> low,
                                            exactly(*condition.low, condition.column));
                    usable = low.has_value();
                    if (low)
                    {
                        zone.low = KeyBound{std::move(*low), condition.low_inclusive};
                    }
                }
                if (condition.high && usable)
                {
                    MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> high,
                                            exactly(*condition.high, condition.column));
                    usable = high.has_value();
                    if (high)
                    {
                        zone.high = KeyBound{std::move(*high), condition.high_inclusive};
                    }
                }
                if (usable)
                {
                    zones_.push_back(std::move(zone));
                }
            }
            return Status::Ok();
        }
        std::vector<Value> equal;
        for (std::size_t i = 0; i < access.equal.size(); ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> value, exactly(access.equal[i], i));
            if (!value)
            {
                found_.emplace(); // no row's column can equal it
                return Status::Ok();
            }
            equal.push_back(std::move(*value));
        }
        const std::size_t next = equal.size();
        const auto find = [&](const std::optional<KeyBound> &low,
                              const std::optional<KeyBound> &high) -> Result<std::vector<RowId>>
        {
            if (auto *tree = dyn_cast<BTreeIndex>(access.index))
            {
                return tree->Find(equal, low, high);
            }
            return cast<HashTableIndex>(access.index)->Find(equal);
        };
        std::vector<RowId> ids;
        if (access.in.size() > 0)
        {
            for (std::size_t i = 0; i < access.in.size(); ++i)
            {
                MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> value, exactly(access.in[i], next));
                if (!value)
                {
                    continue;
                }
                equal.push_back(std::move(*value));
                MAPSQL_ASSIGN_OR_RETURN(const std::vector<RowId> more, find({}, {}));
                ids.insert(ids.end(), more.begin(), more.end());
                equal.pop_back();
            }
        }
        else
        {
            std::optional<KeyBound> low;
            std::optional<KeyBound> high;
            if (access.low)
            {
                MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> value, exactly(*access.low, next));
                if (!value)
                {
                    return Status::Ok(); // a bound that doesn't convert: read everything
                }
                low = KeyBound{std::move(*value), access.low_inclusive};
            }
            if (access.high)
            {
                MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> value, exactly(*access.high, next));
                if (!value)
                {
                    return Status::Ok();
                }
                high = KeyBound{std::move(*value), access.high_inclusive};
            }
            MAPSQL_ASSIGN_OR_RETURN(ids, find(low, high));
        }
        // In ID order, as a full scan would give them.
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        found_ = std::move(ids);
        return Status::Ok();
    }

    const ScanPlan &plan_;
    ExecutionContext &context_;
    std::vector<std::uint32_t> stored_columns_;
    std::vector<ExpressionEvaluator> filters_;
    std::uint32_t group_ = 0;
    std::vector<Vector *> targets_; // the batch's vectors of the stored columns
    std::vector<RowId> row_ids_;
    CoveredGroups covered_;
    bool prepared_ = false;                   // stored_columns_ and filters_ are made
    std::optional<std::vector<RowId>> found_; // the rows an index found
    std::size_t next_found_ = 0;
    const ZoneMapIndex *zone_map_ = nullptr;
    std::vector<Zone> zones_;
};

class ValuesOperator final : public PhysicalOperator
{
public:
    ValuesOperator(const ValuesPlan &plan, ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), context_(context)
    {
    }

    bool Reusable() const noexcept override { return true; }

    Status Init() override
    {
        done_ = false;
        // The vectors the last run's batch came back with, if they fit, so as not to make them
        // again.
        if (ColumnsAre(rows_.columns, Types()))
        {
            rows_.Reset();
        }
        else
        {
            rows_.Initialize(Types());
        }
        std::vector<Value> values;
        // In a batch, the rows once for each row of parameters.
        const std::span<const std::vector<Value>> batch = context_.ParameterRows();
        for (std::size_t run = 0; run < std::max<std::size_t>(batch.size(), 1); ++run)
        {
            if (!batch.empty())
            {
                context_.SetParameters(batch[run]);
            }
            MAPSQL_RETURN_IF_ERROR(AddRows(values));
        }
        return Status::Ok();
    }

    // Appends the plan's rows, worked out with the context's parameters, to rows_.
    Status AddRows(std::vector<Value> &values)
    {
        for (const ExprList &row : plan_.Rows())
        {
            values.clear();
            for (const ExprPtr &expr : row.Get())
            {
                // A constant or a parameter is its value; anything else is worked out.
                if (const auto *constant = dyn_cast<BoundConstant>(expr.get()))
                {
                    values.push_back(constant->GetValue());
                    continue;
                }
                if (const auto *parameter = dyn_cast<BoundParameter>(expr.get()))
                {
                    values.push_back(context_.Parameter(*parameter));
                    continue;
                }
                MAPSQL_ASSIGN_OR_RETURN(Value value, EvaluateConstant(*expr, context_));
                values.push_back(std::move(value));
            }
            rows_.AppendRow(values);
        }
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override
    {
        if (done_)
        {
            return false;
        }
        done_ = true;
        std::swap(out, rows_);
        return true;
    }

private:
    const ValuesPlan &plan_;
    ExecutionContext &context_;
    DataChunk rows_;
    bool done_ = false;
};

class SingleRowOperator final : public PhysicalOperator
{
public:
    SingleRowOperator() : PhysicalOperator({}, {}) {}

    bool Reusable() const noexcept override { return true; }

    Status Init() override
    {
        done_ = false;
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override
    {
        if (done_)
        {
            return false;
        }
        done_ = true;
        out.columns.clear();
        out.size = 1;
        return true;
    }

private:
    bool done_ = false;
};

// ----- Row-at-a-batch operators ---------------------------------------------------------------

class FilterOperator final : public PhysicalOperator
{
public:
    FilterOperator(const FilterPlan &plan, OperatorPtr child, ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), child_(std::move(child)),
          context_(context)
    {
    }

    bool Reusable() const noexcept override { return child_->Reusable(); }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
        if (condition_)
        {
            condition_->Reset();
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(
            ExpressionEvaluator evaluator,
            ExpressionEvaluator::Create(plan_.Condition(), child_->Layout(), context_));
        condition_ = std::make_unique<ExpressionEvaluator>(std::move(evaluator));
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override
    {
        while (true)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool more, child_->Next(input_));
            if (!more)
            {
                return false;
            }
            MAPSQL_ASSIGN_OR_RETURN(const Vector *condition, condition_->Evaluate(input_));
            const Selection rows = SelectTrue(*condition, Selection::All(input_.size));
            if (rows.Count() == 0)
            {
                continue;
            }
            Gather(input_, RowList(rows), out);
            return true;
        }
    }

private:
    const FilterPlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    std::unique_ptr<ExpressionEvaluator> condition_;
    DataChunk input_;
};

class ProjectOperator final : public PhysicalOperator
{
public:
    ProjectOperator(const ProjectPlan &plan, OperatorPtr child, ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), child_(std::move(child)),
          context_(context)
    {
    }

    bool Reusable() const noexcept override { return child_->Reusable(); }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
        if (prepared_)
        {
            for (ExpressionEvaluator &expr : exprs_)
            {
                expr.Reset();
            }
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(exprs_,
                                MakeEvaluators(plan_.Exprs().Get(), child_->Layout(), context_));
        prepared_ = true;
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override
    {
        MAPSQL_ASSIGN_OR_RETURN(const bool more, child_->Next(input_));
        if (!more)
        {
            return false;
        }
        out.columns.clear();
        for (ExpressionEvaluator &expr : exprs_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *column, expr.Evaluate(input_));
            out.columns.push_back(*column);
        }
        out.size = input_.size;
        return true;
    }

private:
    const ProjectPlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    std::vector<ExpressionEvaluator> exprs_;
    bool prepared_ = false;
    DataChunk input_;
};

class LimitOperator final : public PhysicalOperator
{
public:
    LimitOperator(const LimitPlan &plan, OperatorPtr child)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), child_(std::move(child)),
          skip_(plan.Offset()), left_(plan.Limit())
    {
    }

    bool Reusable() const noexcept override { return child_->Reusable(); }

    Status Init() override
    {
        skip_ = plan_.Offset();
        left_ = plan_.Limit();
        return child_->Init();
    }

    Result<bool> Next(DataChunk &out) override
    {
        while (!left_ || *left_ > 0)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool more, child_->Next(input_));
            if (!more)
            {
                return false;
            }
            if (skip_ >= input_.size)
            {
                skip_ -= input_.size;
                continue;
            }
            std::size_t end = input_.size;
            if (left_)
            {
                end = static_cast<std::size_t>(std::min<std::uint64_t>(end, skip_ + *left_));
                *left_ -= end - skip_;
            }
            std::vector<std::uint32_t> rows;
            for (std::size_t row = skip_; row < end; ++row)
            {
                rows.push_back(static_cast<std::uint32_t>(row));
            }
            skip_ = 0;
            Gather(input_, rows, out);
            return true;
        }
        return false;
    }

private:
    const LimitPlan &plan_;
    OperatorPtr child_;
    std::uint64_t skip_;
    std::optional<std::uint64_t> left_;
    DataChunk input_;
};

class DistinctOperator final : public PhysicalOperator
{
public:
    DistinctOperator(const DistinctPlan &plan, OperatorPtr child)
        : PhysicalOperator(plan.Bindings(), plan.Types()), child_(std::move(child))
    {
    }

    Status Init() override { return child_->Init(); }

    Result<bool> Next(DataChunk &out) override
    {
        while (true)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool more, child_->Next(input_));
            if (!more)
            {
                return false;
            }
            std::vector<std::uint32_t> rows;
            for (std::size_t row = 0; row < input_.size; ++row)
            {
                if (seen_.insert(RowKey(input_, row)).second)
                {
                    rows.push_back(static_cast<std::uint32_t>(row));
                }
            }
            if (!rows.empty())
            {
                Gather(input_, rows, out);
                return true;
            }
        }
    }

private:
    OperatorPtr child_;
    std::unordered_set<std::string> seen_;
    DataChunk input_;
};

// ----- Operators that read all their input first ----------------------------------------------

// Every row of an operator's output, in one chunk.
Result<DataChunk> Drain(PhysicalOperator &op)
{
    DataChunk all;
    all.Initialize(op.Types());
    DataChunk batch;
    while (true)
    {
        MAPSQL_ASSIGN_OR_RETURN(const bool more, op.Next(batch));
        if (!more)
        {
            return all;
        }
        if (all.size == 0 && batch.columns.size() == all.columns.size())
        {
            std::swap(all, batch); // the first batch is taken as it is, not row by row
            continue;
        }
        for (std::size_t row = 0; row < batch.size; ++row)
        {
            all.AppendRow(batch, row);
        }
    }
}

// Hands out a materialized chunk's rows, in a given order, a batch at a time.
class RowEmitter
{
public:
    void Reset(DataChunk rows, std::vector<std::uint32_t> order)
    {
        rows_ = std::move(rows);
        order_ = std::move(order);
        next_ = 0;
    }

    bool Next(DataChunk &out)
    {
        if (next_ >= order_.size())
        {
            return false;
        }
        const std::size_t end = std::min(order_.size(), next_ + kBatchSize);
        Gather(rows_, std::span(order_).subspan(next_, end - next_), out);
        next_ = end;
        return true;
    }

private:
    DataChunk rows_;
    std::vector<std::uint32_t> order_;
    std::size_t next_ = 0;
};

std::vector<std::uint32_t> Identity(std::size_t count)
{
    std::vector<std::uint32_t> order(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        order[i] = static_cast<std::uint32_t>(i);
    }
    return order;
}

class SortOperator final : public PhysicalOperator
{
public:
    SortOperator(const SortPlan &plan, OperatorPtr child, ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), child_(std::move(child)),
          context_(context)
    {
    }

    bool Reusable() const noexcept override { return child_->Reusable(); }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
        MAPSQL_ASSIGN_OR_RETURN(DataChunk all, Drain(*child_));
        std::vector<const Vector *> keys;
        if (!prepared_)
        {
            for (const SortKey &key : plan_.Keys())
            {
                MAPSQL_ASSIGN_OR_RETURN(
                    ExpressionEvaluator evaluator,
                    ExpressionEvaluator::Create(*key.expr, child_->Layout(), context_));
                evaluators_.push_back(std::move(evaluator));
            }
            prepared_ = true;
        }
        for (ExpressionEvaluator &evaluator : evaluators_)
        {
            evaluator.Reset();
        }
        for (ExpressionEvaluator &evaluator : evaluators_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, evaluator.Evaluate(all));
            keys.push_back(values);
        }
        std::vector<std::uint32_t> order = Identity(all.size);
        std::stable_sort(order.begin(), order.end(),
                         [&](std::uint32_t a, std::uint32_t b)
                         {
                             for (std::size_t k = 0; k < keys.size(); ++k)
                             {
                                 const Vector &values = *keys[k];
                                 const SortKey &key = plan_.Keys()[k];
                                 const bool a_null = values.IsNull(a);
                                 const bool b_null = values.IsNull(b);
                                 if (a_null || b_null)
                                 {
                                     if (a_null && b_null)
                                     {
                                         continue;
                                     }
                                     return a_null == key.nulls_first;
                                 }
                                 const int order_ab = CompareRows(values, a, values, b);
                                 if (order_ab != 0)
                                 {
                                     return key.descending ? order_ab > 0 : order_ab < 0;
                                 }
                             }
                             return false;
                         });
        emitter_.Reset(std::move(all), std::move(order));
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override { return emitter_.Next(out); }

private:
    const SortPlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    std::vector<ExpressionEvaluator> evaluators_;
    bool prepared_ = false;
    RowEmitter emitter_;
};

// GROUP BY and aggregates, with a hash table of groups.
class AggregateOperator final : public PhysicalOperator
{
public:
    AggregateOperator(const AggregatePlan &plan, OperatorPtr child, ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), child_(std::move(child)),
          context_(context)
    {
    }

    // Another run starts from no groups, with the evaluators built for the first.
    bool Reusable() const noexcept override { return child_->Reusable(); }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
        if (!prepared_)
        {
            MAPSQL_ASSIGN_OR_RETURN(group_exprs_, MakeEvaluators(plan_.Groups().Get(),
                                                                 child_->Layout(), context_));
            for (const ExprPtr &expr : plan_.Aggregates().Get())
            {
                const auto &aggregate = *cast<BoundAggregate>(expr.get());
                State state;
                state.aggregate = &aggregate;
                if (!aggregate.Children().empty())
                {
                    MAPSQL_ASSIGN_OR_RETURN(state.argument,
                                            ExpressionEvaluator::Create(aggregate.Child(0),
                                                                        child_->Layout(), context_));
                }
                states_.push_back(std::move(state));
            }
            prepared_ = true;
        }
        for (ExpressionEvaluator &group : group_exprs_)
        {
            group.Reset();
        }
        for (State &state : states_)
        {
            if (state.argument)
            {
                state.argument->Reset();
                state.extreme = Vector(state.aggregate->Child(0).Type());
            }
            state.counts.clear();
            state.sums.clear();
            state.float_sums.clear();
            state.compensation.clear();
            state.distinct.clear();
        }
        groups_ = DataChunk();
        groups_.Initialize(plan_.Groups().Types());
        group_of_.clear();
        group_count_ = 0;
        totals_filters_.clear();
        totals_arguments_.clear();
        MAPSQL_RETURN_IF_ERROR(PrepareTotals());

        DataChunk input;
        while (true)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool more, child_->Next(input));
            if (!more)
            {
                break;
            }
            MAPSQL_RETURN_IF_ERROR(Consume(input, group_exprs_));
        }
        if (group_count_ == 0 && plan_.Groups().size() == 0)
        {
            AddGroup(); // no GROUP BY: one row, even for no input
        }
        MAPSQL_ASSIGN_OR_RETURN(DataChunk result, Finish());
        emitter_.Reset(std::move(result), Identity(group_count_));
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override { return emitter_.Next(out); }

private:
    struct State
    {
        const BoundAggregate *aggregate = nullptr;
        std::optional<ExpressionEvaluator> argument;
        std::vector<std::int64_t> counts; // values seen (rows, for count(*))
        std::vector<std::int64_t> sums;   // integer and DECIMAL sums
        std::vector<double> float_sums;   // REAL and DOUBLE sums, and averages of integers
        std::vector<double> compensation; // what rounding has lost from float_sums so far
        Vector extreme;                   // min or max so far
        std::vector<std::unordered_set<std::string>> distinct;
    };

    // ----- Whole row groups from their totals (TableStore::Totals) -----
    //
    // With no GROUP BY, over a scan whose filters each compare one of its columns with a value, a
    // row group whose totals show every live row passing needn't be read: its totals are added
    // instead, when the scan reaches it, so values still come in the scan's order. That gives
    // exactly what adding the rows one by one gives: count, count(column), min and max, and the
    // sum (with its overflow) of integers and DECIMALs, and DECIMAL averages. Sums of REAL and
    // DOUBLE depend on the order of additions, so they, and averages of integers (summed as
    // DOUBLE), always read the rows; so does a group whose min or max might be a NaN.
    struct TotalsFilter
    {
        std::uint32_t column; // the table's
        BinaryOp op;          // as `column op bound`
        Value bound;
    };

    // The table column a depth-0 column reference of the scan reads, if it is one.
    static std::optional<std::uint32_t> ScanColumn(const ScanPlan &scan, const BoundExpr &expr)
    {
        const auto *ref = dyn_cast<BoundColumnRef>(&expr);
        if (ref == nullptr || ref->Depth() != 0)
        {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < scan.Bindings().size(); ++i)
        {
            if (scan.Bindings()[i] == ref->Binding() && scan.Columns()[i] != kRowIdColumn)
            {
                return scan.Columns()[i];
            }
        }
        return std::nullopt;
    }

    Status PrepareTotals()
    {
        const auto *scan = dyn_cast<ScanPlan>(plan_.Children()[0].get());
        if (plan_.Groups().size() != 0 || scan == nullptr ||
            (scan->Access() && !isa<ZoneMapIndex>(scan->Access()->index)))
        {
            return Status::Ok();
        }
        std::vector<TotalsFilter> filters;
        for (const ExprPtr &filter : scan->Filters().Get())
        {
            const auto *binary = dyn_cast<BoundBinary>(filter.get());
            if (binary == nullptr)
            {
                return Status::Ok();
            }
            BinaryOp op = binary->Op();
            switch (op)
            {
            case BinaryOp::kEqual:
            case BinaryOp::kLess:
            case BinaryOp::kLessEqual:
            case BinaryOp::kGreater:
            case BinaryOp::kGreaterEqual:
                break;
            default:
                return Status::Ok();
            }
            std::optional<std::uint32_t> column = ScanColumn(*scan, binary->Child(0));
            const BoundExpr *value = &binary->Child(1);
            if (!column)
            {
                column = ScanColumn(*scan, binary->Child(1));
                value = &binary->Child(0);
                op = op == BinaryOp::kLess           ? BinaryOp::kGreater
                     : op == BinaryOp::kLessEqual    ? BinaryOp::kGreaterEqual
                     : op == BinaryOp::kGreater      ? BinaryOp::kLess
                     : op == BinaryOp::kGreaterEqual ? BinaryOp::kLessEqual
                                                     : op;
            }
            if (!column || !(isa<BoundConstant>(value) || isa<BoundParameter>(value)))
            {
                return Status::Ok();
            }
            const LogicalType &type = scan->GetTable().Columns()[*column].type;
            if (PhysicalOf(value->Type()) != PhysicalOf(type) ||
                value->Type().Scale() != type.Scale())
            {
                return Status::Ok();
            }
            MAPSQL_ASSIGN_OR_RETURN(Value bound, EvaluateConstant(*value, context_));
            if (bound.IsNull())
            {
                return Status::Ok();
            }
            filters.push_back({*column, op, std::move(bound)});
        }
        std::vector<std::optional<std::uint32_t>> arguments;
        for (const State &state : states_)
        {
            const BoundAggregate &aggregate = *state.aggregate;
            if (aggregate.IsDistinct())
            {
                return Status::Ok();
            }
            if (aggregate.Aggregate() == AggregateKind::kCountStar)
            {
                arguments.emplace_back();
                continue;
            }
            const std::optional<std::uint32_t> column = ScanColumn(*scan, aggregate.Child(0));
            if (!column)
            {
                return Status::Ok();
            }
            const LogicalType &type = aggregate.Child(0).Type();
            if ((aggregate.Aggregate() == AggregateKind::kSum &&
                 PhysicalOf(type) != PhysicalType::kInteger) ||
                (aggregate.Aggregate() == AggregateKind::kAvg && type.Id() != TypeId::kDecimal))
            {
                return Status::Ok();
            }
            arguments.push_back(column);
        }
        totals_filters_ = std::move(filters);
        totals_arguments_ = std::move(arguments);
        TableStore &store = scan->GetTable().Store();
        static_cast<ScanOperator &>(*child_).SetCoveredGroups([this, &store](std::uint32_t group)
                                                              { return AddTotals(store, group); });
        return Status::Ok();
    }

    // Whether every value of `totals` (none NULL) passes `column op bound`.
    static bool AllPass(const ColumnTotals &totals, const TotalsFilter &filter)
    {
        if (totals.values == 0)
        {
            return true;
        }
        Vector values(totals.min.Type(), 3);
        values.SetValue(0, totals.min);
        values.SetValue(1, totals.max);
        values.SetValue(2, filter.bound);
        const int min = CompareRows(values, 0, values, 2);
        const int max = CompareRows(values, 1, values, 2);
        switch (filter.op)
        {
        case BinaryOp::kEqual:
            return min == 0 && max == 0;
        case BinaryOp::kLess:
            return max < 0;
        case BinaryOp::kLessEqual:
            return max <= 0;
        case BinaryOp::kGreater:
            return min > 0;
        default:
            return min >= 0;
        }
    }

    Result<bool> AddTotals(TableStore &store, std::uint32_t group)
    {
        for (const TotalsFilter &filter : totals_filters_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const ColumnTotals totals, store.Totals(group, filter.column));
            if (totals.values != totals.rows || totals.nan || !AllPass(totals, filter))
            {
                return false;
            }
        }
        std::vector<ColumnTotals> totals(states_.size());
        std::uint64_t rows = 0;
        for (std::size_t a = 0; a < states_.size(); ++a)
        {
            const std::uint32_t column = totals_arguments_[a]      ? *totals_arguments_[a]
                                         : totals_filters_.empty() ? 0
                                                                   : totals_filters_[0].column;
            MAPSQL_ASSIGN_OR_RETURN(totals[a], store.Totals(group, column));
            rows = totals[a].rows;
            const AggregateKind kind = states_[a].aggregate->Aggregate();
            if (((kind == AggregateKind::kMin || kind == AggregateKind::kMax) && totals[a].nan) ||
                ((kind == AggregateKind::kSum || kind == AggregateKind::kAvg) && !totals[a].summed))
            {
                return false;
            }
        }
        if (group_count_ == 0)
        {
            AddGroup();
            group_of_.emplace(std::string(), 0);
        }
        for (std::size_t a = 0; a < states_.size(); ++a)
        {
            State &state = states_[a];
            const ColumnTotals &t = totals[a];
            switch (state.aggregate->Aggregate())
            {
            case AggregateKind::kCountStar:
                state.counts[0] += static_cast<std::int64_t>(rows);
                break;
            case AggregateKind::kCount:
                state.counts[0] += static_cast<std::int64_t>(t.values);
                break;
            case AggregateKind::kSum:
            case AggregateKind::kAvg:
            {
                std::int64_t check = 0;
                if (t.values > 0 && (!CheckedAdd(state.sums[0], t.low, check) ||
                                     !CheckedAdd(state.sums[0], t.high, check) ||
                                     !CheckedAdd(state.sums[0], t.sum, state.sums[0])))
                {
                    return OutOfRangeError(state.aggregate->ToString(), state.aggregate->Type());
                }
                state.counts[0] += static_cast<std::int64_t>(t.values);
                break;
            }
            case AggregateKind::kMin:
            case AggregateKind::kMax:
            {
                state.counts[0] += static_cast<std::int64_t>(t.values);
                if (t.values == 0)
                {
                    break;
                }
                const bool min = state.aggregate->Aggregate() == AggregateKind::kMin;
                Vector candidate(state.extreme.Type(), 1);
                candidate.SetValue(0, min ? t.min : t.max);
                const bool first = state.extreme.IsNull(0);
                const int order = first ? 0 : CompareRows(candidate, 0, state.extreme, 0);
                if (first || (min ? order < 0 : order > 0))
                {
                    state.extreme.CopyRow(candidate, 0, 0);
                }
                break;
            }
            }
        }
        return true;
    }

    std::size_t AddGroup()
    {
        for (State &state : states_)
        {
            state.counts.push_back(0);
            state.sums.push_back(0);
            state.float_sums.push_back(0);
            state.compensation.push_back(0);
            state.extreme.Resize(group_count_ + 1);
            if (state.aggregate->IsDistinct())
            {
                state.distinct.emplace_back();
            }
        }
        return group_count_++;
    }

    Status Consume(const DataChunk &input, std::vector<ExpressionEvaluator> &groups)
    {
        std::vector<const Vector *> keys;
        for (ExpressionEvaluator &group : groups)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, group.Evaluate(input));
            keys.push_back(values);
        }
        std::vector<const Vector *> arguments;
        for (State &state : states_)
        {
            const Vector *values = nullptr;
            if (state.argument)
            {
                MAPSQL_ASSIGN_OR_RETURN(values, state.argument->Evaluate(input));
            }
            arguments.push_back(values);
        }
        if (keys.empty())
        {
            // No GROUP BY: every row is the one group's, with no key to build and look up.
            if (group_count_ == 0)
            {
                AddGroup();
                group_of_.emplace(std::string(), 0);
            }
            for (std::size_t a = 0; a < states_.size(); ++a)
            {
                MAPSQL_RETURN_IF_ERROR(UpdateBatch(states_[a], arguments[a], input.size, {}));
            }
            return Status::Ok();
        }
        // Each row's group first, then each aggregate over the whole batch.
        row_groups_.resize(input.size);
        std::string key;
        for (std::size_t row = 0; row < input.size; ++row)
        {
            key.clear();
            for (const Vector *values : keys)
            {
                AppendKey(*values, row, key);
            }
            auto [found, added] = group_of_.try_emplace(key, group_count_);
            if (added)
            {
                AddGroup();
                for (std::size_t g = 0; g < keys.size(); ++g)
                {
                    groups_.columns[g].AppendRow(*keys[g], row);
                }
                ++groups_.size;
            }
            row_groups_[row] = static_cast<std::uint32_t>(found->second);
        }
        for (std::size_t a = 0; a < states_.size(); ++a)
        {
            MAPSQL_RETURN_IF_ERROR(UpdateBatch(states_[a], arguments[a], input.size, row_groups_));
        }
        return Status::Ok();
    }

    // Update() for rows 0 to `rows` - 1 of a batch, row i going to group `groups[i]` (or to group
    // 0 when `groups` is empty), in row order: what calling it row by row does, with the choice
    // of what to do made once per batch instead of once per row.
    Status UpdateBatch(State &state, const Vector *values, std::size_t rows,
                       std::span<const std::uint32_t> groups)
    {
        const auto group_of = [&](std::size_t row) -> std::size_t
        { return groups.empty() ? 0 : groups[row]; };
        const AggregateKind kind = state.aggregate->Aggregate();
        if (kind == AggregateKind::kCountStar)
        {
            if (groups.empty())
            {
                state.counts[0] += static_cast<std::int64_t>(rows);
                return Status::Ok();
            }
            for (std::size_t row = 0; row < rows; ++row)
            {
                ++state.counts[groups[row]];
            }
            return Status::Ok();
        }
        const bool sum = kind == AggregateKind::kSum || kind == AggregateKind::kAvg;
        if (state.aggregate->IsDistinct() || !(sum || kind == AggregateKind::kCount))
        {
            for (std::size_t row = 0; row < rows; ++row)
            {
                MAPSQL_RETURN_IF_ERROR(Update(state, values, row, group_of(row)));
            }
            return Status::Ok();
        }
        if (kind == AggregateKind::kCount)
        {
            for (std::size_t row = 0; row < rows; ++row)
            {
                state.counts[group_of(row)] += values->IsNull(row) ? 0 : 1;
            }
            return Status::Ok();
        }
        const bool floats = values->Physical() == PhysicalType::kFloat;
        const bool integers_as_floats =
            !floats && kind == AggregateKind::kAvg && values->Type().Id() != TypeId::kDecimal;
        for (std::size_t row = 0; row < rows; ++row)
        {
            if (values->IsNull(row))
            {
                continue;
            }
            const std::size_t group = group_of(row);
            ++state.counts[group];
            if (floats)
            {
                AddFloat(state, group, values->GetFloat(row));
            }
            else if (integers_as_floats)
            {
                AddFloat(state, group, static_cast<double>(values->GetInteger(row)));
            }
            else if (!CheckedAdd(state.sums[group], values->GetInteger(row), state.sums[group]))
            {
                return OutOfRangeError(state.aggregate->ToString(), state.aggregate->Type());
            }
        }
        return Status::Ok();
    }

    // Kahan-Babuska-Neumaier summation: the rounding error of each addition is kept and added
    // back at the end, so sums of many floats (or of terms that cancel) stay accurate. SQLite
    // sums the same way.
    static void AddFloat(State &state, std::size_t group, double value) noexcept
    {
        double &sum = state.float_sums[group];
        const double total = sum + value;
        state.compensation[group] +=
            std::fabs(sum) >= std::fabs(value) ? (sum - total) + value : (value - total) + sum;
        sum = total;
    }

    static double FloatSum(const State &state, std::size_t group) noexcept
    {
        const double sum = state.float_sums[group] + state.compensation[group];
        return std::isfinite(sum) ? sum : state.float_sums[group];
    }

    Status Update(State &state, const Vector *values, std::size_t row, std::size_t group)
    {
        const AggregateKind kind = state.aggregate->Aggregate();
        if (kind == AggregateKind::kCountStar)
        {
            ++state.counts[group];
            return Status::Ok();
        }
        if (values->IsNull(row))
        {
            return Status::Ok();
        }
        if (state.aggregate->IsDistinct())
        {
            std::string key;
            AppendKey(*values, row, key);
            if (!state.distinct[group].insert(std::move(key)).second)
            {
                return Status::Ok();
            }
        }
        ++state.counts[group];
        switch (kind)
        {
        case AggregateKind::kCountStar:
        case AggregateKind::kCount:
            return Status::Ok();
        case AggregateKind::kSum:
        case AggregateKind::kAvg:
            if (values->Physical() == PhysicalType::kFloat)
            {
                AddFloat(state, group, values->GetFloat(row));
            }
            else if (kind == AggregateKind::kAvg && values->Type().Id() != TypeId::kDecimal)
            {
                AddFloat(state, group, static_cast<double>(values->GetInteger(row)));
            }
            else if (!CheckedAdd(state.sums[group], values->GetInteger(row), state.sums[group]))
            {
                return OutOfRangeError(state.aggregate->ToString(), state.aggregate->Type());
            }
            return Status::Ok();
        case AggregateKind::kMin:
        case AggregateKind::kMax:
        {
            const bool first = state.extreme.IsNull(group);
            const int order = first ? 0 : CompareRows(*values, row, state.extreme, group);
            if (first || (kind == AggregateKind::kMin ? order < 0 : order > 0))
            {
                state.extreme.CopyRow(*values, row, group);
            }
            return Status::Ok();
        }
        }
        return Status::Ok();
    }

    Result<DataChunk> Finish()
    {
        DataChunk result;
        result.columns = std::move(groups_.columns);
        result.size = group_count_;
        for (State &state : states_)
        {
            const BoundAggregate &aggregate = *state.aggregate;
            const LogicalType &type = aggregate.Type();
            if (aggregate.Aggregate() == AggregateKind::kMin ||
                aggregate.Aggregate() == AggregateKind::kMax)
            {
                result.columns.push_back(std::move(state.extreme));
                continue;
            }
            Vector column(type, group_count_);
            for (std::size_t g = 0; g < group_count_; ++g)
            {
                const std::int64_t count = state.counts[g];
                switch (aggregate.Aggregate())
                {
                case AggregateKind::kCountStar:
                case AggregateKind::kCount:
                    column.SetInteger(g, count);
                    break;
                case AggregateKind::kSum:
                    if (count == 0)
                    {
                        break; // the sum of no values is NULL
                    }
                    if (column.Physical() == PhysicalType::kFloat)
                    {
                        const double sum = FloatSum(state, g);
                        if (!std::isfinite(sum))
                        {
                            return OutOfRangeError(aggregate.ToString(), type);
                        }
                        column.SetFloat(g, sum == 0 ? 0.0 : sum);
                    }
                    else
                    {
                        if (type.Id() == TypeId::kDecimal &&
                            (state.sums[g] <= -PowerOfTen(type.Precision()) ||
                             state.sums[g] >= PowerOfTen(type.Precision())))
                        {
                            return OutOfRangeError(aggregate.ToString(), type);
                        }
                        column.SetInteger(g, state.sums[g]);
                    }
                    break;
                case AggregateKind::kAvg:
                    if (count == 0)
                    {
                        break;
                    }
                    if (type.Id() == TypeId::kDecimal)
                    {
                        std::int64_t average = 0;
                        if (!DivideDecimal(state.sums[g], aggregate.Child(0).Type().Scale(), count,
                                           0, type, average))
                        {
                            return OutOfRangeError(aggregate.ToString(), type);
                        }
                        column.SetInteger(g, average);
                    }
                    else
                    {
                        const double average = FloatSum(state, g) / static_cast<double>(count);
                        if (!std::isfinite(average))
                        {
                            return OutOfRangeError(aggregate.ToString(), type);
                        }
                        column.SetFloat(g, average == 0 ? 0.0 : average);
                    }
                    break;
                case AggregateKind::kMin:
                case AggregateKind::kMax:
                    break;
                }
            }
            result.columns.push_back(std::move(column));
        }
        return result;
    }

    const AggregatePlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    DataChunk groups_; // one row per group: its group values
    std::vector<ExpressionEvaluator> group_exprs_;
    bool prepared_ = false;
    std::vector<std::uint32_t> row_groups_; // Consume's: each row's group
    std::vector<State> states_;
    std::unordered_map<std::string, std::size_t> group_of_;
    std::size_t group_count_ = 0;
    RowEmitter emitter_;
    std::vector<TotalsFilter> totals_filters_;
    std::vector<std::optional<std::uint32_t>> totals_arguments_; // per state; none for count(*)
};

// Whether two values of these types encode equally (AppendKey) exactly when they are equal: the
// same physical type, and for integers and DECIMALs the same scale.
bool SameKeyEncoding(const LogicalType &a, const LogicalType &b) noexcept
{
    const auto scale = [](const LogicalType &type)
    { return type.Id() == TypeId::kDecimal ? type.Scale() : 0; };
    return PhysicalOf(a) == PhysicalOf(b) && scale(a) == scale(b) && !IsNull(a) && !IsNull(b);
}

bool ReadsOnly(const BoundExpr &expr, const std::vector<ColumnBinding> &bindings)
{
    bool has_subquery = false;
    ForEachExpr(expr, [&](const BoundExpr &node)
                { has_subquery = has_subquery || isa<BoundSubquery>(&node); });
    if (has_subquery)
    {
        return false;
    }
    std::vector<ColumnBinding> used;
    CollectBindings(expr, used);
    return !used.empty() &&
           std::all_of(
               used.begin(), used.end(), [&](const ColumnBinding &binding)
               { return std::find(bindings.begin(), bindings.end(), binding) != bindings.end(); });
}

// Joins two inputs; the right one is read into memory first. When the condition has equalities
// between an expression of each side, the right rows are put in a hash table on those keys and
// each left row is paired only with the rows of its key (a hash join); otherwise it is paired
// with every right row (a nested-loop join). Either way the whole condition decides which pairs
// match, so NULL keys and the other parts of the condition work alike.
class JoinOperator final : public PhysicalOperator
{
public:
    JoinOperator(const JoinPlan &plan, OperatorPtr left, OperatorPtr right,
                 ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), left_(std::move(left)),
          right_(std::move(right)), context_(context)
    {
    }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(left_->Init());
        MAPSQL_RETURN_IF_ERROR(right_->Init());
        MAPSQL_ASSIGN_OR_RETURN(right_rows_, Drain(*right_));
        right_matched_.assign(right_rows_.size, 0);
        if (plan_.Condition() == nullptr)
        {
            all_rows_ = Identity(right_rows_.size);
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(
            ExpressionEvaluator evaluator,
            ExpressionEvaluator::Create(*plan_.Condition(), Layout(), context_));
        condition_ = std::make_unique<ExpressionEvaluator>(std::move(evaluator));
        MAPSQL_RETURN_IF_ERROR(BuildHashTable());
        if (left_keys_.empty())
        {
            all_rows_ = Identity(right_rows_.size);
        }
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override
    {
        out.Initialize(Types());
        const JoinKind kind = plan_.Join();
        const bool keep_left = kind == JoinKind::kLeft || kind == JoinKind::kFull;
        const bool keep_right = kind == JoinKind::kRight || kind == JoinKind::kFull;
        const std::size_t left_width = left_->Types().size();
        while (out.size < kBatchSize)
        {
            if (left_done_)
            {
                // The right rows no left row matched, with NULLs for the left side.
                for (; keep_right && unmatched_ < right_rows_.size && out.size < kBatchSize;
                     ++unmatched_)
                {
                    if (right_matched_[unmatched_] == 0)
                    {
                        for (std::size_t c = 0; c < left_width; ++c)
                        {
                            out.columns[c].Resize(out.size + 1);
                        }
                        for (std::size_t c = 0; c < right_rows_.columns.size(); ++c)
                        {
                            out.columns[left_width + c].AppendRow(right_rows_.columns[c],
                                                                  unmatched_);
                        }
                        ++out.size;
                    }
                }
                break;
            }
            if (left_row_ >= left_batch_.size)
            {
                MAPSQL_ASSIGN_OR_RETURN(const bool more, left_->Next(left_batch_));
                left_done_ = !more;
                if (more)
                {
                    MAPSQL_RETURN_IF_ERROR(StartLeftBatch());
                }
                continue;
            }
            if (candidate_ < candidates_->size())
            {
                MAPSQL_RETURN_IF_ERROR(JoinSlice(out));
                continue;
            }
            if (!left_matched_ && keep_left)
            {
                for (std::size_t c = 0; c < left_width; ++c)
                {
                    out.columns[c].AppendRow(left_batch_.columns[c], left_row_);
                }
                for (std::size_t c = left_width; c < out.columns.size(); ++c)
                {
                    out.columns[c].Resize(out.size + 1);
                }
                ++out.size;
            }
            ++left_row_;
            StartLeftRow();
        }
        return out.size > 0;
    }

private:
    // Finds the condition's equalities between the two sides and hashes the right rows by them.
    Status BuildHashTable()
    {
        std::vector<ExprPtr> parts;
        SplitConjunction(plan_.Condition()->Clone(), parts);
        const std::vector<ColumnBinding> &left_layout = left_->Layout();
        const std::vector<ColumnBinding> &right_layout = right_->Layout();
        for (ExprPtr &part : parts)
        {
            const auto *equal = dyn_cast<BoundBinary>(part.get());
            if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
            {
                continue;
            }
            const BoundExpr *a = &equal->Child(0);
            const BoundExpr *b = &equal->Child(1);
            if (ReadsOnly(*b, left_layout) && ReadsOnly(*a, right_layout))
            {
                std::swap(a, b);
            }
            if (!ReadsOnly(*a, left_layout) || !ReadsOnly(*b, right_layout) ||
                !SameKeyEncoding(a->Type(), b->Type()))
            {
                continue;
            }
            MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator left_key,
                                    ExpressionEvaluator::Create(*a, left_layout, context_));
            MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator right_key,
                                    ExpressionEvaluator::Create(*b, right_layout, context_));
            left_keys_.push_back(std::move(left_key));
            right_keys_.push_back(std::move(right_key));
            key_exprs_.push_back(std::move(part)); // keeps a and b alive
        }
        if (left_keys_.empty())
        {
            return Status::Ok();
        }
        std::vector<const Vector *> keys;
        for (ExpressionEvaluator &key : right_keys_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, key.Evaluate(right_rows_));
            keys.push_back(values);
        }
        for (std::size_t row = 0; row < right_rows_.size; ++row)
        {
            std::string key;
            if (MakeKey(keys, row, key))
            {
                table_[key].push_back(static_cast<std::uint32_t>(row));
            }
        }
        return Status::Ok();
    }

    // The hash key of a row, or false if a part of it is NULL (which matches nothing).
    static bool MakeKey(const std::vector<const Vector *> &keys, std::size_t row, std::string &key)
    {
        for (const Vector *values : keys)
        {
            if (values->IsNull(row))
            {
                return false;
            }
            AppendKey(*values, row, key);
        }
        return true;
    }

    Status StartLeftBatch()
    {
        left_row_ = 0;
        left_key_values_.clear();
        for (ExpressionEvaluator &key : left_keys_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, key.Evaluate(left_batch_));
            left_key_values_.push_back(values);
        }
        StartLeftRow();
        return Status::Ok();
    }

    void StartLeftRow()
    {
        candidate_ = 0;
        left_matched_ = false;
        candidates_ = &all_rows_;
        if (left_keys_.empty() || left_row_ >= left_batch_.size)
        {
            return;
        }
        static const std::vector<std::uint32_t> kNone;
        candidates_ = &kNone;
        std::string key;
        if (MakeKey(left_key_values_, left_row_, key))
        {
            if (const auto found = table_.find(key); found != table_.end())
            {
                candidates_ = &found->second;
            }
        }
    }

    // Pairs the current left row with the next slice of its candidate right rows and keeps the
    // pairs that meet the condition.
    Status JoinSlice(DataChunk &out)
    {
        const std::size_t end = std::min(candidates_->size(), candidate_ + kBatchSize);
        const std::span<const std::uint32_t> rows =
            std::span(*candidates_).subspan(candidate_, end - candidate_);
        pairs_.columns.clear();
        for (const Vector &column : left_batch_.columns)
        {
            Vector repeated(column.Type(), rows.size());
            for (std::size_t i = 0; i < rows.size(); ++i)
            {
                repeated.CopyRow(column, left_row_, i);
            }
            pairs_.columns.push_back(std::move(repeated));
        }
        for (const Vector &column : right_rows_.columns)
        {
            Vector slice(column.Type(), rows.size());
            for (std::size_t i = 0; i < rows.size(); ++i)
            {
                slice.CopyRow(column, rows[i], i);
            }
            pairs_.columns.push_back(std::move(slice));
        }
        pairs_.size = rows.size();
        Selection matches = Selection::All(rows.size());
        if (condition_ != nullptr)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *condition, condition_->Evaluate(pairs_));
            matches = SelectTrue(*condition, matches);
        }
        matches.ForEach(
            [&](std::size_t i)
            {
                for (std::size_t c = 0; c < pairs_.columns.size(); ++c)
                {
                    out.columns[c].AppendRow(pairs_.columns[c], i);
                }
                ++out.size;
                right_matched_[rows[i]] = 1;
                left_matched_ = true;
            });
        candidate_ = end;
        return Status::Ok();
    }

    const JoinPlan &plan_;
    OperatorPtr left_;
    OperatorPtr right_;
    ExecutionContext &context_;
    std::unique_ptr<ExpressionEvaluator> condition_;
    DataChunk right_rows_;
    std::vector<std::uint8_t> right_matched_;
    // The hash join's keys: an evaluator per side for each equality, and the right rows by key.
    std::vector<ExprPtr> key_exprs_;
    std::vector<ExpressionEvaluator> left_keys_;
    std::vector<ExpressionEvaluator> right_keys_;
    std::unordered_map<std::string, std::vector<std::uint32_t>> table_;
    std::vector<std::uint32_t> all_rows_; // the candidates without keys: every right row
    DataChunk left_batch_;
    std::vector<const Vector *> left_key_values_;
    std::size_t left_row_ = 0;
    const std::vector<std::uint32_t> *candidates_ = &all_rows_;
    std::size_t candidate_ = 0;
    bool left_matched_ = false;
    bool left_done_ = false;
    std::size_t unmatched_ = 0;
    DataChunk pairs_;
};

// UNION, INTERSECT and EXCEPT, with or without ALL. Both inputs have the same column types.
class SetOperationOperator final : public PhysicalOperator
{
public:
    SetOperationOperator(const SetOperationPlan &plan, OperatorPtr left, OperatorPtr right)
        : PhysicalOperator(plan.Bindings(), plan.Types()), op_(plan.Op()), all_(plan.IsAll()),
          left_(std::move(left)), right_(std::move(right))
    {
    }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(left_->Init());
        MAPSQL_RETURN_IF_ERROR(right_->Init());
        if (op_ == SetOpKind::kUnion)
        {
            return Status::Ok();
        }
        // INTERSECT and EXCEPT: count the right side's rows first.
        DataChunk batch;
        while (true)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool more, right_->Next(batch));
            if (!more)
            {
                return Status::Ok();
            }
            for (std::size_t row = 0; row < batch.size; ++row)
            {
                ++right_counts_[RowKey(batch, row)];
            }
        }
    }

    Result<bool> Next(DataChunk &out) override
    {
        while (true)
        {
            PhysicalOperator &source = on_right_ ? *right_ : *left_;
            MAPSQL_ASSIGN_OR_RETURN(const bool more, source.Next(input_));
            if (!more)
            {
                if (op_ == SetOpKind::kUnion && !on_right_)
                {
                    on_right_ = true;
                    continue;
                }
                return false;
            }
            std::vector<std::uint32_t> rows;
            for (std::size_t row = 0; row < input_.size; ++row)
            {
                if (Keep(input_, row))
                {
                    rows.push_back(static_cast<std::uint32_t>(row));
                }
            }
            if (rows.empty())
            {
                continue;
            }
            Gather(input_, rows, out);
            return true;
        }
    }

private:
    bool Keep(const DataChunk &chunk, std::size_t row)
    {
        if (op_ == SetOpKind::kUnion && all_)
        {
            return true;
        }
        std::string key = RowKey(chunk, row);
        if (op_ == SetOpKind::kUnion)
        {
            return emitted_.insert(std::move(key)).second;
        }
        const auto found = right_counts_.find(key);
        const bool in_right = found != right_counts_.end() && found->second > 0;
        if (all_)
        {
            if (in_right)
            {
                --found->second; // each right row cancels or matches one left row
            }
            return op_ == SetOpKind::kIntersect ? in_right : !in_right;
        }
        if (op_ == SetOpKind::kIntersect ? !in_right : in_right)
        {
            return false;
        }
        return emitted_.insert(std::move(key)).second;
    }

    SetOpKind op_;
    bool all_;
    OperatorPtr left_;
    OperatorPtr right_;
    std::unordered_map<std::string, std::uint64_t> right_counts_;
    std::unordered_set<std::string> emitted_;
    bool on_right_ = false;
    DataChunk input_;
};

// INSERT, UPDATE and DELETE. Each reads all of its input before changing anything, so a scan of
// the table being changed never sees the changes (the "Halloween problem": an UPDATE appends new
// rows, which a scan still running would read again). Every row is checked before the first one
// is written, so a bad value changes nothing. The output is the rows inserted, the new rows, or
// the rows deleted, for RETURNING and the count of changed rows.
class ChangeOperator final : public PhysicalOperator
{
public:
    ChangeOperator(const LogicalPlan &plan, Table &table, OperatorPtr child,
                   const ChangeHandler *changes)
        : PhysicalOperator(plan.Bindings(), plan.Types()), kind_(plan.Kind()), table_(table),
          child_(std::move(child)), changes_(changes)
    {
        if (const auto *update = dyn_cast<UpdatePlan>(&plan))
        {
            written_ = update->Written();
        }
    }

    bool Reusable() const noexcept override { return child_->Reusable(); }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
        MAPSQL_ASSIGN_OR_RETURN(DataChunk input, Drain(*child_));
        if (kind_ == PlanKind::kDelete)
        {
            return InitDelete(std::move(input));
        }
        // INSERT's input is the rows; UPDATE's and DELETE's start with the row ID.
        const bool has_id = kind_ != PlanKind::kInsert;
        std::vector<RowId> ids;
        std::vector<std::vector<Value>> rows;
        for (std::size_t row = 0; row < input.size; ++row)
        {
            std::vector<Value> values = input.Row(row);
            if (has_id)
            {
                ids.emplace_back(static_cast<std::uint64_t>(values[0].GetInteger()));
                values.erase(values.begin());
            }
            if (kind_ != PlanKind::kDelete && changes_ == nullptr)
            {
                MAPSQL_RETURN_IF_ERROR(table_.CheckRow(values));
            }
            rows.push_back(std::move(values));
        }
        if (changes_ != nullptr)
        {
            const std::span<const std::vector<Value>> new_rows =
                kind_ == PlanKind::kDelete ? std::span<const std::vector<Value>>() : rows;
            MAPSQL_RETURN_IF_ERROR((*changes_)(kind_, table_, ids, new_rows, written_));
        }
        for (std::size_t i = 0; i < rows.size() && changes_ == nullptr; ++i)
        {
            switch (kind_)
            {
            case PlanKind::kInsert:
                MAPSQL_RETURN_IF_ERROR(table_.Insert(rows[i]).GetStatus());
                break;
            case PlanKind::kUpdate:
                MAPSQL_RETURN_IF_ERROR(table_.Update(ids[i], rows[i], written_).GetStatus());
                break;
            default:
                MAPSQL_RETURN_IF_ERROR(table_.Delete(ids[i]));
                break;
            }
        }
        // The rows go out as they came (without the ID), for RETURNING.
        DataChunk output;
        if (ColumnsAre(input.columns, Types(), has_id ? 1 : 0))
        {
            output.columns.assign(std::make_move_iterator(input.columns.begin() + (has_id ? 1 : 0)),
                                  std::make_move_iterator(input.columns.end()));
            output.size = input.size;
        }
        else
        {
            output.Initialize(Types());
            for (const std::vector<Value> &values : rows)
            {
                output.AppendRow(values);
            }
        }
        emitter_.Reset(std::move(output), Identity(rows.size()));
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override { return emitter_.Next(out); }

private:
    // DELETE: the IDs come from the first column, and the rest (the old rows, for RETURNING) go
    // out as they came, without a Value made for each.
    Status InitDelete(DataChunk input)
    {
        std::vector<RowId> ids;
        ids.reserve(input.size);
        for (std::size_t row = 0; row < input.size; ++row)
        {
            ids.emplace_back(static_cast<std::uint64_t>(input.columns[0].GetInteger(row)));
        }
        if (changes_ != nullptr)
        {
            MAPSQL_RETURN_IF_ERROR((*changes_)(kind_, table_, ids, {}, {}));
        }
        else
        {
            MAPSQL_RETURN_IF_ERROR(table_.DeleteMany(ids));
        }
        DataChunk output;
        if (input.columns.empty())
        {
            output.Initialize(Types()); // no rows came, not even the ID column
        }
        else
        {
            output.columns.assign(std::make_move_iterator(input.columns.begin() + 1),
                                  std::make_move_iterator(input.columns.end()));
            output.size = input.size;
        }
        const std::size_t count = output.size;
        emitter_.Reset(std::move(output), Identity(count));
        return Status::Ok();
    }

    PlanKind kind_;
    Table &table_;
    OperatorPtr child_;
    const ChangeHandler *changes_;
    std::vector<std::uint32_t> written_; // UPDATE's SET columns
    RowEmitter emitter_;
};

} // namespace

Result<std::unique_ptr<PhysicalOperator>>
BuildOperator(const LogicalPlan &plan, ExecutionContext &context, const ChangeHandler *changes)
{
    std::vector<OperatorPtr> children;
    for (const PlanPtr &child : plan.Children())
    {
        MAPSQL_ASSIGN_OR_RETURN(OperatorPtr built, BuildOperator(*child, context, changes));
        children.push_back(std::move(built));
    }
    switch (plan.Kind())
    {
    case PlanKind::kScan:
        return OperatorPtr(std::make_unique<ScanOperator>(*cast<ScanPlan>(&plan), context));
    case PlanKind::kValues:
        return OperatorPtr(std::make_unique<ValuesOperator>(*cast<ValuesPlan>(&plan), context));
    case PlanKind::kSingleRow:
        return OperatorPtr(std::make_unique<SingleRowOperator>());
    case PlanKind::kFilter:
        return OperatorPtr(std::make_unique<FilterOperator>(*cast<FilterPlan>(&plan),
                                                            std::move(children[0]), context));
    case PlanKind::kProject:
        return OperatorPtr(std::make_unique<ProjectOperator>(*cast<ProjectPlan>(&plan),
                                                             std::move(children[0]), context));
    case PlanKind::kAggregate:
        return OperatorPtr(std::make_unique<AggregateOperator>(*cast<AggregatePlan>(&plan),
                                                               std::move(children[0]), context));
    case PlanKind::kJoin:
        return OperatorPtr(std::make_unique<JoinOperator>(
            *cast<JoinPlan>(&plan), std::move(children[0]), std::move(children[1]), context));
    case PlanKind::kSort:
        return OperatorPtr(std::make_unique<SortOperator>(*cast<SortPlan>(&plan),
                                                          std::move(children[0]), context));
    case PlanKind::kLimit:
        return OperatorPtr(
            std::make_unique<LimitOperator>(*cast<LimitPlan>(&plan), std::move(children[0])));
    case PlanKind::kDistinct:
        return OperatorPtr(
            std::make_unique<DistinctOperator>(*cast<DistinctPlan>(&plan), std::move(children[0])));
    case PlanKind::kSetOperation:
        return OperatorPtr(std::make_unique<SetOperationOperator>(
            *cast<SetOperationPlan>(&plan), std::move(children[0]), std::move(children[1])));
    case PlanKind::kInsert:
        return OperatorPtr(std::make_unique<ChangeOperator>(
            plan, cast<InsertPlan>(&plan)->GetTable(), std::move(children[0]), changes));
    case PlanKind::kUpdate:
        return OperatorPtr(std::make_unique<ChangeOperator>(
            plan, cast<UpdatePlan>(&plan)->GetTable(), std::move(children[0]), changes));
    case PlanKind::kDelete:
        return OperatorPtr(std::make_unique<ChangeOperator>(
            plan, cast<DeletePlan>(&plan)->GetTable(), std::move(children[0]), changes));
    }
    return Status(ErrorCode::kNotSupported, "this plan can't run yet: " + plan.Describe());
}

Status RunPlan(const LogicalPlan &plan, ExecutionContext &context, const BatchConsumer &consume,
               const ChangeHandler *changes)
{
    MAPSQL_ASSIGN_OR_RETURN(OperatorPtr root, BuildOperator(plan, context, changes));
    return RunOperators(*root, consume);
}

Status RunOperators(PhysicalOperator &root, const BatchConsumer &consume)
{
    MAPSQL_RETURN_IF_ERROR(root.Init());
    DataChunk batch;
    while (true)
    {
        MAPSQL_ASSIGN_OR_RETURN(const bool more, root.Next(batch));
        if (!more)
        {
            return Status::Ok();
        }
        if (batch.size == 0)
        {
            continue;
        }
        MAPSQL_ASSIGN_OR_RETURN(const bool wanted, consume(batch));
        if (!wanted)
        {
            return Status::Ok();
        }
    }
}

PlanRunner ExecutorPlanRunner()
{
    return [](const LogicalPlan &plan, ExecutionContext &context, BatchConsumer consume)
    { return RunPlan(plan, context, consume); };
}

} // namespace mapsql
