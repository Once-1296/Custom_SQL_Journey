#include "execution/executor.h"

#include "binder/type_rules.h"
#include "catalog/database.h"
#include "common/casting.h"
#include "common/checked_math.h"
#include "common/crypto.h"
#include "common/hot.h"
#include "common/int128.h"
#include "execution/cast.h"
#include "types/number.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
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

// Gives `out` a column of `size` NULLs for each of `input`'s columns, keeping the memory of the
// vectors `out` has when they are of the same types (a string's too, for the next batch).
void ShapeLike(const DataChunk &input, std::size_t size, DataChunk &out)
{
    bool same = out.columns.size() == input.columns.size();
    for (std::size_t c = 0; same && c < input.columns.size(); ++c)
    {
        same = out.columns[c].Type() == input.columns[c].Type();
    }
    if (!same)
    {
        out.columns.clear();
        for (const Vector &column : input.columns)
        {
            out.columns.emplace_back(column.Type());
        }
    }
    for (Vector &column : out.columns)
    {
        column.Reset(size);
    }
    out.size = size;
}

// Copies rows `rows` of `input` (in that order) into `out`, replacing its contents.
void Gather(const DataChunk &input, std::span<const std::uint32_t> rows, DataChunk &out)
{
    assert(&input != &out);
    ShapeLike(input, rows.size(), out);
    for (std::size_t c = 0; c < input.columns.size(); ++c)
    {
        const Vector &column = input.columns[c];
        Vector &copy = out.columns[c];
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            copy.CopyRow(column, rows[i], i);
        }
    }
}

