#include "execution/executor.h"

#include "binder/type_rules.h"
#include "catalog/database.h"
#include "common/casting.h"
#include "common/checked_math.h"
#include "execution/cast.h"
#include "types/number.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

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

// Copies rows `begin` to `end` (not included) of `input` into `out`, replacing its contents.
void GatherRange(const DataChunk &input, std::size_t begin, std::size_t end, DataChunk &out)
{
    out.columns.clear();
    for (const Vector &column : input.columns)
    {
        Vector copy(column.Type(), end - begin);
        for (std::size_t i = begin; i < end; ++i)
        {
            copy.CopyRow(column, i, i - begin);
        }
        out.columns.push_back(std::move(copy));
    }
    out.size = end - begin;
}

// Copies the rows `rows` selects of `input` into `out`, replacing its contents.
void GatherSelected(const DataChunk &input, const Selection &rows, DataChunk &out)
{
    if (rows.IsAll())
    {
        GatherRange(input, 0, rows.Count(), out);
    }
    else
    {
        Gather(input, rows.List(), out);
    }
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
// Whether evaluating `expr` touches nothing but its own evaluator, its input batch and the
// statement's parameters, so that a worker thread may evaluate it: no subquery, no function
// (scalar functions may be nondeterministic or call routines), no routine call.
bool RunsOnAnyThread(const BoundExpr &expr)
{
    switch (expr.Kind())
    {
    case BoundExprKind::kConstant:
    case BoundExprKind::kParameter:
    case BoundExprKind::kUnary:
    case BoundExprKind::kBinary:
    case BoundExprKind::kCast:
    case BoundExprKind::kCase:
    case BoundExprKind::kInList:
    case BoundExprKind::kLike:
        break;
    case BoundExprKind::kColumnRef:
        if (cast<BoundColumnRef>(&expr)->Depth() != 0)
        {
            return false; // an enclosing query's value
        }
        break;
    case BoundExprKind::kFunction:
    case BoundExprKind::kAggregate:
    case BoundExprKind::kSubquery:
    case BoundExprKind::kUserCall:
        return false;
    }
    return std::all_of(expr.Children().begin(), expr.Children().end(),
                       [](const std::unique_ptr<BoundExpr> &child)
                       { return child == nullptr || RunsOnAnyThread(*child); });
}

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
        if (found_)
        {
            spare_ids_ = std::move(*found_); // its memory serves the next run
            found_.reset();
        }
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

    // ----- For parallel scans (AggregateOperator) -----

    // What one worker thread reads with: evaluators of its own for the filters, and its batch.
    struct Worker
    {
        std::vector<ExpressionEvaluator> filters;
        Selection selection = Selection::All(0); // what the filters keep, its memory kept
        DataChunk batch;
        std::vector<Vector *> targets;
        std::vector<RowId> row_ids;
    };

    // Whether this scan, initialized, may be split among threads: a full scan (no index to
    // follow, no zone map, which leaves few row groups to read, no row groups taken from their
    // totals) whose filters can run on any thread.
    bool Splittable() const
    {
        return !found_ && !covered_ && zones_.empty() &&
               std::all_of(plan_.Filters().Get().begin(), plan_.Filters().Get().end(),
                           [](const ExprPtr &filter) { return RunsOnAnyThread(*filter); });
    }

    std::uint32_t RowGroupCount() const { return plan_.GetTable().Store().RowGroupCount(); }
    // How many threads a split scan of this table gains from (measured): every one when each
    // column read has a column-format group of its own or nearly (the column layout: a page or two
    // per row group); none otherwise. A row group of a row-format or wide group is many pages,
    // each fetched through the shared pool's mutex: a table of 125-byte rows gained 1.6x on 4
    // threads, one of 1 KB rows lost 37%, and PAX lost on 4 threads too.
    std::size_t ThreadsWorthIt(std::size_t threads) const
    {
        const TableStore &store = plan_.GetTable().Store();
        for (const std::uint32_t column : stored_columns_)
        {
            if (store.InRowFormat(column) || store.GroupWidth(column) > 2)
            {
                return 1;
            }
        }
        return threads;
    }

    // Made on the connection's thread, for one worker.
    Result<std::unique_ptr<Worker>> MakeWorker() const
    {
        auto worker = std::make_unique<Worker>();
        MAPSQL_ASSIGN_OR_RETURN(worker->filters,
                                MakeEvaluators(plan_.Filters().Get(), Layout(), context_));
        worker->batch.Initialize(Types());
        return worker;
    }

    // Reads row group `group` into the worker's batch, keeping the rows its filters pass: what
    // Next does for one row group. False if no row passes. On a worker thread, while the pager's
    // pool is shared.
    Result<bool> ReadGroup(std::uint32_t group, Worker &worker) const
    {
        DataChunk &out = worker.batch;
        if (!HasColumnsOf(out))
        {
            out.Initialize(Types());
        }
        // Again each time: filtering may have replaced the batch's vectors.
        worker.targets.clear();
        for (std::size_t c = 0; c < plan_.Columns().size(); ++c)
        {
            if (plan_.Columns()[c] != kRowIdColumn)
            {
                worker.targets.push_back(&out.columns[c]);
            }
        }
        MAPSQL_RETURN_IF_ERROR(plan_.GetTable().Store().ReadRowGroupInto(
            group, stored_columns_, worker.targets, worker.row_ids));
        const std::size_t count = worker.row_ids.size();
        if (count == 0)
        {
            return false;
        }
        for (std::size_t c = 0; c < plan_.Columns().size(); ++c)
        {
            if (plan_.Columns()[c] == kRowIdColumn)
            {
                Vector &column = out.columns[c];
                column.Reset(count);
                for (std::size_t i = 0; i < count; ++i)
                {
                    column.SetInteger(i, static_cast<std::int64_t>(worker.row_ids[i].Value()));
                }
            }
        }
        out.size = count;
        return KeepMatching(out, worker.filters, worker.selection);
    }

    bool Reusable() const noexcept override { return true; }

    Result<bool> Next(DataChunk &out) override
    {
        TableStore &store = plan_.GetTable().Store();
        if (found_)
        {
            while (next_found_ < found_->size())
            {
                const std::size_t count = std::min(kFoundBatch, found_->size() - next_found_);
                const std::span<const RowId> ids(found_->data() + next_found_, count);
                // Straight into the batch's vectors. An index only holds live rows (a delete
                // removes its entries first), so a scan that needs no column of them, such as
                // count(*), needn't read them.
                if (!HasColumnsOf(out))
                {
                    out.Initialize(Types());
                }
                targets_.clear();
                for (std::size_t c = 0; c < plan_.Columns().size(); ++c)
                {
                    if (plan_.Columns()[c] == kRowIdColumn)
                    {
                        Vector &column = out.columns[c];
                        column.Reset(count);
                        for (std::size_t i = 0; i < count; ++i)
                        {
                            column.SetInteger(i, static_cast<std::int64_t>(ids[i].Value()));
                        }
                    }
                    else
                    {
                        targets_.push_back(&out.columns[c]);
                    }
                }
                if (!stored_columns_.empty())
                {
                    MAPSQL_RETURN_IF_ERROR(store.GetInto(ids, stored_columns_, targets_));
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
        std::optional<ZoneMapIndex::EncodedBound> low_key; // encoded once, for every row group
        std::optional<ZoneMapIndex::EncodedBound> high_key;
    };

    // Applies the filters to `out`, keeping the rows that meet them all; false if none does.
    Result<bool> KeepMatching(DataChunk &out) { return KeepMatching(out, filters_, selection_); }
    static Result<bool> KeepMatching(DataChunk &out, std::vector<ExpressionEvaluator> &filters,
                                     Selection &rows)
    {
        if (filters.empty())
        {
            return true;
        }
        rows.SelectAll(out.size);
        for (ExpressionEvaluator &filter : filters)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *condition, filter.Evaluate(out, rows));
            KeepTrue(*condition, rows);
        }
        if (rows.Count() == 0)
        {
            return false;
        }
        if (!rows.IsAll())
        {
            DataChunk all = std::move(out);
            Gather(all, rows.List(), out);
        }
        return true;
    }

    bool RuledOut(std::uint32_t group) const
    {
        for (const Zone &zone : zones_)
        {
            if (!zone_map_->MayContain(group, zone.column, zone.low_key, zone.high_key))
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
                Zone zone{condition.column, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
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
                    zone.low_key = ZoneMapIndex::Encode(zone.low);
                    zone.high_key = ZoneMapIndex::Encode(zone.high);
                    zones_.push_back(std::move(zone));
                }
            }
            return Status::Ok();
        }
        std::vector<Value> &equal = equal_;
        equal.clear();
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
        std::vector<RowId> &ids = spare_ids_;
        ids.clear();
        // Appends the rows found to `ids`.
        const auto find = [&](const std::optional<KeyBound> &low,
                              const std::optional<KeyBound> &high) -> Status
        {
            if (auto *tree = dyn_cast<BTreeIndex>(access.index))
            {
                return tree->FindInto(equal, low, high, ids);
            }
            MAPSQL_ASSIGN_OR_RETURN(const std::vector<RowId> more,
                                    cast<HashTableIndex>(access.index)->Find(equal));
            ids.insert(ids.end(), more.begin(), more.end());
            return Status::Ok();
        };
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
                MAPSQL_RETURN_IF_ERROR(find({}, {}));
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
            MAPSQL_RETURN_IF_ERROR(find(low, high));
        }
        // In ID order, as a full scan would give them.
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        found_.emplace(std::move(ids));
        return Status::Ok();
    }

    const ScanPlan &plan_;
    ExecutionContext &context_;
    std::vector<std::uint32_t> stored_columns_;
    std::vector<ExpressionEvaluator> filters_;
    Selection selection_ = Selection::All(0); // what the filters keep, its memory kept
    std::uint32_t group_ = 0;
    std::vector<Vector *> targets_; // the batch's vectors of the stored columns
    std::vector<RowId> row_ids_;
    CoveredGroups covered_;
    bool prepared_ = false;                   // stored_columns_ and filters_ are made
    std::optional<std::vector<RowId>> found_; // the rows an index found
    std::vector<RowId> spare_ids_;            // found_'s memory between runs
    std::vector<Value> equal_;                // an index access's key values, kept for the same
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
            rows_.SelectAll(input_.size);
            KeepTrue(*condition, rows_);
            if (rows_.Count() == 0)
            {
                continue;
            }
            GatherSelected(input_, rows_, out);
            return true;
        }
    }