// Copies rows `begin` to `end` (not included) of `input` into `out`, replacing its contents.
void GatherRange(const DataChunk &input, std::size_t begin, std::size_t end, DataChunk &out)
{
    assert(&input != &out);
    ShapeLike(input, end - begin, out);
    for (std::size_t c = 0; c < input.columns.size(); ++c)
    {
        const Vector &column = input.columns[c];
        Vector &copy = out.columns[c];
        for (std::size_t i = begin; i < end; ++i)
        {
            copy.CopyRow(column, i, i - begin);
        }
    }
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

// Gives `chunk` empty columns of `types`, keeping its vectors' memory when it has those already.
void PrepareChunk(DataChunk &chunk, std::span<const LogicalType> types)
{
    bool same = chunk.columns.size() == types.size();
    for (std::size_t c = 0; same && c < types.size(); ++c)
    {
        same = chunk.columns[c].Type() == types[c];
    }
    if (same)
    {
        chunk.Reset();
    }
    else
    {
        chunk.Initialize(types);
    }
}

inline constexpr std::uint32_t kNoRow = 0xFFFF'FFFF;

// Appends rows `rows` of `source` to `out`; kNoRow stands for a NULL.
void AppendRows(Vector &out, const Vector &source, std::span<const std::uint32_t> rows)
{
    const std::size_t at = out.Size();
    out.Resize(at + rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        if (rows[i] != kNoRow)
        {
            out.CopyRow(source, rows[i], at + i);
        }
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

// ----- Hashing keys (GROUP BY's one-column table and hash joins) -----------------------------

std::uint64_t MixKeyBits(std::uint64_t bits) noexcept
{
    bits ^= bits >> 33;
    bits *= 0xff51afd7ed558ccdull;
    bits ^= bits >> 33;
    return bits | 1; // never 0, so a hash can't look like an empty slot's
}

// A seed mixed into every key's hash, new in each process, so keys can't be chosen to share
// buckets and make a join or GROUP BY quadratic (security finding 15). Nothing's order depends
// on it: groups and join matches keep the order their rows came in.
std::uint64_t NewKeyHashSeed() noexcept
{
    std::array<std::uint8_t, 8> bytes{};
    std::uint64_t seed = 0;
    if (RandomBytes(bytes).IsOk())
    {
        std::memcpy(&seed, bytes.data(), sizeof seed);
    }
    else
    {
        seed = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
    }
    return MixKeyBits(seed ^ 0x9e3779b97f4a7c15ull);
}

const std::uint64_t key_hash_seed = NewKeyHashSeed();

// A hash of a string's bytes, eight at a time: group keys are mostly short, and calling the
// standard library's hash for each row cost a sixth of a GROUP BY. Always inlined: GCC 14 stopped
// inlining it into the GROUP BY's loop once hash joins called it too (+4% on a string GROUP BY).
MAPSQL_ALWAYS_INLINE std::uint64_t HashKeyBytes(std::string_view text) noexcept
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
    std::uint64_t hash = key_hash_seed ^ n * 0x9e3779b97f4a7c15ull;
    if (n >= 8)
    {
        for (std::size_t i = 0; i + 8 < n; i += 8)
        {
            hash = MixKeyBits(hash ^ load64(i));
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
    return MixKeyBits(hash);
}

bool SameKeyBytes(std::string_view a, std::string_view b) noexcept
{
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

// The bits two values share exactly when AppendKey makes them the same key.
std::uint64_t KeyBits(const Vector &key, std::size_t row) noexcept
{
    if (key.Physical() == PhysicalType::kInteger)
    {
        return static_cast<std::uint64_t>(key.GetInteger(row));
    }
    const double value = key.GetFloat(row);
    return std::bit_cast<std::uint64_t>(value == 0 ? 0.0 : value);
}

// The hash a hash join gives a one-column key (JoinOperator::HashOf).
std::uint64_t OneKeyHash(const Vector &key, std::size_t row) noexcept
{
    return MixKeyBits(key_hash_seed ^
                      (key.Physical() == PhysicalType::kString ? HashKeyBytes(key.GetString(row))
                                                               : KeyBits(key, row)));
}

// What a hash join with a one-column key tells the scans that feed its probe side, once its
// table is built: a bit for each hash of its build rows' keys (from bits the table's buckets
// don't use). A probe row whose key's bit is clear can't find a match, so a scan that reads it
// drops it at once (and an aggregate or join between them has less to do: TPC-H Q2, Q17 and Q20
// aggregate a whole table to join a few of its groups).
} // namespace

struct KeyFilter
{
    std::vector<std::uint64_t> bits;
    std::uint64_t mask = 0; // the number of bits - 1

    bool MayHave(std::uint64_t hash) const noexcept
    {
        const std::uint64_t bit = (hash >> 20) & mask;
        return ((bits[bit >> 6] >> (bit & 63)) & 1) != 0;
    }
};

namespace
{

// A key filter on one of a scan's columns, and how often it has passed rows.
struct ScanKeyFilter
{
    std::size_t column = 0;
    const KeyFilter *filter = nullptr;
    std::uint64_t seen = 0;
    std::uint64_t passed = 0;
    bool off = false; // it passed nearly every row, so it isn't checked any more this run
};

// Whether the statement may go on (Database::CheckRunning). The executor asks where the work
// grows with the data: at each row group a scan reads (a filter may keep no row of it, so the
// operators above get nothing to ask about), each batch a join makes (joins multiply rows), and
// each chunk a parallel scan's worker takes. So an interrupt or a time limit stops a statement
// within a row group or a batch.
Status StillRunning(const ExecutionContext &context)
{
    const Database *database = context.GetDatabase();
    return database != nullptr ? database->CheckRunning() : Status::Ok();
}

// Reads a table one row group at a time, applying its pushed-down filters to each batch; or,
// with an index (ScanPlan::Access), only the rows the index finds, or only the row groups a zone
// map doesn't rule out. Either way every filter is checked on every row read.
// Whether evaluating `expr` touches nothing but its own evaluator, its input batch and the
// statement's parameters, so that a worker thread may evaluate it: no subquery and no routine
// call. The built-in scalar functions (execution/functions.h) are kernels of their arguments
// alone, so they may.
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
    case BoundExprKind::kFunction:
        break;
    case BoundExprKind::kColumnRef:
        if (cast<BoundColumnRef>(&expr)->Depth() != 0)
        {
            return false; // an enclosing query's value
        }
        break;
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
        skip_rest_ = false;
        for (ScanKeyFilter &key : key_filters_)
        {
            key.seen = key.passed = 0;
            key.off = false;
        }
        if (found_)
        {
            spare_ids_ = std::move(*found_); // its memory serves the next run
            found_.reset();
        }
        next_found_ = 0;
        found_batch_ = kFoundBatch;
        lazy_on_ = false;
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
        std::vector<ScanKeyFilter> keys; // the scan's key filters, counted apart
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
        worker->keys = key_filters_;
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
        return KeepMatching(out, worker.filters, worker.selection, worker.keys);
    }

    bool Reusable() const noexcept override { return true; }

    // Makes Next find no more rows: worker threads read them (RunInChunks).
    void SkipRest() noexcept { skip_rest_ = true; }

    // ----- For index joins (JoinOperator) -----

    const ScanPlan &Plan() const noexcept { return plan_; }

    // Appends to `ids` the rows whose key in `index` starts with `key` (a whole key for a hash
    // index), each value already of its column's type.
    static Status FindKey(TableIndex &index, const std::vector<Value> &key, std::vector<RowId> &ids)
    {
        if (auto *tree = dyn_cast<BTreeIndex>(&index))
        {
            return tree->FindInto(key, std::nullopt, std::nullopt, ids);
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::vector<RowId> found,
                                cast<HashTableIndex>(&index)->Find(key));
        ids.insert(ids.end(), found.begin(), found.end());
        return Status::Ok();
    }

    // Reads rows `ids` (at most a batch) into `out`, as the scan reads them, and applies its
    // filters; then Kept() tells which of the ids passed, `out` holding just those.
    Status ReadRows(std::span<const RowId> ids, DataChunk &out)
    {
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
                column.Reset(ids.size());
                for (std::size_t i = 0; i < ids.size(); ++i)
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
            MAPSQL_RETURN_IF_ERROR(
                plan_.GetTable().Store().GetInto(ids, stored_columns_, targets_));
        }
        out.size = ids.size();
        selection_.SelectAll(out.size);
        MAPSQL_ASSIGN_OR_RETURN(const bool any, KeepMatching(out));
        if (!any)
        {
            out.size = 0;
        }
        return Status::Ok();
    }
    const Selection &Kept() const noexcept { return selection_; }
    // Whether ReadRows may drop rows: filters, or key filters from hash joins above.
    bool MayDropRows() const noexcept
    {
        return !plan_.Filters().Get().empty() || !key_filters_.empty();
    }

    bool AddKeyFilter(ColumnBinding binding, const KeyFilter *filter) override
    {
        const std::vector<ColumnBinding> &layout = Layout();
        const auto found = std::find(layout.begin(), layout.end(), binding);
        if (found == layout.end())
        {
            return false;
        }
        key_filters_.push_back({static_cast<std::size_t>(found - layout.begin()), filter});
        return true;
    }

    Result<bool> Next(DataChunk &out) override
    {
        if (skip_rest_)
        {
            return false;
        }
        TableStore &store = plan_.GetTable().Store();
        if (found_)
        {
            while (next_found_ < found_->size() || (lazy_on_ && lazy_->more))
            {
                if (next_found_ >= found_->size())
                {
                    MAPSQL_RETURN_IF_ERROR(FetchMore()); // a lazy scan's next rows
                    if (found_->empty())
                    {
                        return false;
                    }
                }
                const std::size_t count = std::min(found_batch_, found_->size() - next_found_);
                // In index order under a top-N: the LIMIT's rows and one more first (the sort
                // may need no more), then twice as many each time it asks again.
                found_batch_ = std::min(kFoundBatch, found_batch_ * 2);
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
            MAPSQL_RETURN_IF_ERROR(StillRunning(context_));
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
    Result<bool> KeepMatching(DataChunk &out)
    {
        return KeepMatching(out, filters_, selection_, key_filters_);
    }
    // The scan's filters, then its key filters (whose counts only the connection's thread
    // keeps: workers read them as they were when the run started).
    static Result<bool> KeepMatching(DataChunk &out, std::vector<ExpressionEvaluator> &filters,
                                     Selection &rows, std::span<ScanKeyFilter> keys)
    {
        if (filters.empty() && keys.empty())
        {
            return true;
        }
        rows.SelectAll(out.size);
        for (ExpressionEvaluator &filter : filters)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *condition, filter.Evaluate(out, rows));
            KeepTrue(*condition, rows);
        }
        for (ScanKeyFilter &key : keys)
        {
            if (key.off)
            {
                continue;
            }
            const Vector &values = out.columns[key.column];
            const std::size_t before = rows.Count();
            rows.KeepIf(
                [&](std::size_t row)
                { return !values.IsNull(row) && key.filter->MayHave(OneKeyHash(values, row)); });
            key.seen += before;
            key.passed += rows.Count();
            // A filter that passes nine rows in ten costs more than it saves.
            key.off = key.seen >= 65536 && key.passed * 10 > key.seen * 9;
        }
        if (rows.Count() == 0)
        {
            return false;
        }
        if (!rows.IsAll())
        {
            out.KeepRows(rows.List());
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

    // A scan in index order under a top-N finds its rows a batch at a time (BTreeIndex::FindSome)
    // instead of all at once: a tag with 100,000 posts read for its latest 20.
    struct Lazy
    {
        BTreeIndex *tree = nullptr;
        std::optional<KeyBound> low;
        std::optional<KeyBound> high;
        bool backward = false;
        std::string resume;
        bool more = true;
    };

    // The next found_batch_ rows of a lazy scan, in place of those read.
    Status FetchMore()
    {
        Lazy &lazy = *lazy_;
        found_->clear();
        next_found_ = 0;
        MAPSQL_ASSIGN_OR_RETURN(lazy.more,
                                lazy.tree->FindSome(equal_, lazy.low, lazy.high, lazy.backward,
                                                    found_batch_, *found_, lazy.resume));
        return Status::Ok();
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
            // In order under a top-N: the LIMIT's rows and one more now, more when asked.
            if (BTreeIndex *tree = access.order != IndexOrder::kRowId && access.first_rows > 0
                                       ? dyn_cast<BTreeIndex>(access.index)
                                       : nullptr)
            {
                if (lazy_ == nullptr)
                {
                    lazy_ = std::make_unique<Lazy>();
                }
                lazy_->tree = tree;
                lazy_->low = std::move(low);
                lazy_->high = std::move(high);
                lazy_->backward = access.order == IndexOrder::kBackward;
                lazy_->resume.clear();
                lazy_->more = true;
                lazy_on_ = true;
                found_batch_ = static_cast<std::size_t>(
                    std::min<std::uint64_t>(access.first_rows + 1, kFoundBatch));
                found_.emplace(std::move(ids));
                return FetchMore();
            }
            MAPSQL_RETURN_IF_ERROR(find(low, high));
        }
        switch (access.order)
        {
        case IndexOrder::kRowId: // as a full scan would give them
            std::sort(ids.begin(), ids.end());
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            break;
        case IndexOrder::kForward: // one range of a B+tree: in key order, each row once
            break;
        case IndexOrder::kBackward:
            std::reverse(ids.begin(), ids.end());
            break;
        }
        if (access.order != IndexOrder::kRowId && access.first_rows > 0)
        {
            found_batch_ = static_cast<std::size_t>(
                std::min<std::uint64_t>(access.first_rows + 1, kFoundBatch));
        }
        found_.emplace(std::move(ids));
        return Status::Ok();
    }

    const ScanPlan &plan_;
    ExecutionContext &context_;
    std::vector<std::uint32_t> stored_columns_;
    std::vector<ExpressionEvaluator> filters_;
    Selection selection_ = Selection::All(0); // what the filters keep, its memory kept
    std::uint32_t group_ = 0;
    bool skip_rest_ = false;
    std::vector<ScanKeyFilter> key_filters_; // from the hash joins this scan's rows probe
    std::vector<Vector *> targets_;          // the batch's vectors of the stored columns
    std::vector<RowId> row_ids_;
    CoveredGroups covered_;
    bool prepared_ = false;                   // stored_columns_ and filters_ are made
    std::optional<std::vector<RowId>> found_; // the rows an index found
    std::vector<RowId> spare_ids_;            // found_'s memory between runs
    std::vector<Value> equal_;                // an index access's key values, kept for the same
    std::size_t next_found_ = 0;
    std::size_t found_batch_ = kFoundBatch; // how many of them the next batch reads
    const ZoneMapIndex *zone_map_ = nullptr;
    std::vector<Zone> zones_;
    bool lazy_on_ = false;       // this run's rows come a batch at a time, from lazy_
    std::unique_ptr<Lazy> lazy_; // made once, kept for later runs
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
    PhysicalOperator *Input() noexcept override { return child_.get(); }
    bool AddKeyFilter(ColumnBinding binding, const KeyFilter *filter) override
    {
        return child_->AddKeyFilter(binding, filter);
    }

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
    PhysicalOperator *Input() noexcept override { return child_.get(); }
    // On through a column that is its input's column as it is.
    bool AddKeyFilter(ColumnBinding binding, const KeyFilter *filter) override
    {
        const std::vector<ColumnBinding> &layout = Layout();
        const auto found = std::find(layout.begin(), layout.end(), binding);
        if (found == layout.end())
        {
            return false;
        }
        const auto *ref = dyn_cast<BoundColumnRef>(
            &plan_.Exprs()[static_cast<std::size_t>(found - layout.begin())]);
        return ref != nullptr && ref->Depth() == 0 && child_->AddKeyFilter(ref->Binding(), filter);
    }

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
        // A column of the input that comes out once, as it is, is swapped into `out` (the
        // input gets the vector `out` had, and its memory, for the next batch); the rest is
        // copied into the vectors `out` already has, which keeps their memory from batch to
        // batch and from run to run.
        out.columns.resize(exprs_.size());
        results_.resize(exprs_.size());
        uses_.assign(input_.columns.size(), 0);
        for (std::size_t i = 0; i < exprs_.size(); ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(results_[i], exprs_[i].Evaluate(input_));
            if (const std::size_t at = InputColumn(results_[i]); at < input_.columns.size())
            {
                ++uses_[at];
            }
        }
        for (std::size_t i = 0; i < exprs_.size(); ++i)
        {
            const std::size_t at = InputColumn(results_[i]);
            if (at < input_.columns.size() && uses_[at] == 1)
            {
                // What the input gets back must be a vector of its column's type.
                if (out.columns[i].Type() != input_.columns[at].Type())
                {
                    out.columns[i] = Vector(input_.columns[at].Type());
                }
                out.columns[i].Swap(input_.columns[at]);
            }
            else
            {
                out.columns[i] = *results_[i];
            }
        }
        out.size = input_.size;
        return true;
    }

private:
    // Which of the input's columns `column` is, or past the last if it is none of them.
    std::size_t InputColumn(const Vector *column) const noexcept
    {
        const Vector *first = input_.columns.data();
        return column >= first && column < first + input_.columns.size()
                   ? static_cast<std::size_t>(column - first)
                   : input_.columns.size();
    }

    const ProjectPlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    std::vector<ExpressionEvaluator> exprs_;
    bool prepared_ = false;
    DataChunk input_;
    std::vector<const Vector *> results_; // per batch, each expression's
    std::vector<std::uint32_t> uses_;     // per batch, how many results are each input column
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
            if (skip_ == 0 && end == input_.size)
            {
                std::swap(out, input_); // the whole batch: its vectors change hands
                return true;
            }
            GatherRange(input_, static_cast<std::size_t>(skip_), end, out);
            skip_ = 0;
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

// For SortOperator's parallel top-N; described where they are declared again below.
ScanOperator *ParallelLeaf(const LogicalPlan &plan, PhysicalOperator &op,
                           ExecutionContext &context);
Result<bool> RunInChunks(const LogicalPlan &plan, PhysicalOperator &op, ScanOperator &scan,
                         ExecutionContext &context,
                         const std::function<Status(std::size_t, DataChunk &)> &consume);
std::size_t ChunkSlots(const ScanOperator &scan);

class SortOperator final : public PhysicalOperator
{
public:
    SortOperator(const SortPlan &plan, OperatorPtr child, ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), child_(std::move(child)),
          context_(context)
    {
    }

    bool Reusable() const noexcept override { return child_->Reusable(); }

    // Under a LIMIT: only the first `count` rows (the limit and the offset) are wanted, so the
    // sort keeps that many as it reads (a top-N) instead of sorting everything.
    void SetTopN(std::uint64_t count) noexcept { top_n_ = count; }

    Status Init() override
    {
        MAPSQL_RETURN_IF_ERROR(child_->Init());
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
        if (top_n_)
        {
            return InitTopN(static_cast<std::size_t>(std::min<std::uint64_t>(*top_n_, 1u << 20)));
        }
        MAPSQL_ASSIGN_OR_RETURN(DataChunk all, Drain(*child_));
        std::vector<const Vector *> keys;
        for (ExpressionEvaluator &evaluator : evaluators_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, evaluator.Evaluate(all));
            keys.push_back(values);
        }
        std::vector<std::uint32_t> order = Identity(all.size);
        std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b)
                         { return Before(keys, a, keys, b) < 0; });
        emitter_.Reset(std::move(all), std::move(order));
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override { return emitter_.Next(out); }

private:
    // Orders row `a` of keys `x` against row `b` of keys `y`: negative if it comes first.
    // Only the first `keys` keys, when given.
    int Before(const std::vector<const Vector *> &x, std::size_t a,
               const std::vector<const Vector *> &y, std::size_t b,
               std::size_t keys = static_cast<std::size_t>(-1)) const noexcept
    {
        for (std::size_t k = 0; k < std::min(keys, x.size()); ++k)
        {
            const SortKey &key = plan_.Keys()[k];
            const bool a_null = x[k]->IsNull(a);
            const bool b_null = y[k]->IsNull(b);
            if (a_null || b_null)
            {
                if (a_null && b_null)
                {
                    continue;
                }
                return a_null == key.nulls_first ? -1 : 1;
            }
            const int order = CompareRows(*x[k], a, *y[k], b);
            if (order != 0)
            {
                return key.descending ? -order : order;
            }
        }
        return 0;
    }

    // A top-N's rows kept so far, with their sort keys: the operator's own, or (in a parallel
    // run) one chunk's. Their memory serves the next run.
    struct TopNRows
    {
        DataChunk kept;
        std::vector<Vector> keys;
        std::vector<const Vector *> key_pointers;
        std::optional<std::size_t> last; // the last row kept, once `count` are
        // Cut's copies, a batch's rows taken, and (for a chunk) its key evaluators and keys.
        DataChunk cut_rows;
        std::vector<Vector> cut_keys;
        std::vector<std::uint32_t> order;
        std::vector<std::uint32_t> taken;
        std::vector<ExpressionEvaluator> evaluators;
        std::vector<const Vector *> batch_keys;
    };

    // Keeps the first `count` rows in the sort's order (ties in input order, as the full sort
    // has them) while reading: a batch's row that doesn't come before the last of those kept is
    // dropped at once; when twice `count` are kept, the kept rows are sorted and cut to `count`.
    // An input already in order on the first keys (SortPlan::SortedPrefix) is read only until
    // a row comes after the last kept on those keys: every row after it does too. An input in no
    // order that a parallel scan reads (ParallelLeaf) is read by worker threads, each chunk of
    // row groups keeping its own first `count`, merged in chunk order (so in input order) and
    // cut once more.
    Status InitTopN(std::size_t count)
    {
        const std::size_t prefix = plan_.SortedPrefix();
        StartTopN(top_);
        if (count > 0 && prefix == 0)
        {
            if (ScanOperator *scan = SplittableScan())
            {
                MAPSQL_ASSIGN_OR_RETURN(const bool done, RunTopNParallel(*scan, count));
                if (done)
                {
                    Cut(top_, count, false);
                    emitter_.SwapIn(top_.kept);
                    return Status::Ok();
                }
                // A worker met an error: run on this thread, which reports it as a one-thread
                // scan always has.
                MAPSQL_RETURN_IF_ERROR(child_->Init());
                for (ExpressionEvaluator &evaluator : evaluators_)
                {
                    evaluator.Reset();
                }
                StartTopN(top_);
            }
        }
        std::vector<const Vector *> &keys = batch_keys_;
        while (count > 0)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool more, child_->Next(batch_));
            if (!more)
            {
                break;
            }
            keys.clear();
            for (ExpressionEvaluator &evaluator : evaluators_)
            {
                MAPSQL_ASSIGN_OR_RETURN(const Vector *values, evaluator.Evaluate(batch_));
                keys.push_back(values);
            }
            if (Take(top_, batch_, keys, count, prefix))
            {
                break;
            }
        }
        Cut(top_, count, false);
        emitter_.SwapIn(top_.kept);
        return Status::Ok();
    }

    // The scan a top-N's worker threads can split: its keys must work out on any thread.
    ScanOperator *SplittableScan()
    {
        for (const SortKey &key : plan_.Keys())
        {
            if (!RunsOnAnyThread(*key.expr))
            {
                return nullptr;
            }
        }
        return ParallelLeaf(*plan_.Children()[0], *child_, context_);
    }

    // True when the chunks' rows are merged into top_; false when a worker met an error.
    Result<bool> RunTopNParallel(ScanOperator &scan, std::size_t count)
    {
        const std::size_t chunks = ChunkSlots(scan);
        if (chunk_rows_.size() < chunks)
        {
            chunk_rows_.resize(chunks);
        }
        for (std::size_t c = 0; c < chunks; ++c)
        {
            TopNRows &rows = chunk_rows_[c];
            StartTopN(rows);
            if (rows.evaluators.empty())
            {
                for (const SortKey &key : plan_.Keys())
                {
                    MAPSQL_ASSIGN_OR_RETURN(
                        ExpressionEvaluator evaluator,
                        ExpressionEvaluator::Create(*key.expr, child_->Layout(), context_));
                    rows.evaluators.push_back(std::move(evaluator));
                }
            }
            for (ExpressionEvaluator &evaluator : rows.evaluators)
            {
                evaluator.Reset();
            }
        }
        MAPSQL_ASSIGN_OR_RETURN(
            const bool done, RunInChunks(*plan_.Children()[0], *child_, scan, context_,
                                         [&](std::size_t chunk, DataChunk &batch) -> Status
                                         {
                                             TopNRows &rows = chunk_rows_[chunk];
                                             rows.batch_keys.clear();
                                             for (ExpressionEvaluator &evaluator : rows.evaluators)
                                             {
                                                 MAPSQL_ASSIGN_OR_RETURN(const Vector *values,
                                                                         evaluator.Evaluate(batch));
                                                 rows.batch_keys.push_back(values);
                                             }
                                             Take(rows, batch, rows.batch_keys, count, 0);
                                             return Status::Ok();
                                         }));
        if (!done)
        {
            return false;
        }
        // Each chunk's rows, in chunk order: among equal keys the earlier row stays first.
        for (std::size_t c = 0; c < chunks; ++c)
        {
            Take(top_, chunk_rows_[c].kept, chunk_rows_[c].key_pointers, count, 0);
        }
        return true;
    }

    // Readies `rows` for a run.
    void StartTopN(TopNRows &rows)
    {
        PrepareChunk(rows.kept, child_->Types());
        if (rows.keys.empty()) // made once; their memory serves every run
        {
            for (const SortKey &key : plan_.Keys())
            {
                rows.keys.emplace_back(key.expr->Type());
                rows.cut_keys.emplace_back(key.expr->Type());
            }
        }
        for (Vector &column : rows.keys)
        {
            column.Reset(0);
        }
        rows.key_pointers.clear();
        for (const Vector &column : rows.keys)
        {
            rows.key_pointers.push_back(&column);
        }
        rows.last.reset();
    }

    // Keeps the rows of `batch` (with sort keys `keys`) that come before the last one kept.
    // True when the input is in order on the first `prefix` keys and the batch's last row comes
    // after the last kept on them: no row after it can be kept.
    bool Take(TopNRows &rows, const DataChunk &batch, const std::vector<const Vector *> &keys,
              std::size_t count, std::size_t prefix)
    {
        std::vector<std::uint32_t> &taken = rows.taken;
        taken.clear();
        for (std::size_t row = 0; row < batch.size; ++row)
        {
            if (!rows.last || Before(keys, row, rows.key_pointers, *rows.last) < 0)
            {
                taken.push_back(static_cast<std::uint32_t>(row));
            }
        }
        if (!taken.empty())
        {
            for (std::size_t c = 0; c < rows.kept.columns.size(); ++c)
            {
                AppendRows(rows.kept.columns[c], batch.columns[c], taken);
            }
            for (std::size_t k = 0; k < rows.keys.size(); ++k)
            {
                AppendRows(rows.keys[k], *keys[k], taken);
            }
            rows.kept.size += taken.size();
            if (rows.kept.size >= 2 * count || (!rows.last && rows.kept.size >= count) ||
                (prefix > 0 && rows.kept.size >= count))
            {
                Cut(rows, count);
                rows.last = rows.kept.size - 1;
            }
        }
        // The batch's last row is the furthest on the ordered keys of all read so far.
        return prefix > 0 && rows.last && batch.size > 0 &&
               Before(keys, batch.size - 1, rows.key_pointers, *rows.last, prefix) > 0;
    }

    // Sorts the kept rows (stably: they are in input order) and keeps the first `count`, and
    // their keys unless `with_keys` is false (the last cut).
    void Cut(TopNRows &rows, std::size_t count, bool with_keys = true)
    {
        std::vector<std::uint32_t> &order = rows.order;
        order.resize(rows.kept.size);
        for (std::size_t i = 0; i < order.size(); ++i)
        {
            order[i] = static_cast<std::uint32_t>(i);
        }
        const auto first = [&](std::uint32_t a, std::uint32_t b)
        {
            const int by_keys = Before(rows.key_pointers, a, rows.key_pointers, b);
            return by_keys != 0 ? by_keys < 0 : a < b;
        };
        const std::size_t keep = std::min(count, order.size());
        std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(keep),
                          order.end(), first);
        order.resize(keep);
        bool in_place = true; // the rows to keep are the first ones, in order (an ordered input)
        for (std::size_t i = 0; i < keep && in_place; ++i)
        {
            in_place = order[i] == i;
        }
        if (in_place)
        {
            rows.kept.size = keep;
            for (Vector &column : rows.kept.columns)
            {
                column.Resize(keep);
            }
            for (Vector &column : rows.keys)
            {
                column.Resize(with_keys ? keep : 0);
            }
            return;
        }
        Gather(rows.kept, order, rows.cut_rows);
        std::swap(rows.kept, rows.cut_rows);
        if (!with_keys)
        {
            return;
        }
        for (std::size_t k = 0; k < rows.keys.size(); ++k)
        {
            Vector &cut = rows.cut_keys[k];
            cut.Reset(keep);
            for (std::size_t i = 0; i < keep; ++i)
            {
                cut.CopyRow(rows.keys[k], order[i], i);
            }
            cut.Swap(rows.keys[k]);
        }
    }

    const SortPlan &plan_;
    OperatorPtr child_;
    ExecutionContext &context_;
    std::vector<ExpressionEvaluator> evaluators_;
    bool prepared_ = false;
    RowEmitter emitter_;
    std::optional<std::uint64_t> top_n_;
    // A top-N's kept rows, each chunk's in a parallel run, and its batches and their keys.
    TopNRows top_;
    std::vector<TopNRows> chunk_rows_;
    std::vector<const Vector *> batch_keys_;
    DataChunk batch_;
};

// ----- Pipelines on worker threads (AggregateOperator's parallel runs) ------------------------

// Reads given row groups of a scan, for one worker thread: the leaf of its copy of a pipeline.
class GroupSource final : public PhysicalOperator
{
public:
    GroupSource(const ScanOperator &scan, ScanOperator::Worker &worker)
        : PhysicalOperator(scan.Layout(), scan.Types()), scan_(scan), worker_(worker)
    {
    }

    // The row groups the next run reads: `begin` to `end` (not included).
    void SetGroups(std::size_t begin, std::size_t end) noexcept
    {
        begin_ = begin;
        end_ = end;
    }

    Status Init() override
    {
        next_ = begin_;
        return Status::Ok();
    }

    Result<bool> Next(DataChunk &out) override
    {
        while (next_ < end_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const bool any,
                                    scan_.ReadGroup(static_cast<std::uint32_t>(next_++), worker_));
            if (any)
            {
                std::swap(out, worker_.batch);
                return true;
            }
        }
        return false;
    }

private:
    const ScanOperator &scan_;
    ScanOperator::Worker &worker_;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
    std::size_t next_ = 0;
};

// Whether a JoinOperator, initialized, can probe its table from several threads at once, and
// a worker thread's copy of a pipeline of filters, projections and such joins (`plan`, run by
// the operators `main`) that reads its scan's rows from `source`. Defined after JoinOperator.
bool ProbesInParallel(PhysicalOperator &join);
Result<OperatorPtr> WorkerPipeline(const LogicalPlan &plan, PhysicalOperator &main,
                                   ScanOperator::Worker &worker, GroupSource *&source,
                                   ExecutionContext &context);