private:
    const FilterPlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    std::unique_ptr<ExpressionEvaluator> condition_;
    DataChunk input_;
    Selection rows_ = Selection::All(0); // the rows the condition keeps, its memory kept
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
        // Copied into the vectors `out` already has, which keeps their memory from batch to
        // batch and from run to run.
        out.columns.resize(exprs_.size());
        for (std::size_t i = 0; i < exprs_.size(); ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *column, exprs_[i].Evaluate(input_));
            out.columns[i] = *column;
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

// Every row of an operator's output, into `all`, with `batch` for each batch the operator gives:
// both keep their vectors' memory, which a kept plan's next run fills again.
Status DrainInto(PhysicalOperator &op, DataChunk &all, DataChunk &batch)
{
    bool first = true;
    while (true)
    {
        MAPSQL_ASSIGN_OR_RETURN(const bool more, op.Next(batch));
        if (!more)
        {
            break;
        }
        if (first && batch.columns.size() == op.Types().size())
        {
            std::swap(all, batch); // the first batch is taken as it is, not row by row
            first = false;
            continue;
        }
        if (first)
        {
            all.Initialize(op.Types());
            first = false;
        }
        for (std::size_t row = 0; row < batch.size; ++row)
        {
            all.AppendRow(batch, row);
        }
    }
    if (first)
    {
        all.Initialize(op.Types()); // no batch came
    }
    return Status::Ok();
}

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
        in_order_ = false;
        count_ = order_.size();
        next_ = 0;
    }
    // Every row of `rows`, in order. The chunks are swapped, so `rows` gets the emitter's last
    // one, whose vectors the caller can fill again; and rows that fit one batch go out the same
    // way, swapped rather than copied.
    void SwapIn(DataChunk &rows)
    {
        std::swap(rows_, rows);
        order_.clear();
        in_order_ = true;
        count_ = rows_.size;
        next_ = 0;
    }

    bool Next(DataChunk &out)
    {
        if (next_ >= count_)
        {
            return false;
        }
        if (in_order_ && next_ == 0 && count_ <= kBatchSize)
        {
            std::swap(out, rows_);
            next_ = count_;
            return true;
        }
        const std::size_t end = std::min(count_, next_ + kBatchSize);
        if (in_order_)
        {
            GatherRange(rows_, next_, end, out);
        }
        else
        {
            Gather(rows_, std::span(order_).subspan(next_, end - next_), out);
        }
        next_ = end;
        return true;
    }

private:
    DataChunk rows_;
    std::vector<std::uint32_t> order_;
    bool in_order_ = false; // SwapIn's: every row in order, with no order_
    std::size_t count_ = 0; // the rows to hand out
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
          context_(context), group_types_(plan.Groups().Types())
    {
    }

    // Another run starts from no groups, with the evaluators built for the first.
    bool Reusable() const noexcept override { return child_->Reusable(); }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
        MAPSQL_RETURN_IF_ERROR(PrepareFor(child_->Layout()));
        ResetRun();
        MAPSQL_RETURN_IF_ERROR(PrepareTotals());
        bool done = false;
        if (ScanOperator *scan = SplittableScan())
        {
            MAPSQL_ASSIGN_OR_RETURN(done, RunParallel(*scan));
            if (!done)
            {
                // A worker met an error: run on this thread, which reports it as a one-thread
                // scan always has.
                MAPSQL_RETURN_IF_ERROR(child_->Init());
                ResetRun();
                MAPSQL_RETURN_IF_ERROR(PrepareTotals());
            }
        }
        while (!done)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool more, child_->Next(input_));
            if (!more)
            {
                break;
            }
            MAPSQL_RETURN_IF_ERROR(Consume(input_, group_exprs_));
        }
        if (group_count_ == 0 && plan_.Groups().size() == 0)
        {
            AddGroup(); // no GROUP BY: one row, even for no input
        }
        MAPSQL_RETURN_IF_ERROR(Finish(result_));
        emitter_.SwapIn(result_);
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override { return emitter_.Next(out); }