bool JoinBuildsLeft(const PhysicalOperator &join);

// Row groups go to worker threads this many at a time: a chunk.
inline constexpr std::size_t kChunkGroups = 8;

// The scan at the bottom of a pipeline (`plan`, run by the initialized operators `op`) that
// worker threads can split: a full scan of many row groups, outside a writing transaction, of a
// table whose layout gains from threads, below filters, projections and hash joins probing with
// its rows whose expressions all run on any thread. Null if there is none.
ScanOperator *ParallelLeaf(const LogicalPlan &plan, PhysicalOperator &op,
                           ExecutionContext &context);

// Runs a copy of the pipeline on each of several threads, each copy reading the leaf scan's
// row groups a chunk at a time: consume(chunk, batch) gets each batch a copy hands on, on the
// thread that ran it. False if a worker met an error: the caller then does the work on one
// thread, which reports it as a one-thread run always has.
Result<bool> RunInChunks(const LogicalPlan &plan, PhysicalOperator &op, ScanOperator &scan,
                         ExecutionContext &context,
                         const std::function<Status(std::size_t, DataChunk &)> &consume);
std::size_t ChunkCount(const ScanOperator &scan);
std::size_t ChunkSlots(const ScanOperator &scan);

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

    // A filter on a group column that is an input column filters the input: a group's rows all
    // have its value.
    bool AddKeyFilter(ColumnBinding binding, const KeyFilter *filter) override
    {
        const std::vector<ColumnBinding> &layout = Layout();
        const std::size_t groups = plan_.Groups().size();
        const auto found =
            std::find(layout.begin(), layout.begin() + static_cast<long>(groups), binding);
        if (found == layout.begin() + static_cast<long>(groups))
        {
            return false;
        }
        const auto *ref = dyn_cast<BoundColumnRef>(
            &plan_.Groups()[static_cast<std::size_t>(found - layout.begin())]);
        return ref != nullptr && ref->Depth() == 0 && child_->AddKeyFilter(ref->Binding(), filter);
    }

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
                state.wide = (aggregate.Aggregate() == AggregateKind::kSum ||
                              aggregate.Aggregate() == AggregateKind::kAvg) &&
                             aggregate.Child(0).Type().Id() == TypeId::kDecimal;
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
            state.sum_highs.clear();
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
        // DECIMAL sums and averages are added in 128 bits, which no sum of 64-bit values can
        // overflow: sums holds the low word, sum_highs the high one.
        bool wide = false;
        std::vector<std::int64_t> sum_highs;
    };

    static Int128 WideSum(const State &state, std::size_t group) noexcept
    {
        return Int128::FromWords(static_cast<std::uint64_t>(state.sum_highs[group]),
                                 static_cast<std::uint64_t>(state.sums[group]));
    }

    static void SetWideSum(State &state, std::size_t group, Int128 sum) noexcept
    {
        state.sum_highs[group] = static_cast<std::int64_t>(sum.High());
        state.sums[group] = static_cast<std::int64_t>(sum.Low());
    }

    // Adds a 64-bit value to a 128-bit sum: fewer than 2^63 of them can't overflow it.
    static void AddToWideSum(State &state, std::size_t group, std::int64_t value) noexcept
    {
        const auto low = static_cast<std::uint64_t>(state.sums[group]);
        const std::uint64_t sum = low + static_cast<std::uint64_t>(value);
        state.sum_highs[group] += (value < 0 ? -1 : 0) + (sum < low ? 1 : 0);
        state.sums[group] = static_cast<std::int64_t>(sum);
    }

    // Adds a wide DECIMAL's value, which can overflow.
    Status AddWideValue(State &state, std::size_t group, const Vector &values, std::size_t row)
    {
        if (values.Physical() != PhysicalType::kString)
        {
            AddToWideSum(state, group, values.GetInteger(row));
            return Status::Ok();
        }
        Int128 sum;
        if (!Int128::Add(WideSum(state, group), Int128::Decode(values.GetString(row)), sum))
        {
            return OutOfRangeError(state.aggregate->ToString(), state.aggregate->Type());
        }
        SetWideSum(state, group, sum);
        return Status::Ok();
    }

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
    ScanOperator *SplittableScan()
    {
        // The cheapest tests first: most aggregates, counts through an index among them, stop at
        // the first or second.
        if (!totals_arguments_.empty()) // whole row groups come from their totals instead
        {
            return nullptr;
        }
        if (!std::all_of(plan_.Groups().Get().begin(), plan_.Groups().Get().end(),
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
        return ParallelLeaf(*plan_.Children()[0], *child_, context_);
    }

    // True when the workers' partials are merged in; false when one met an error.
    Result<bool> RunParallel(ScanOperator &scan)
    {
        const std::size_t chunks = ChunkSlots(scan);
        std::vector<std::unique_ptr<AggregateOperator>> partials;
        for (std::size_t c = 0; c < chunks; ++c)
        {
            auto partial = std::make_unique<AggregateOperator>(plan_, nullptr, context_);
            MAPSQL_RETURN_IF_ERROR(partial->PrepareFor(child_->Layout()));
            partial->ResetRun();
            partial->track_prefixes_ = true;
            partials.push_back(std::move(partial));
        }
        MAPSQL_ASSIGN_OR_RETURN(
            const bool done,
            RunInChunks(
                *plan_.Children()[0], *child_, scan, context_,
                [&](std::size_t chunk, DataChunk &batch)
                { return partials[chunk]->Consume(batch, partials[chunk]->group_exprs_); }));
        if (!done)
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
                if (into.wide)
                {
                    Int128 sum;
                    if (!Int128::Add(WideSum(into, to), WideSum(from, g), sum))
                    {
                        return false;
                    }
                    SetWideSum(into, to, sum);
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
                if (state.wide)
                {
                    if (t.values > 0)
                    {
                        AddToWideSum(state, 0, t.sum);
                    }
                    state.counts[0] += static_cast<std::int64_t>(t.values);
                    break;
                }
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
            if (state.wide)
            {
                state.sum_highs.push_back(0);
            }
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
            const std::uint64_t hash =
                strings ? HashKeyBytes(key.GetString(row)) : MixKeyBits(key_hash_seed ^ bits);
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
                    (strings ? SameKeyBytes(groups_.columns[0].GetString(slot.group - 1),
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
            if (state.wide)
            {
                MAPSQL_RETURN_IF_ERROR(AddWideValue(state, group, *values, row));
            }
            else if (floats)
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
            if (state.wide)
            {
                return AddWideValue(state, group, *values, row);
            }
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
                    else if (state.wide)
                    {
                        const Int128 sum = WideSum(state, g);
                        if (!sum.HasAtMostDigits(type.Precision()))
                        {
                            return OutOfRangeError(aggregate.ToString(), type);
                        }
                        column.SetString(g, sum.Encode());
                    }
                    else
                    {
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
                        // sum × 10^(scale - the values' scale) / count, rounded.
                        const int shift = type.Scale() - aggregate.Child(0).Type().Scale();
                        Int128 average;
                        if (!Int128::Multiply(WideSum(state, g), Int128::PowerOfTen(shift),
                                              average) ||
                            !Int128::DivideRounded(average, count, average) ||
                            !average.HasAtMostDigits(type.Precision()))
                        {
                            return OutOfRangeError(aggregate.ToString(), type);
                        }
                        if (column.Physical() == PhysicalType::kString)
                        {
                            column.SetString(g, average.Encode());
                        }
                        else
                        {
                            column.SetInteger(g, average.ToInt64());
                        }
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

// Joins two inputs. One side, the build side (the right one, unless the plan says to hash the
// left), is read into memory first. When the condition has equalities between an expression of
// each side, its rows go into a hash table on those keys and each row of the other side, the
// probe side, is paired only with the rows of its key (a hash join); otherwise with every build
// row (a nested-loop join). The rest of the condition then decides which pairs match, so NULL
// keys (which match nothing) and the other parts of the condition work alike.
//
// The probe rows are joined a batch at a time: their candidate pairs are listed, up to a batch
// of them, then the condition runs once over all the pairs and the matches are copied out
// column by column. A semi join hands on each left row that matched once, an anti join each one
// that didn't, and outer joins the rows of their kept side that didn't match, padded with NULLs;
// what is decided for build rows comes out once the probe side is done.
// Whether `plan` reads, through projections and filters, a scan in index order that a top-N
// above stops early (planner/optimizer.h, "Index order").
bool FeedsTopN(const LogicalPlan &plan)
{
    const LogicalPlan *at = &plan;
    while (isa<ProjectPlan>(at) || isa<FilterPlan>(at))
    {
        at = &at->Child(0);
    }
    const auto *scan = dyn_cast<ScanPlan>(at);
    return scan != nullptr && scan->Access() && scan->Access()->order != IndexOrder::kRowId &&
           scan->Access()->first_rows > 0;
}

class JoinOperator final : public PhysicalOperator
{
public:
    JoinOperator(const JoinPlan &plan, OperatorPtr left, OperatorPtr right,
                 ExecutionContext &context)
        : PhysicalOperator(plan.Bindings(), plan.Types()), plan_(plan), context_(context),
          build_left_(plan.BuildLeft())
    {
        left_width_ = left->Types().size();
        probe_ = std::move(build_left_ ? right : left);
        build_ = std::move(build_left_ ? left : right);
        const JoinKind kind = plan.Join();
        const bool keeps_left = kind == JoinKind::kLeft || kind == JoinKind::kFull;
        const bool keeps_right = kind == JoinKind::kRight || kind == JoinKind::kFull;
        keep_probe_ = build_left_ ? keeps_right : keeps_left;
        keep_build_ = build_left_ ? keeps_left : keeps_right;
        const bool semi = kind == JoinKind::kSemi;
        const bool anti = kind == JoinKind::kAnti;
        pairs_out_ = !semi && !anti;
        semi_probe_ = semi && !build_left_;
        anti_probe_ = anti && !build_left_;
        semi_build_ = semi && build_left_;
        anti_build_ = anti && build_left_;
        pair_layout_ = probe_->Layout();
        pair_types_ = probe_->Types();
        for (std::size_t c = 0; c < build_->Layout().size(); ++c)
        {
            pair_layout_.push_back(build_->Layout()[c]);
            pair_types_.push_back(build_->Types()[c]);
        }
        hand_on_each_probe_batch_ = !build_left_ && FeedsTopN(plan.Child(0));
    }

    // A worker thread's copy, for AggregateOperator's parallel runs: it probes `main`'s table
    // (built, and only read now) with the rows of `probe`, a copy of main's probe side that
    // reads part of its input.
    JoinOperator(const JoinOperator &main, OperatorPtr probe)
        : PhysicalOperator(main.Layout(), main.Types()), plan_(main.plan_), context_(main.context_),
          build_left_(main.build_left_), left_width_(main.left_width_), probe_(std::move(probe)),
          pairs_out_(main.pairs_out_), keep_probe_(main.keep_probe_), keep_build_(main.keep_build_),
          semi_probe_(main.semi_probe_), anti_probe_(main.anti_probe_),
          semi_build_(main.semi_build_), anti_build_(main.anti_build_),
          pair_layout_(main.pair_layout_), pair_types_(main.pair_types_), table_(&main)
    {
    }

    // Each run reads the build side again and makes its table anew.
    bool Reusable() const noexcept override
    {
        return table_ == this && probe_->Reusable() && build_->Reusable();
    }
    PhysicalOperator *Input() noexcept override { return probe_.get(); }
    bool BuildsLeft() const noexcept { return build_left_; }

    // On to the side the column comes from. Removing rows there early removes the rows the
    // filter would remove from this join's output, and at most turns a match of an outer join
    // into a row padded with NULLs, which the filter (a NULL key matches nothing) removes too.
    bool AddKeyFilter(ColumnBinding binding, const KeyFilter *filter) override
    {
        const auto has = [&](const PhysicalOperator &side)
        {
            return std::find(side.Layout().begin(), side.Layout().end(), binding) !=
                   side.Layout().end();
        };
        const std::vector<ColumnBinding> &layout = Layout();
        if (table_ != this || std::find(layout.begin(), layout.end(), binding) == layout.end())
        {
            return false;
        }
        return has(*probe_) ? probe_->AddKeyFilter(binding, filter)
                            : build_->AddKeyFilter(binding, filter);
    }

    // Whether worker copies can probe this table at once: what each copy evaluates runs on
    // any thread. The copies record the build rows that match in this operator's marks; what
    // that decides (outer joins of the build side, semi and anti joins hashing the left) this
    // operator hands on once they are done (RunInChunks).
    bool ProbesInParallel() const
    {
        return table_ == this && lookup_ == nullptr &&
               (residual_ == nullptr || RunsOnAnyThread(*residual_)) &&
               std::all_of(probe_key_exprs_.begin(), probe_key_exprs_.end(),
                           [](const BoundExpr *key) { return RunsOnAnyThread(*key); });
    }

    Status Init() override
    {
        if (table_ != this)
        {
            return InitWorker();
        }
        probe_batch_.size = 0;
        probe_row_ = 0;
        decided_ = 0;
        row_started_ = false;
        probe_done_ = false;
        unmatched_ = 0;
        condition_.reset();
        residual_.reset();
        key_exprs_.clear();
        probe_key_exprs_.clear();
        probe_keys_.clear();
        build_keys_.clear();
        build_key_values_.clear();
        // The build side first, so that its keys can filter what the probe side reads.
        MAPSQL_RETURN_IF_ERROR(build_->Init());
        MAPSQL_ASSIGN_OR_RETURN(const bool lookups, PrepareLookups());
        looked_up_ = 0;
        if (lookups)
        {
            build_rows_.size = 0;
            build_matched_.clear();
            return probe_->Init();
        }
        MAPSQL_ASSIGN_OR_RETURN(const bool drained, DrainInParallel());
        if (!drained)
        {
            MAPSQL_RETURN_IF_ERROR(DrainInto(*build_, build_rows_, build_batch_));
        }
        build_matched_.assign(build_rows_.size, 0);
        if (plan_.Condition() != nullptr)
        {
            MAPSQL_RETURN_IF_ERROR(BuildHashTable());
            FilterProbeSide();
        }
        return probe_->Init();
    }

    Result<bool> Next(DataChunk &out) override
    {
        MAPSQL_RETURN_IF_ERROR(StillRunning(context_));
        PrepareChunk(out, Types());
        const bool build_rows_out = table_ == this && (keep_build_ || semi_build_ || anti_build_);
        while (out.size < kBatchSize)
        {
            if (probe_done_)
            {
                // What is decided for the build rows: the unmatched ones padded with NULLs
                // (outer joins), or the (un)matched ones by themselves (semi and anti joins).
                emit_probe_.clear();
                emit_build_.clear();
                for (; build_rows_out && unmatched_ < build_rows_.size &&
                       emit_build_.size() + out.size < kBatchSize;
                     ++unmatched_)
                {
                    if ((build_matched_[unmatched_] != 0) == semi_build_)
                    {
                        emit_probe_.push_back(kNoRow);
                        emit_build_.push_back(static_cast<std::uint32_t>(unmatched_));
                    }
                }
                Emit(out);
                if (!build_rows_out || unmatched_ >= build_rows_.size)
                {
                    break;
                }
                continue;
            }
            if (decided_ >= probe_batch_.size)
            {
                if (hand_on_each_probe_batch_ && out.size > 0)
                {
                    break; // the top-N above may want no more
                }
                MAPSQL_ASSIGN_OR_RETURN(const bool more, probe_->Next(probe_batch_));
                probe_done_ = !more;
                if (more)
                {
                    MAPSQL_RETURN_IF_ERROR(StartProbeBatch());
                }
                continue;
            }
            CollectPairs(kBatchSize - out.size);
            MAPSQL_RETURN_IF_ERROR(MatchPairs());
            Emit(out);
        }
        return out.size > 0;
    }

private:
    // An index join (JoinPlan::LookupIndex): the right side, a table scan, isn't read; each
    // probe batch's keys are looked up in the index instead, the rows found read and filtered
    // by the scan, and kept in looked_, each probe row's from looked_begin_ to looked_end_.
    // The keys are the equalities that give the index's first columns; the whole condition
    // then decides the pairs. False when the plan has no index for it.
    Result<bool> PrepareLookups()
    {
        lookup_ = nullptr;
        TableIndex *index = plan_.LookupIndex();
        if (index == nullptr || build_left_)
        {
            return false;
        }
        auto &scan = static_cast<ScanOperator &>(*build_);
        std::vector<ExprPtr> parts;
        SplitConjunction(plan_.Condition()->Clone(), parts);
        const std::vector<ColumnBinding> &probe_layout = probe_->Layout();
        std::vector<ExpressionEvaluator> keys;
        std::vector<LogicalType> types;
        for (const std::uint32_t column : index->Schema().columns)
        {
            const BoundExpr *found = nullptr;
            for (const ExprPtr &part : parts)
            {
                const auto *equal = dyn_cast<BoundBinary>(part.get());
                if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
                {
                    continue;
                }
                for (std::size_t side = 0; side < 2 && found == nullptr; ++side)
                {
                    const auto *ref = dyn_cast<BoundColumnRef>(&equal->Child(side));
                    if (ref != nullptr && ref->Depth() == 0 &&
                        ref->Binding() == ColumnBinding{scan.Plan().TableIndex(), column} &&
                        ReadsOnly(equal->Child(1 - side), probe_layout))
                    {
                        found = &equal->Child(1 - side);
                    }
                }
            }
            if (found == nullptr)
            {
                break;
            }
            MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator key,
                                    ExpressionEvaluator::Create(*found, probe_layout, context_));
            keys.push_back(std::move(key));
            types.push_back(scan.Plan().GetTable().Columns()[column].type);
        }
        if (keys.empty() || (index->Schema().kind == IndexKind::kHash &&
                             keys.size() < index->Schema().columns.size()))
        {
            return false;
        }
        lookup_ = index;
        lookup_types_ = std::move(types);
        // In order (and capped) only as planned: a B+tree, every row of the right side kept.
        lookup_order_ = plan_.LookupOrder();
        lookup_cap_ = plan_.LookupCap();
        if (!isa<BTreeIndex>(index) || (lookup_cap_ > 0 && scan.MayDropRows()))
        {
            lookup_order_ = IndexOrder::kRowId;
            lookup_cap_ = 0;
        }
        key_exprs_ = std::move(parts); // keeps the probe keys' expressions alive
        probe_keys_ = std::move(keys);
        residual_ = plan_.Condition()->Clone();
        MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator evaluator,
                                ExpressionEvaluator::Create(*residual_, pair_layout_, context_));
        condition_ = std::make_unique<ExpressionEvaluator>(std::move(evaluator));
        return true;
    }

    // Looks up the keys of the probe batch's rows (StartProbeBatch has their values).
    Status LookUpBatch()
    {
        auto &scan = static_cast<ScanOperator &>(*build_);
        const std::size_t rows = probe_batch_.size;
        lookup_ids_.clear();
        lookup_owners_.clear();
        std::vector<Value> &key = lookup_key_;
        for (std::size_t row = 0; row < rows; ++row)
        {
            key.clear();
            bool usable = true;
            for (std::size_t k = 0; k < probe_key_values_.size() && usable; ++k)
            {
                const Vector &values = *probe_key_values_[k];
                usable = !values.IsNull(row);
                if (usable)
                {
                    MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> value,
                                            CastExactly(values.GetValue(row), lookup_types_[k]));
                    usable = value.has_value();
                    if (usable)
                    {
                        key.push_back(std::move(*value));
                    }
                }
            }
            if (!usable)
            {
                continue; // a NULL key, or one no row's column can equal, matches nothing
            }
            if (lookup_order_ != IndexOrder::kRowId)
            {
                MAPSQL_RETURN_IF_ERROR(FindInOrder(key));
            }
            else
            {
                MAPSQL_RETURN_IF_ERROR(ScanOperator::FindKey(*lookup_, key, lookup_ids_));
            }
            lookup_owners_.resize(lookup_ids_.size(), static_cast<std::uint32_t>(row));
        }
        PrepareChunk(looked_, build_->Types());
        looked_owner_.clear();
        for (std::size_t at = 0; at < lookup_ids_.size(); at += kBatchSize)
        {
            const std::size_t count = std::min(kBatchSize, lookup_ids_.size() - at);
            MAPSQL_RETURN_IF_ERROR(scan.ReadRows(
                std::span<const RowId>(lookup_ids_.data() + at, count), lookup_batch_));
            if (lookup_batch_.size == 0)
            {
                continue;
            }
            scan.Kept().ForEach([&](std::size_t i)
                                { looked_owner_.push_back(lookup_owners_[at + i]); });
            if (looked_.size == 0)
            {
                std::swap(looked_, lookup_batch_); // most batches find fewer rows than a batch
                continue;
            }
            for (std::size_t c = 0; c < looked_.columns.size(); ++c)
            {
                Vector &column = looked_.columns[c];
                const std::size_t start = column.Size();
                column.Resize(start + lookup_batch_.size);
                for (std::size_t i = 0; i < lookup_batch_.size; ++i)
                {
                    column.CopyRow(lookup_batch_.columns[c], i, start + i);
                }
            }
            looked_.size += lookup_batch_.size;
        }
        looked_begin_.assign(rows, 0);
        looked_end_.assign(rows, 0);
        for (std::size_t i = 0; i < looked_owner_.size();)
        {
            const std::uint32_t owner = looked_owner_[i];
            looked_begin_[owner] = static_cast<std::uint32_t>(i);
            while (i < looked_owner_.size() && looked_owner_[i] == owner)
            {
                ++i;
            }
            looked_end_[owner] = static_cast<std::uint32_t>(i);
        }
        return Status::Ok();
    }

    // Appends to lookup_ids_ the rows of `key` in the plan's index order, only the first
    // LookupCap() of them and those tied with the last (JoinPlan::SetLookupOrder).
    Status FindInOrder(const std::vector<Value> &key)
    {
        std::vector<RowId> &ids = ordered_ids_;
        std::vector<std::uint32_t> &runs = ordered_runs_;
        ids.clear();
        runs.clear();
        MAPSQL_RETURN_IF_ERROR(
            cast<BTreeIndex>(lookup_)->FindInto(key, std::nullopt, std::nullopt, ids, &runs));
        const std::size_t n = ids.size();
        std::size_t begin = 0;
        std::size_t end = n;
        if (lookup_cap_ > 0 && n > lookup_cap_)
        {
            const auto cap = static_cast<std::size_t>(lookup_cap_);
            // The run (rows of one key) holding the last row the cap takes, kept whole.
            const std::size_t last = lookup_order_ == IndexOrder::kBackward ? n - cap : cap - 1;
            const auto run = std::upper_bound(runs.begin(), runs.end(), last) - 1;
            if (lookup_order_ == IndexOrder::kBackward)
            {
                begin = *run;
            }
            else
            {
                end = run + 1 < runs.end() ? *(run + 1) : n;
            }
        }
        if (lookup_order_ == IndexOrder::kBackward)
        {
            lookup_ids_.insert(lookup_ids_.end(), ids.rbegin(),
                               ids.rbegin() + static_cast<std::ptrdiff_t>(n - begin));
        }
        else
        {
            lookup_ids_.insert(lookup_ids_.end(), ids.begin(),
                               ids.begin() + static_cast<std::ptrdiff_t>(end));
        }
        return Status::Ok();
    }

    // The rows pairs take their build side from: the table, or an index join's rows found.
    const DataChunk &BuildRows() const noexcept
    {
        return lookup_ != nullptr ? looked_ : table_->build_rows_;
    }

    // Reads the build side on several threads when it is a pipeline they can split
    // (ParallelLeaf), each chunk's rows kept apart and then put together in order: the rows a
    // one-thread run gives, in its order. False if it can't, or a worker met an error.
    Result<bool> DrainInParallel()
    {
        const LogicalPlan &build_plan = plan_.Child(build_left_ ? 0 : 1);
        ScanOperator *scan = ParallelLeaf(build_plan, *build_, context_);
        if (scan == nullptr)
        {
            return false;
        }
        std::vector<std::vector<DataChunk>> parts(ChunkSlots(*scan));
        MAPSQL_ASSIGN_OR_RETURN(const bool done,
                                RunInChunks(build_plan, *build_, *scan, context_,
                                            [&](std::size_t chunk, DataChunk &batch)
                                            {
                                                parts[chunk].push_back(std::move(batch));
                                                batch = DataChunk();
                                                return Status::Ok();
                                            }));
        if (!done)
        {
            return false;
        }
        PrepareChunk(build_rows_, build_->Types());
        std::size_t rows = 0;
        for (const std::vector<DataChunk> &part : parts)
        {
            for (const DataChunk &batch : part)
            {
                rows += batch.size;
            }
        }
        for (std::size_t c = 0; c < build_rows_.columns.size(); ++c)
        {
            Vector &column = build_rows_.columns[c];
            column.Resize(rows);
            std::size_t at = 0;
            for (const std::vector<DataChunk> &part : parts)
            {
                for (const DataChunk &batch : part)
                {
                    for (std::size_t i = 0; i < batch.size; ++i)
                    {
                        column.CopyRow(batch.columns[c], i, at++);
                    }
                }
            }
        }
        build_rows_.size = rows;
        return true;
    }

    // Gives the scan feeding the probe side a filter of the build rows' keys (KeyFilter), when
    // the key is one probe column and a probe row without a match comes to nothing: the first
    // run finds the scan; each run fills the filter from its table.
    void FilterProbeSide()
    {
        if (!filter_tried_)
        {
            filter_tried_ = true;
            const auto *ref = probe_key_exprs_.size() == 1
                                  ? dyn_cast<BoundColumnRef>(probe_key_exprs_[0])
                                  : nullptr;
            filtering_ = ref != nullptr && ref->Depth() == 0 && !keep_probe_ && !anti_probe_ &&
                         probe_->AddKeyFilter(ref->Binding(), &key_filter_);
        }
        if (!filtering_)
        {
            return;
        }
        std::size_t keyed = 0;
        for (const std::uint64_t hash : build_hash_)
        {
            keyed += hash != 0 ? 1u : 0u;
        }
        // About 16 bits a key (one in 16 rows without a match gets through), at most 2^27 bits.
        const std::size_t bits =
            std::bit_ceil(std::clamp<std::size_t>(keyed * 16, 64, std::size_t{1} << 27));
        key_filter_.mask = bits - 1;
        key_filter_.bits.assign(bits / 64, 0);
        for (const std::uint64_t hash : build_hash_)
        {
            if (hash != 0)
            {
                const std::uint64_t bit = (hash >> 20) & key_filter_.mask;
                key_filter_.bits[bit >> 6] |= std::uint64_t{1} << (bit & 63);
            }
        }
    }

    // A worker copy's start: its own evaluators of the probe keys and of the rest of the
    // condition (made on the first run, which is on the connection's thread), its probe side's.
    Status InitWorker()
    {
        MAPSQL_RETURN_IF_ERROR(probe_->Init());
        probe_batch_.size = 0;
        probe_row_ = 0;
        decided_ = 0;
        row_started_ = false;
        probe_done_ = false;
        if (worker_ready_)
        {
            for (ExpressionEvaluator &key : probe_keys_)
            {
                key.Reset();
            }
            if (condition_ != nullptr)
            {
                condition_->Reset();
            }
            return Status::Ok();
        }
        for (const BoundExpr *key : table_->probe_key_exprs_)
        {
            MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator evaluator,
                                    ExpressionEvaluator::Create(*key, probe_->Layout(), context_));
            probe_keys_.push_back(std::move(evaluator));
        }
        if (table_->residual_ != nullptr)
        {
            MAPSQL_ASSIGN_OR_RETURN(
                ExpressionEvaluator evaluator,
                ExpressionEvaluator::Create(*table_->residual_, pair_layout_, context_));
            condition_ = std::make_unique<ExpressionEvaluator>(std::move(evaluator));
        }
        worker_ready_ = true;
        return Status::Ok();
    }

    // Finds the condition's equalities between the two sides and hashes the build rows by them.
    // What isn't a key is the condition the pairs must still meet.
    Status BuildHashTable()
    {
        std::vector<ExprPtr> parts;
        SplitConjunction(plan_.Condition()->Clone(), parts);
        const std::vector<ColumnBinding> &probe_layout = probe_->Layout();
        const std::vector<ColumnBinding> &build_layout = build_->Layout();
        std::vector<ExprPtr> rest;
        for (ExprPtr &part : parts)
        {
            const auto *equal = dyn_cast<BoundBinary>(part.get());
            if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
            {
                rest.push_back(std::move(part));
                continue;
            }
            const BoundExpr *a = &equal->Child(0);
            const BoundExpr *b = &equal->Child(1);
            if (ReadsOnly(*b, probe_layout) && ReadsOnly(*a, build_layout))
            {
                std::swap(a, b);
            }
            if (!ReadsOnly(*a, probe_layout) || !ReadsOnly(*b, build_layout) ||
                !SameKeyEncoding(a->Type(), b->Type()))
            {
                rest.push_back(std::move(part));
                continue;
            }
            MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator probe_key,
                                    ExpressionEvaluator::Create(*a, probe_layout, context_));
            MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator build_key,
                                    ExpressionEvaluator::Create(*b, build_layout, context_));
            probe_keys_.push_back(std::move(probe_key));
            build_keys_.push_back(std::move(build_key));
            probe_key_exprs_.push_back(a);
            // Equal keys are equal values, except for floating point (NaN), where `=` decides.
            if (PhysicalOf(a->Type()) == PhysicalType::kFloat)
            {
                rest.push_back(part->Clone());
            }
            key_exprs_.push_back(std::move(part)); // keeps a and b alive
        }
        if (!rest.empty())
        {
            residual_ = JoinConjunction(std::move(rest));
            MAPSQL_ASSIGN_OR_RETURN(
                ExpressionEvaluator evaluator,
                ExpressionEvaluator::Create(*residual_, pair_layout_, context_));
            condition_ = std::make_unique<ExpressionEvaluator>(std::move(evaluator));
        }
        if (probe_keys_.empty())
        {
            return Status::Ok();
        }
        for (ExpressionEvaluator &key : build_keys_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, key.Evaluate(build_rows_));
            build_key_values_.push_back(values);
        }
        const std::size_t rows = build_rows_.size;
        build_hash_.assign(rows, 0);
        next_.assign(rows, kNoRow);
        std::size_t keyed = 0;
        for (std::size_t row = 0; row < rows; ++row)
        {
            build_hash_[row] = HashOf(build_key_values_, row);
            keyed += build_hash_[row] != 0 ? 1u : 0u;
        }
        heads_.assign(std::bit_ceil(std::max<std::size_t>(16, 2 * keyed)), kNoRow);
        const std::size_t mask = heads_.size() - 1;
        for (std::size_t row = rows; row-- > 0;)
        {
            if (build_hash_[row] != 0)
            {
                std::uint32_t &head = heads_[build_hash_[row] & mask];
                next_[row] = head;
                head = static_cast<std::uint32_t>(row);
            }
        }
        return Status::Ok();
    }

    // The hash of a row's keys, or 0 if one of them is NULL (which matches nothing).
    static std::uint64_t HashOf(const std::vector<const Vector *> &keys, std::size_t row) noexcept
    {
        std::uint64_t hash = key_hash_seed;
        for (const Vector *values : keys)
        {
            if (values->IsNull(row))
            {
                return 0;
            }
            hash = MixKeyBits(hash ^ (values->Physical() == PhysicalType::kString
                                          ? HashKeyBytes(values->GetString(row))
                                          : KeyBits(*values, row)));
        }
        return hash;
    }

    bool SameKeys(std::size_t probe_row, std::size_t build_row) const noexcept
    {
        for (std::size_t k = 0; k < probe_key_values_.size(); ++k)
        {
            const Vector &p = *probe_key_values_[k];
            const Vector &b = *table_->build_key_values_[k];
            if (p.Physical() == PhysicalType::kString
                    ? !SameKeyBytes(p.GetString(probe_row), b.GetString(build_row))
                    : KeyBits(p, probe_row) != KeyBits(b, build_row))
            {
                return false;
            }
        }
        return true;
    }

    Status StartProbeBatch()
    {
        probe_row_ = 0;
        decided_ = 0;
        row_started_ = false;
        probe_key_values_.clear();
        for (ExpressionEvaluator &key : probe_keys_)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Vector *values, key.Evaluate(probe_batch_));
            probe_key_values_.push_back(values);
        }
        probe_matched_.assign(probe_batch_.size, 0);
        if (lookup_ != nullptr)
        {
            looked_up_ += probe_batch_.size;
            if (looked_up_ <= kMostLookedUp)
            {
                return LookUpBatch();
            }
            // The probe side was much bigger than planned: hash the table after all, and go on
            // with this batch.
            MAPSQL_RETURN_IF_ERROR(StopLookingUp());
            return StartProbeBatch();
        }
        return Status::Ok();
    }

    // Leaves an index join's lookups for a hash join of the whole table (nothing of it has been
    // read but rows looked up, which came out already).
    Status StopLookingUp()
    {
        lookup_ = nullptr;
        condition_.reset();
        residual_.reset();
        key_exprs_.clear();
        probe_key_exprs_.clear();
        probe_keys_.clear();
        build_keys_.clear();
        build_key_values_.clear();
        MAPSQL_RETURN_IF_ERROR(DrainInto(*build_, build_rows_, build_batch_));
        build_matched_.assign(build_rows_.size, 0);
        return BuildHashTable();
    }

    // The first candidate of the current probe row: the first on its key's chain with its keys,
    // or the first build row when there are no keys.
    std::uint32_t FirstCandidate()
    {
        if (lookup_ != nullptr)
        {
            return looked_begin_[probe_row_] < looked_end_[probe_row_] ? looked_begin_[probe_row_]
                                                                       : kNoRow;
        }
        if (probe_keys_.empty())
        {
            return table_->build_rows_.size > 0 ? 0 : kNoRow;
        }
        probe_hash_ = HashOf(probe_key_values_, probe_row_);
        if (probe_hash_ == 0)
        {
            return kNoRow;
        }
        return NextCandidate(table_->heads_[probe_hash_ & (table_->heads_.size() - 1)]);
    }

    // `row` or the first build row after it on its chain with the probe row's keys.
    std::uint32_t NextCandidate(std::uint32_t row) const noexcept
    {
        if (probe_keys_.empty())
        {
            return row < table_->build_rows_.size ? row : kNoRow;
        }
        while (row != kNoRow &&
               (table_->build_hash_[row] != probe_hash_ || !SameKeys(probe_row_, row)))
        {
            row = table_->next_[row];
        }
        return row;
    }

    std::uint32_t After(std::uint32_t row) const noexcept
    {
        if (lookup_ != nullptr)
        {
            return row + 1 < looked_end_[probe_row_] ? row + 1 : kNoRow;
        }
        return NextCandidate(probe_keys_.empty() ? row + 1 : table_->next_[row]);
    }

    // Lists the next pairs of probe and build rows to try: no more, with the probe rows whose
    // candidates are all listed and which may come out by themselves, than `limit`.
    void CollectPairs(std::size_t limit)
    {
        pair_probe_.clear();
        pair_build_.clear();
        // A semi or anti join without more to check only needs to know whether a row has one.
        const bool any_will_do = (semi_probe_ || anti_probe_) && condition_ == nullptr;
        std::size_t used = 0;
        while (probe_row_ < probe_batch_.size && used < limit)
        {
            if (!row_started_)
            {
                cursor_ = FirstCandidate();
                row_started_ = true;
                row_pairs_ = 0;
            }
            if (any_will_do)
            {
                probe_matched_[probe_row_] = cursor_ != kNoRow ? 1 : 0;
                cursor_ = kNoRow;
            }
            while (cursor_ != kNoRow && used < limit)
            {
                pair_probe_.push_back(static_cast<std::uint32_t>(probe_row_));
                pair_build_.push_back(cursor_);
                ++used;
                ++row_pairs_;
                cursor_ = After(cursor_);
            }
            if (cursor_ != kNoRow)
            {
                break; // the batch is full in the middle of this row's candidates
            }
            if (row_pairs_ == 0)
            {
                ++used; // the row may come out by itself
            }
            ++probe_row_;
            row_started_ = false;
        }
    }

    // Runs the condition over the listed pairs, marks the rows that matched, and lists what to
    // hand on: the matching pairs, then the probe rows decided now.
    Status MatchPairs()
    {
        emit_probe_.clear();
        emit_build_.clear();
        emit_pairs_.clear();
        emit_from_pairs_ = false;
        if (!pair_probe_.empty())
        {
            matches_.SelectAll(pair_probe_.size());
            if (condition_ != nullptr)
            {
                PrepareChunk(pairs_, pair_types_);
                const std::size_t probe_width = probe_batch_.columns.size();
                for (std::size_t c = 0; c < probe_width; ++c)
                {
                    AppendRows(pairs_.columns[c], probe_batch_.columns[c], pair_probe_);
                }
                const DataChunk &build = BuildRows();
                for (std::size_t c = 0; c < build.columns.size(); ++c)
                {
                    AppendRows(pairs_.columns[probe_width + c], build.columns[c], pair_build_);
                }
                pairs_.size = pair_probe_.size();
                MAPSQL_ASSIGN_OR_RETURN(const Vector *condition, condition_->Evaluate(pairs_));
                KeepTrue(*condition, matches_);
            }
            const bool mark_build = keep_build_ || semi_build_ || anti_build_;
            emit_from_pairs_ = condition_ != nullptr && pairs_out_;
            matches_.ForEach(
                [&](std::size_t i)
                {
                    probe_matched_[pair_probe_[i]] = 1;
                    if (mark_build)
                    {
                        // Worker copies mark at once (each only ever sets a mark).
                        std::atomic_ref<std::uint8_t>(table_->build_matched_[pair_build_[i]])
                            .store(1, std::memory_order_relaxed);
                    }
                    if (emit_from_pairs_)
                    {
                        emit_pairs_.push_back(static_cast<std::uint32_t>(i));
                    }
                    else if (pairs_out_)
                    {
                        emit_probe_.push_back(pair_probe_[i]);
                        emit_build_.push_back(pair_build_[i]);
                    }
                });
        }
        for (; decided_ < probe_row_; ++decided_)
        {
            const bool matched = probe_matched_[decided_] != 0;
            if ((keep_probe_ && !matched) || (semi_probe_ && matched) || (anti_probe_ && !matched))
            {
                emit_probe_.push_back(static_cast<std::uint32_t>(decided_));
                emit_build_.push_back(kNoRow);
            }
        }
        return Status::Ok();
    }

    // Appends the listed rows to `out`: the left side's columns, then the right side's (only
    // the left's for a semi or anti join).
    void Emit(DataChunk &out)
    {
        if (!emit_pairs_.empty())
        {
            // The matching pairs the condition was checked on: their columns are moved out of
            // pairs_, which holds the probe side's, then the build side's.
            const std::size_t probe_width = probe_->Types().size();
            const std::size_t probe_at = build_left_ ? left_width_ : 0;
            const std::size_t build_at = build_left_ ? 0 : left_width_;
            const std::size_t count = emit_pairs_.size();
            for (std::size_t c = 0; c < pairs_.columns.size(); ++c)
            {
                Vector &column =
                    out.columns[c < probe_width ? probe_at + c : build_at + (c - probe_width)];
                const std::size_t start = column.Size();
                column.Resize(start + count);
                for (std::size_t i = 0; i < count; ++i)
                {
                    column.MoveRow(pairs_.columns[c], emit_pairs_[i], start + i);
                }
            }
            out.size += count;
            emit_pairs_.clear();
        }
        if (emit_probe_.empty())
        {
            return;
        }
        const std::size_t count = emit_probe_.size();
        const bool probe_out = pairs_out_ || !build_left_;
        const bool build_out = pairs_out_ || build_left_;
        if (probe_out)
        {
            const std::size_t at = build_left_ ? left_width_ : 0;
            for (std::size_t c = 0; c < probe_->Types().size(); ++c)
            {
                if (probe_done_)
                {
                    out.columns[at + c].Resize(out.size + count);
                }
                else
                {
                    AppendRows(out.columns[at + c], probe_batch_.columns[c], emit_probe_);
                }
            }
        }
        if (build_out)
        {
            const std::size_t at = build_left_ ? 0 : left_width_;
            const DataChunk &build = probe_done_ ? table_->build_rows_ : BuildRows();
            for (std::size_t c = 0; c < build.columns.size(); ++c)
            {
                AppendRows(out.columns[at + c], build.columns[c], emit_build_);
            }
        }
        out.size += count;
    }

    const JoinPlan &plan_;
    ExecutionContext &context_;
    bool build_left_;
    std::size_t left_width_ = 0;
    OperatorPtr probe_;
    OperatorPtr build_;
    // What comes out besides matching pairs.
    bool pairs_out_ = true;                  // not a semi or anti join
    bool keep_probe_ = false;                // unmatched probe rows, padded (an outer join)
    bool keep_build_ = false;                // unmatched build rows, padded
    bool semi_probe_ = false;                // probe rows that matched, by themselves
    bool anti_probe_ = false;                // probe rows that didn't
    bool semi_build_ = false;                // build rows that matched
    bool anti_build_ = false;                // build rows that didn't
    std::vector<ColumnBinding> pair_layout_; // a pair's columns: the probe's, then the build's
    std::vector<LogicalType> pair_types_;
    ExprPtr residual_; // what the keys don't check, if anything, and its evaluator
    std::unique_ptr<ExpressionEvaluator> condition_;
    DataChunk build_rows_;
    DataChunk build_batch_;
    mutable std::vector<std::uint8_t> build_matched_; // also marked by worker copies
    // The hash join's keys: an evaluator per side for each equality, and the build rows by key:
    // each row's hash (0 for a NULL key), chained from heads_ by next_.
    std::vector<ExprPtr> key_exprs_;
    std::vector<ExpressionEvaluator> probe_keys_;
    std::vector<ExpressionEvaluator> build_keys_;
    std::vector<const Vector *> build_key_values_;
    std::vector<std::uint64_t> build_hash_;
    std::vector<std::uint32_t> heads_;
    std::vector<std::uint32_t> next_;
    // The probe batch being joined: rows before decided_ are done with; probe_row_ is the one
    // whose candidates are being listed (from cursor_ on, once row_started_).
    DataChunk probe_batch_;
    std::vector<const Vector *> probe_key_values_;
    std::vector<std::uint8_t> probe_matched_;
    std::size_t probe_row_ = 0;
    std::size_t decided_ = 0;
    bool row_started_ = false;
    std::uint64_t probe_hash_ = 0;
    std::uint32_t cursor_ = kNoRow;
    std::size_t row_pairs_ = 0; // the pairs listed for probe_row_ so far
    bool probe_done_ = false;
    // The probe side is a scan in index order under a top-N (IndexAccess::first_rows), whose
    // small first batches would be wasted if the join waited for a full batch of its own.
    bool hand_on_each_probe_batch_ = false;
    std::size_t unmatched_ = 0; // the next build row to decide once the probe side is done
    // The pairs listed, those that matched, and the rows to hand on.
    std::vector<std::uint32_t> pair_probe_;
    std::vector<std::uint32_t> pair_build_;
    DataChunk pairs_;
    Selection matches_ = Selection::All(0);
    std::vector<std::uint32_t> emit_probe_;
    std::vector<std::uint32_t> emit_build_;
    std::vector<std::uint32_t> emit_pairs_; // matching pairs to move out of pairs_
    bool emit_from_pairs_ = false;
    // The operator whose table this one probes: itself, or for a worker's copy the one it was
    // copied from.
    const JoinOperator *table_ = this;
    std::vector<const BoundExpr *> probe_key_exprs_; // the probe side of each key, for copies
    bool worker_ready_ = false;
    // An index join's index, its key columns' types, and the rows each probe batch found; after
    // kMostLookedUp probe rows it hashes the table instead.
    static constexpr std::size_t kMostLookedUp = 100000;
    std::size_t looked_up_ = 0;
    TableIndex *lookup_ = nullptr;
    std::vector<LogicalType> lookup_types_;
    std::vector<Value> lookup_key_;
    std::vector<RowId> lookup_ids_;
    std::vector<std::uint32_t> lookup_owners_; // the probe row of each ID
    IndexOrder lookup_order_ = IndexOrder::kRowId;
    std::uint64_t lookup_cap_ = 0;
    std::vector<RowId> ordered_ids_; // FindInOrder's rows of one key, and where its runs start
    std::vector<std::uint32_t> ordered_runs_;
    DataChunk lookup_batch_;
    DataChunk looked_;
    std::vector<std::uint32_t> looked_owner_;
    std::vector<std::uint32_t> looked_begin_;
    std::vector<std::uint32_t> looked_end_;
    KeyFilter key_filter_; // given to the probe side's scan, if filtering_
    bool filter_tried_ = false;
    bool filtering_ = false;
};

bool ProbesInParallel(PhysicalOperator &join)
{
    return static_cast<const JoinOperator &>(join).ProbesInParallel();
}

bool JoinBuildsLeft(const PhysicalOperator &join)
{
    return static_cast<const JoinOperator &>(join).BuildsLeft();
}

Result<OperatorPtr> WorkerPipeline(const LogicalPlan &plan, PhysicalOperator &main,
                                   ScanOperator::Worker &worker, GroupSource *&source,
                                   ExecutionContext &context)
{
    switch (plan.Kind())
    {
    case PlanKind::kScan:
    {
        auto leaf = std::make_unique<GroupSource>(static_cast<const ScanOperator &>(main), worker);
        source = leaf.get();
        return OperatorPtr(std::move(leaf));
    }
    case PlanKind::kFilter:
    {
        MAPSQL_ASSIGN_OR_RETURN(OperatorPtr child, WorkerPipeline(plan.Child(0), *main.Input(),
                                                                  worker, source, context));
        return OperatorPtr(
            std::make_unique<FilterOperator>(*cast<FilterPlan>(&plan), std::move(child), context));
    }
    case PlanKind::kProject:
    {
        MAPSQL_ASSIGN_OR_RETURN(OperatorPtr child, WorkerPipeline(plan.Child(0), *main.Input(),
                                                                  worker, source, context));
        return OperatorPtr(std::make_unique<ProjectOperator>(*cast<ProjectPlan>(&plan),
                                                             std::move(child), context));
    }
    case PlanKind::kJoin:
    {
        const auto &join = static_cast<const JoinOperator &>(main);
        MAPSQL_ASSIGN_OR_RETURN(OperatorPtr child,
                                WorkerPipeline(plan.Child(join.BuildsLeft() ? 1 : 0), *main.Input(),
                                               worker, source, context));
        return OperatorPtr(std::make_unique<JoinOperator>(join, std::move(child)));
    }
    default:
        return Status(ErrorCode::kInternal, "a pipeline a worker can't copy");
    }
}