private:
    // The evaluators, built once, for input of `layout`.
    Status PrepareFor(const std::vector<ColumnBinding> &layout)
    {
        if (prepared_)
        {
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(group_exprs_,
                                MakeEvaluators(plan_.Groups().Get(), layout, context_));
        for (const ExprPtr &expr : plan_.Aggregates().Get())
        {
            const auto &aggregate = *cast<BoundAggregate>(expr.get());
            State state;
            state.aggregate = &aggregate;
            if (!aggregate.Children().empty())
            {
                MAPSQL_ASSIGN_OR_RETURN(state.argument, ExpressionEvaluator::Create(
                                                            aggregate.Child(0), layout, context_));
            }
            states_.push_back(std::move(state));
        }
        prepared_ = true;
        return Status::Ok();
    }

    // No groups, as a run starts.
    void ResetRun()
    {
        for (ExpressionEvaluator &group : group_exprs_)
        {
            group.Reset();
        }
        for (State &state : states_)
        {
            if (state.argument)
            {
                state.argument->Reset();
                // Its vector from an earlier run, emptied (Finish swaps it out), or a new one.
                const LogicalType &type = state.aggregate->Child(0).Type();
                if (state.extreme.Type() == type)
                {
                    state.extreme.Reset(0);
                }
                else
                {
                    state.extreme = Vector(type);
                }
            }
            state.counts.clear();
            state.sums.clear();
            state.float_sums.clear();
            state.compensation.clear();
            state.lows.clear();
            state.highs.clear();
            state.distinct.clear();
        }
        // The group columns too keep their vectors from run to run (Finish swaps them out).
        if (ColumnsAre(groups_.columns, group_types_, 0))
        {
            groups_.Reset();
        }
        else
        {
            groups_ = DataChunk();
            groups_.Initialize(group_types_);
        }
        group_of_.clear();
        group_count_ = 0;
        one_key_.clear();
        one_key_count_ = 0;
        null_group_.reset();
        totals_filters_.clear();
        totals_arguments_.clear();
    }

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
        // A parallel scan's partial (track_prefixes_): the lowest and highest running integer
        // sum, so that merging finds where a one-thread scan's sum would overflow.
        std::vector<std::int64_t> lows;
        std::vector<std::int64_t> highs;
    };

    // ----- Parallel scans -----
    //
    // A full scan of many row groups, outside a writing transaction, whose filters, groups and
    // arguments run on any thread (RunsOnAnyThread), with no DISTINCT aggregate: its row groups
    // go to worker threads kChunkGroups at a time, each chunk aggregated into a partial operator
    // of its own, and the partials are merged into this one in chunk order. So groups come out in
    // the order a one-thread scan finds them, and counts, integer and DECIMAL sums (with where they
    // overflow), min and max are exactly a one-thread scan's whatever the number of threads; REAL
    // and DOUBLE sums and averages are added chunk by chunk, so they can differ from a
    // one-thread scan's in the last bits. A worker that meets an error gives the scan back to
    // this thread, which runs it as before. The workers read through the connection's pager,
    // its pool shared for the while (BufferPool::SetShared).
    static constexpr std::size_t kChunkGroups = 8;

    ScanOperator *SplittableScan()
    {
        // The cheapest tests first: most aggregates, counts through an index among them, stop at
        // the first or second.
        Database *database = context_.GetDatabase();
        if (database == nullptr || !isa<ScanPlan>(plan_.Children()[0].get()) ||
            !totals_arguments_.empty()) // whole row groups come from their totals instead
        {
            return nullptr;
        }
        auto &scan = static_cast<ScanOperator &>(*child_);
        if (scan.RowGroupCount() < 2 * kChunkGroups || !scan.Splittable() ||
            scan.ThreadsWorthIt(database->ScanThreads()) < 2 || database->GetPager().Writing() ||
            !std::all_of(plan_.Groups().Get().begin(), plan_.Groups().Get().end(),
                         [](const ExprPtr &group) { return RunsOnAnyThread(*group); }))
        {
            return nullptr;
        }
        for (const State &state : states_)
        {
            if (state.aggregate->IsDistinct() ||
                !std::all_of(state.aggregate->Children().begin(), state.aggregate->Children().end(),
                             [](const std::unique_ptr<BoundExpr> &argument)
                             { return RunsOnAnyThread(*argument); }))
            {
                return nullptr;
            }
        }
        return &scan;
    }

    // True when the workers' partials are merged in; false when one met an error.
    Result<bool> RunParallel(ScanOperator &scan)
    {
        const std::size_t count = scan.RowGroupCount();
        const std::size_t chunks = (count + kChunkGroups - 1) / kChunkGroups;
        const std::size_t threads =
            std::min(scan.ThreadsWorthIt(context_.GetDatabase()->ScanThreads()), chunks);
        // Everything the workers use is made here, on the connection's thread.
        std::vector<std::unique_ptr<ScanOperator::Worker>> workers;
        for (std::size_t t = 0; t < threads; ++t)
        {
            MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<ScanOperator::Worker> worker,
                                    scan.MakeWorker());
            workers.push_back(std::move(worker));
        }
        std::vector<std::unique_ptr<AggregateOperator>> partials;
        for (std::size_t c = 0; c < chunks; ++c)
        {
            auto partial = std::make_unique<AggregateOperator>(plan_, nullptr, context_);
            MAPSQL_RETURN_IF_ERROR(partial->PrepareFor(child_->Layout()));
            partial->ResetRun();
            partial->track_prefixes_ = true;
            partials.push_back(std::move(partial));
        }
        std::atomic<std::size_t> next{0};
        std::atomic<bool> failed{false};
        const auto work = [&](ScanOperator::Worker &worker)
        {
            for (std::size_t c = next++; c < chunks && !failed; c = next++)
            {
                AggregateOperator &partial = *partials[c];
                const std::size_t end = std::min(count, (c + 1) * kChunkGroups);
                for (std::size_t g = c * kChunkGroups; g < end; ++g)
                {
                    Result<bool> any = scan.ReadGroup(static_cast<std::uint32_t>(g), worker);
                    Status status = any.IsOk() && *any
                                        ? partial.Consume(worker.batch, partial.group_exprs_)
                                        : any.GetStatus();
                    if (!status.IsOk())
                    {
                        failed = true;
                        return;
                    }
                }
            }
        };
        Pager &pager = context_.GetDatabase()->GetPager();
        MAPSQL_RETURN_IF_ERROR(pager.StartReading());
        BufferPool &pool = pager.Cache();
        pool.SetShared(true);
        {
            std::vector<std::thread> running;
            for (std::size_t t = 1; t < threads; ++t)
            {
                running.emplace_back(work, std::ref(*workers[t]));
            }
            work(*workers[0]);
            for (std::thread &thread : running)
            {
                thread.join();
            }
        }
        pool.SetShared(false);
        if (failed)
        {
            return false;
        }
        for (const std::unique_ptr<AggregateOperator> &partial : partials)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool merged, Merge(*partial));
            if (!merged)
            {
                return false;
            }
        }
        return true;
    }

    // Adds a later chunk's partial: its groups in their order (new ones after this operator's),
    // then each aggregate's state. False where a one-thread scan would have failed (an integer
    // sum overflowing), for it to fail there.
    Result<bool> Merge(AggregateOperator &part)
    {
        if (part.group_count_ == 0)
        {
            return true;
        }
        row_groups_.resize(part.group_count_);
        if (plan_.Groups().size() == 0)
        {
            if (group_count_ == 0)
            {
                AddGroup();
            }
            row_groups_[0] = 0;
        }
        else if (plan_.Groups().size() == 1)
        {
            FindGroups(part.groups_.columns[0], part.group_count_);
        }
        else
        {
            std::string key;
            for (std::size_t g = 0; g < part.group_count_; ++g)
            {
                key.clear();
                for (const Vector &column : part.groups_.columns)
                {
                    AppendKey(column, g, key);
                }
                auto [found, added] = group_of_.try_emplace(key, group_count_);
                if (added)
                {
                    AddGroup();
                    for (std::size_t k = 0; k < part.groups_.columns.size(); ++k)
                    {
                        groups_.columns[k].AppendRow(part.groups_.columns[k], g);
                    }
                    ++groups_.size;
                }
                row_groups_[g] = static_cast<std::uint32_t>(found->second);
            }
        }
        for (std::size_t a = 0; a < states_.size(); ++a)
        {
            State &into = states_[a];
            const State &from = part.states_[a];
            const AggregateKind kind = into.aggregate->Aggregate();
            for (std::size_t g = 0; g < part.group_count_; ++g)
            {
                const std::size_t to = row_groups_[g];
                into.counts[to] += from.counts[g];
                if (kind == AggregateKind::kMin || kind == AggregateKind::kMax)
                {
                    if (from.extreme.IsNull(g))
                    {
                        continue;
                    }
                    const bool first = into.extreme.IsNull(to);
                    const int order = first ? 0 : CompareRows(from.extreme, g, into.extreme, to);
                    if (first || (kind == AggregateKind::kMin ? order < 0 : order > 0))
                    {
                        into.extreme.CopyRow(from.extreme, g, to);
                    }
                    continue;
                }
                if (kind == AggregateKind::kSum || kind == AggregateKind::kAvg)
                {
                    std::int64_t check = 0;
                    if (!CheckedAdd(into.sums[to], from.lows[g], check) ||
                        !CheckedAdd(into.sums[to], from.highs[g], check) ||
                        !CheckedAdd(into.sums[to], from.sums[g], into.sums[to]))
                    {
                        return false;
                    }
                    AddFloat(into, to, from.float_sums[g]);
                    AddFloat(into, to, from.compensation[g]);
                }
            }
        }
        return true;
    }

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
            if (track_prefixes_)
            {
                state.lows.push_back(0);
                state.highs.push_back(0);
            }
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
        std::vector<const Vector *> &keys = keys_;
        keys.clear();
        for (ExpressionEvaluator &group : groups)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, group.Evaluate(input));
            keys.push_back(values);
        }
        std::vector<const Vector *> &arguments = arguments_;
        arguments.clear();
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
            }
            for (std::size_t a = 0; a < states_.size(); ++a)
            {
                MAPSQL_RETURN_IF_ERROR(UpdateBatch(states_[a], arguments[a], input.size, {}));
            }
            return Status::Ok();
        }
        // Each row's group first, then each aggregate over the whole batch.
        row_groups_.resize(input.size);
        if (keys.size() == 1)
        {
            FindGroups(*keys[0], input.size);
            for (std::size_t a = 0; a < states_.size(); ++a)
            {
                MAPSQL_RETURN_IF_ERROR(
                    UpdateBatch(states_[a], arguments[a], input.size, row_groups_));
            }
            return Status::Ok();
        }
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

    // ----- One GROUP BY column -----
    //
    // Most GROUP BYs have one column. Its rows find their groups in a table of their own: open
    // addressing on a hash of the value (an integer, a float's bits with -0 as 0, or a string's
    // bytes), each slot holding the hash and the group, and a string compared with the group's
    // own copy in groups_. That is what building an AppendKey string per row and looking it up
    // in group_of_ gives, without the string or the node it allocates per group.
    struct OneKeySlot
    {
        std::uint64_t hash = 0;
        std::uint32_t group = 0; // + 1; 0 for an empty slot
    };

    static std::uint64_t MixBits(std::uint64_t bits) noexcept
    {
        bits ^= bits >> 33;
        bits *= 0xff51afd7ed558ccdull;
        bits ^= bits >> 33;
        return bits | 1; // never 0, so a hash can't look like an empty slot's
    }

    // A hash of a string's bytes, eight at a time: group keys are mostly short, and calling the
    // standard library's hash for each row cost a sixth of a GROUP BY.
    static std::uint64_t HashBytes(std::string_view text) noexcept
    {
        // Fixed-size loads only (overlapping at the ends), which compile to plain moves.
        const auto load64 = [&](std::size_t at)
        {
            std::uint64_t word = 0;
            std::memcpy(&word, text.data() + at, 8);
            return word;
        };
        const auto load32 = [&](std::size_t at)
        {
            std::uint32_t word = 0;
            std::memcpy(&word, text.data() + at, 4);
            return std::uint64_t{word};
        };
        const std::size_t n = text.size();
        std::uint64_t hash = n * 0x9e3779b97f4a7c15ull;
        if (n >= 8)
        {
            for (std::size_t i = 0; i + 8 < n; i += 8)
            {
                hash = MixBits(hash ^ load64(i));
            }
            hash ^= load64(n - 8);
        }
        else if (n >= 4)
        {
            hash ^= load32(0) | load32(n - 4) << 32;
        }
        else if (n > 0)
        {
            const auto byte = [&](std::size_t at)
            { return std::uint64_t{static_cast<unsigned char>(text[at])}; };
            hash ^= byte(0) | byte(n / 2) << 8 | byte(n - 1) << 16;
        }
        return MixBits(hash);
    }

    static bool SameBytes(std::string_view a, std::string_view b) noexcept
    {
        return a.size() == b.size() &&
               (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
    }

    // The bits two values share exactly when AppendKey makes them the same key.
    static std::uint64_t KeyBits(const Vector &key, std::size_t row) noexcept
    {
        if (key.Physical() == PhysicalType::kInteger)
        {
            return static_cast<std::uint64_t>(key.GetInteger(row));
        }
        const double value = key.GetFloat(row);
        return std::bit_cast<std::uint64_t>(value == 0 ? 0.0 : value);
    }

    // Sets row_groups_ for rows 0 to `rows` - 1, adding groups as new values appear.
    void FindGroups(const Vector &key, std::size_t rows)
    {
        const bool strings = key.Physical() == PhysicalType::kString;
        for (std::size_t row = 0; row < rows; ++row)
        {
            if (key.IsNull(row))
            {
                if (!null_group_)
                {
                    null_group_ = NewGroup(key, row);
                }
                row_groups_[row] = *null_group_;
                continue;
            }
            const std::uint64_t bits = strings ? 0 : KeyBits(key, row);
            const std::uint64_t hash = strings ? HashBytes(key.GetString(row)) : MixBits(bits);
            if (2 * (one_key_count_ + 1) > one_key_.size())
            {
                GrowOneKey();
            }
            const std::size_t mask = one_key_.size() - 1;
            std::size_t i = static_cast<std::size_t>(hash) & mask;
            while (true)
            {
                OneKeySlot &slot = one_key_[i];
                if (slot.group == 0)
                {
                    slot = {hash, NewGroup(key, row) + 1};
                    ++one_key_count_;
                    row_groups_[row] = slot.group - 1;
                    break;
                }
                if (slot.hash == hash &&
                    (strings ? SameBytes(groups_.columns[0].GetString(slot.group - 1),
                                         key.GetString(row))
                             : !groups_.columns[0].IsNull(slot.group - 1) &&
                                   KeyBits(groups_.columns[0], slot.group - 1) == bits))
                {
                    row_groups_[row] = slot.group - 1;
                    break;
                }
                i = (i + 1) & mask;
            }
        }
    }

    std::uint32_t NewGroup(const Vector &key, std::size_t row)
    {
        const auto group = static_cast<std::uint32_t>(AddGroup());
        groups_.columns[0].AppendRow(key, row);
        ++groups_.size;
        return group;
    }

    void GrowOneKey()
    {
        std::vector<OneKeySlot> old = std::move(one_key_);
        one_key_.assign(std::max<std::size_t>(64, old.size() * 2), OneKeySlot{});
        const std::size_t mask = one_key_.size() - 1;
        for (const OneKeySlot &slot : old)
        {
            if (slot.group == 0)
            {
                continue;
            }
            std::size_t i = static_cast<std::size_t>(slot.hash) & mask;
            while (one_key_[i].group != 0)
            {
                i = (i + 1) & mask;
            }
            one_key_[i] = slot;
        }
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
            else if (track_prefixes_)
            {
                state.lows[group] = std::min(state.lows[group], state.sums[group]);
                state.highs[group] = std::max(state.highs[group], state.sums[group]);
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

    // The groups and their aggregates, into `result`: the group columns, then one per aggregate.
    // Its vectors and the ones swapped out of groups_ and the states are kept from run to run.
    Status Finish(DataChunk &result)
    {
        const std::size_t group_columns = groups_.columns.size();
        result.columns.resize(group_columns + states_.size());
        for (std::size_t c = 0; c < group_columns; ++c)
        {
            std::swap(result.columns[c], groups_.columns[c]);
        }
        result.size = group_count_;
        for (std::size_t a = 0; a < states_.size(); ++a)
        {
            State &state = states_[a];
            const BoundAggregate &aggregate = *state.aggregate;
            const LogicalType &type = aggregate.Type();
            Vector &column = result.columns[group_columns + a];
            if (aggregate.Aggregate() == AggregateKind::kMin ||
                aggregate.Aggregate() == AggregateKind::kMax)
            {
                std::swap(column, state.extreme);
                continue;
            }
            if (column.Type() == type)
            {
                column.Reset(group_count_);
            }
            else
            {
                column = Vector(type, group_count_);
            }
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
        }
        return Status::Ok();
    }

    const AggregatePlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    std::vector<LogicalType> group_types_; // the GROUP BY expressions' types
    DataChunk groups_;                     // one row per group: its group values
    // Kept between runs for their memory: the child's batches, the result, and what Consume
    // reads each batch's keys and arguments from.
    DataChunk input_;
    DataChunk result_;
    std::vector<const Vector *> keys_;
    std::vector<const Vector *> arguments_;
    std::vector<ExpressionEvaluator> group_exprs_;
    bool prepared_ = false;
    bool track_prefixes_ = false;           // a parallel scan's partial: State::lows and highs kept
    std::vector<std::uint32_t> row_groups_; // Consume's: each row's group
    std::vector<OneKeySlot> one_key_;       // FindGroups' table, a power of two of slots
    std::size_t one_key_count_ = 0;
    std::optional<std::uint32_t> null_group_; // the group of NULL, with one GROUP BY column
    std::vector<State> states_;
    std::unordered_map<std::string, std::size_t> group_of_; // with two or more GROUP BY columns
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
        matches_.SelectAll(rows.size());
        if (condition_ != nullptr)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *condition, condition_->Evaluate(pairs_));
            KeepTrue(*condition, matches_);
        }
        matches_.ForEach(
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
    std::vector<std::uint32_t> all_rows_;   // the candidates without keys: every right row
    Selection matches_ = Selection::All(0); // the pairs the condition keeps, its memory kept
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
    void OnlyCounted() noexcept override { counted_only_ = true; }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
        counted_ = 0;
        // Into kept chunks: a kept plan's runs reuse their memory.
        MAPSQL_RETURN_IF_ERROR(DrainInto(*child_, input_, batch_));
        DataChunk &input = input_;
        if (kind_ == PlanKind::kDelete)
        {
            return InitDelete(input);
        }
        // INSERT's input is the rows; UPDATE's and DELETE's start with the row ID.
        const bool has_id = kind_ != PlanKind::kInsert;
        const std::size_t first = has_id ? 1 : 0;
        std::vector<RowId> &ids = ids_;
        ids.clear();
        // Each row's values, in vectors kept from run to run.
        std::vector<std::vector<Value>> &rows = rows_;
        if (rows.size() < input.size)
        {
            rows.resize(input.size);
        }
        for (std::size_t row = 0; row < input.size; ++row)
        {
            std::vector<Value> &values = rows[row];
            values.clear();
            for (std::size_t c = first; c < input.columns.size(); ++c)
            {
                values.push_back(input.columns[c].GetValue(row));
            }
            if (has_id)
            {
                ids.emplace_back(static_cast<std::uint64_t>(input.columns[0].GetInteger(row)));
            }
            if (kind_ != PlanKind::kDelete && changes_ == nullptr)
            {
                MAPSQL_RETURN_IF_ERROR(table_.CheckRow(values));
            }
        }
        const std::span<const std::vector<Value>> new_rows(rows.data(), input.size);
        if (changes_ != nullptr)
        {
            MAPSQL_RETURN_IF_ERROR((*changes_)(kind_, table_, ids, new_rows, written_));
        }
        for (std::size_t i = 0; i < new_rows.size() && changes_ == nullptr; ++i)
        {
            switch (kind_)
            {
            case PlanKind::kInsert:
                MAPSQL_RETURN_IF_ERROR(table_.Insert(new_rows[i]).GetStatus());
                break;
            case PlanKind::kUpdate:
                MAPSQL_RETURN_IF_ERROR(table_.Update(ids[i], new_rows[i], written_).GetStatus());
                break;
            default:
                MAPSQL_RETURN_IF_ERROR(table_.Delete(ids[i]));
                break;
            }
        }
        if (counted_only_)
        {
            counted_ = input.size;
            return Status::Ok();
        }
        // The rows go out as they came (without the ID), for RETURNING.
        DataChunk output;
        if (ColumnsAre(input.columns, Types(), first))
        {
            output.columns.assign(
                std::make_move_iterator(input.columns.begin() + static_cast<std::ptrdiff_t>(first)),
                std::make_move_iterator(input.columns.end()));
            output.size = input.size;
        }
        else
        {
            output.Initialize(Types());
            for (const std::vector<Value> &values : new_rows)
            {
                output.AppendRow(values);
            }
        }
        emitter_.SwapIn(output);
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override
    {
        if (counted_only_)
        {
            // One batch of no columns, which says how many rows changed.
            if (counted_ == 0)
            {
                return false;
            }
            out.columns.clear();
            out.size = std::exchange(counted_, 0);
            return true;
        }
        return emitter_.Next(out);
    }

private:
    // DELETE: the IDs come from the first column, and the rest (the old rows, for RETURNING) go
    // out as they came, without a Value made for each.
    Status InitDelete(DataChunk &input)
    {
        std::vector<RowId> &ids = ids_;
        ids.clear();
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
        if (counted_only_)
        {
            counted_ = input.size;
            return Status::Ok();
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
        emitter_.SwapIn(output);
        return Status::Ok();
    }

    PlanKind kind_;
    Table &table_;
    OperatorPtr child_;
    const ChangeHandler *changes_;
    std::vector<std::uint32_t> written_; // UPDATE's SET columns
    RowEmitter emitter_;
    // Kept between runs of a kept plan, for their memory: the input and its batches, the row IDs
    // and the rows' values.
    DataChunk input_;
    DataChunk batch_;
    std::vector<RowId> ids_;
    std::vector<std::vector<Value>> rows_;
    bool counted_only_ = false; // OnlyCounted(): Next gives the count, not the rows
    std::size_t counted_ = 0;   // the rows changed, for Next to give once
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
               const ChangeHandler *changes, bool only_counted)
{
    MAPSQL_ASSIGN_OR_RETURN(OperatorPtr root, BuildOperator(plan, context, changes));
    if (only_counted)
    {
        root->OnlyCounted();
    }
    return RunOperators(*root, consume);
}

Status RunOperators(PhysicalOperator &root, const BatchConsumer &consume)
{
    DataChunk batch;
    return RunOperators(root, consume, batch);
}

Status RunOperators(PhysicalOperator &root, const BatchConsumer &consume, DataChunk &batch)
{
    MAPSQL_RETURN_IF_ERROR(root.Init());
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