ScanOperator *ParallelLeaf(const LogicalPlan &plan, PhysicalOperator &op, ExecutionContext &context)
{
    Database *database = context.GetDatabase();
    if (database == nullptr)
    {
        return nullptr;
    }
    const LogicalPlan *below = &plan;
    PhysicalOperator *at = &op;
    while (below->Kind() != PlanKind::kScan)
    {
        switch (below->Kind())
        {
        case PlanKind::kFilter:
            if (!RunsOnAnyThread(cast<FilterPlan>(below)->Condition()))
            {
                return nullptr;
            }
            below = &below->Child(0);
            break;
        case PlanKind::kProject:
            for (const ExprPtr &expr : cast<ProjectPlan>(below)->Exprs().Get())
            {
                if (!RunsOnAnyThread(*expr))
                {
                    return nullptr;
                }
            }
            below = &below->Child(0);
            break;
        case PlanKind::kJoin:
            if (!ProbesInParallel(*at))
            {
                return nullptr;
            }
            below = &below->Child(JoinBuildsLeft(*at) ? 1 : 0);
            break;
        default:
            return nullptr;
        }
        at = at->Input();
        if (at == nullptr)
        {
            return nullptr;
        }
    }
    auto &scan = static_cast<ScanOperator &>(*at);
    if (scan.RowGroupCount() < 2 * kChunkGroups || !scan.Splittable() ||
        scan.ThreadsWorthIt(database->ScanThreads()) < 2 || database->GetPager().Writing())
    {
        return nullptr;
    }
    return &scan;
}

std::size_t ChunkCount(const ScanOperator &scan)
{
    return (scan.RowGroupCount() + kChunkGroups - 1) / kChunkGroups;
}

// The chunks RunInChunks hands on, with the last one: what the joins decide at the end.
std::size_t ChunkSlots(const ScanOperator &scan)
{
    return ChunkCount(scan) + 1;
}

Result<bool> RunInChunks(const LogicalPlan &plan, PhysicalOperator &op, ScanOperator &scan,
                         ExecutionContext &context,
                         const std::function<Status(std::size_t, DataChunk &)> &consume)
{
    const std::size_t count = scan.RowGroupCount();
    const std::size_t chunks = ChunkCount(scan);
    const std::size_t threads =
        std::min(scan.ThreadsWorthIt(context.GetDatabase()->ScanThreads()), chunks);
    // Everything the workers use is made here, on the connection's thread: a worker's copy of
    // the pipeline is initialized here, so that a run on the worker only starts it over.
    std::vector<std::unique_ptr<ScanOperator::Worker>> workers;
    std::vector<OperatorPtr> pipelines;
    std::vector<GroupSource *> sources;
    std::vector<DataChunk> batches(threads);
    for (std::size_t t = 0; t < threads; ++t)
    {
        MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<ScanOperator::Worker> worker, scan.MakeWorker());
        GroupSource *source = nullptr;
        MAPSQL_ASSIGN_OR_RETURN(OperatorPtr pipeline,
                                WorkerPipeline(plan, op, *worker, source, context));
        MAPSQL_RETURN_IF_ERROR(pipeline->Init());
        pipelines.push_back(std::move(pipeline));
        sources.push_back(source);
        workers.push_back(std::move(worker));
    }
    std::atomic<std::size_t> next{0};
    std::atomic<bool> failed{false};
    const auto work = [&](std::size_t t)
    {
        for (std::size_t c = next++; c < chunks && !failed; c = next++)
        {
            sources[t]->SetGroups(c * kChunkGroups, std::min(count, (c + 1) * kChunkGroups));
            // Stopped (interrupted, or out of time): the one-thread run that follows says so.
            Status status = StillRunning(context);
            if (status.IsOk())
            {
                status = pipelines[t]->Init();
            }
            while (status.IsOk())
            {
                Result<bool> more = pipelines[t]->Next(batches[t]);
                if (!more.IsOk() || !*more)
                {
                    status = more.GetStatus();
                    break;
                }
                status = consume(c, batches[t]);
            }
            if (!status.IsOk())
            {
                failed = true;
                return;
            }
        }
    };
    Pager &pager = context.GetDatabase()->GetPager();
    MAPSQL_RETURN_IF_ERROR(pager.StartReading());
    BufferPool &pool = pager.Cache();
    pool.SetShared(true);
    {
        std::vector<std::thread> running;
        for (std::size_t t = 1; t < threads; ++t)
        {
            running.emplace_back(work, t);
        }
        work(0);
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
    // The pipeline's own operators, with their scan read already, then hand on what the joins
    // decide only now: the build rows of RIGHT and FULL joins that no row matched, the matched
    // (or unmatched) left rows of semi (anti) joins hashing the left; through the operators
    // above them, as chunk number ChunkCount().
    scan.SkipRest();
    DataChunk batch;
    while (true)
    {
        MAPSQL_ASSIGN_OR_RETURN(const bool more, op.Next(batch));
        if (!more)
        {
            break;
        }
        MAPSQL_RETURN_IF_ERROR(consume(chunks, batch));
    }
    return true;
}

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
    {
        // A sort below it (through projections, which keep rows and their order) only needs
        // the rows the limit hands on.
        const auto &limit = *cast<LimitPlan>(&plan);
        const LogicalPlan *below = &plan.Child(0);
        PhysicalOperator *op = children[0].get();
        while (below->Kind() == PlanKind::kProject)
        {
            below = &below->Child(0);
            op = op->Input();
        }
        if (limit.Limit() && below->Kind() == PlanKind::kSort)
        {
            static_cast<SortOperator &>(*op).SetTopN(*limit.Limit() + limit.Offset());
        }
        return OperatorPtr(std::make_unique<LimitOperator>(limit, std::move(children[0])));
    }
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

namespace
{

// A subquery's operators, built on its first run and run again (Init) on the next ones when
// every one is Reusable(): a correlated subquery runs once per outer row.
class KeptOperators final : public KeptRun
{
public:
    explicit KeptOperators(OperatorPtr built) : root(std::move(built)) {}
    OperatorPtr root;
    DataChunk batch;
};

} // namespace

PlanRunner ExecutorPlanRunner()
{
    return [](const LogicalPlan &plan, ExecutionContext &context, BatchConsumer consume,
              std::unique_ptr<KeptRun> *kept) -> Status
    {
        if (kept == nullptr)
        {
            return RunPlan(plan, context, consume);
        }
        if (*kept == nullptr)
        {
            MAPSQL_ASSIGN_OR_RETURN(OperatorPtr root, BuildOperator(plan, context));
            if (!root->Reusable())
            {
                return RunOperators(*root, consume);
            }
            *kept = std::make_unique<KeptOperators>(std::move(root));
        }
        // Only this runner makes them.
        auto &operators = static_cast<KeptOperators &>(**kept);
        return RunOperators(*operators.root, consume, operators.batch);
    };
}

} // namespace mapsql
