#pragma once

// Logical plans: what a statement computes, as a tree of relational operators. The binder builds
// them, the optimizer rewrites them, and the executor turns them into running operators.
//
// Each node's output is a list of columns, each identified by a ColumnBinding. Nodes that make
// columns have a table index of their own (a scan, a projection, ...); nodes that only pass rows
// through (a filter, a sort, ...) output their child's bindings. Expressions refer to columns by
// binding, so they stay valid when the optimizer moves them between nodes.
//
// Like bound expressions, plan nodes are owned through std::unique_ptr and derive from a CRTP
// base (PlanNode<Derived, Kind>) that supplies classof() and Clone().

#include "binder/bound_expr.h"
#include "types/type.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace mapsql
{

class Table;
class TableIndex;

enum class PlanKind : std::uint8_t
{
    kScan,
    kValues,
    kSingleRow,
    kFilter,
    kProject,
    kAggregate,
    kJoin,
    kSort,
    kLimit,
    kDistinct,
    kSetOperation,
    kInsert,
    kUpdate,
    kDelete,
};

class LogicalPlan
{
public:
    virtual ~LogicalPlan() = default;
    LogicalPlan &operator=(const LogicalPlan &) = delete;

    PlanKind Kind() const noexcept { return kind_; }
    std::span<const std::unique_ptr<LogicalPlan>> Children() const noexcept { return children_; }
    std::vector<std::unique_ptr<LogicalPlan>> &MutableChildren() noexcept { return children_; }
    const LogicalPlan &Child(std::size_t i) const noexcept { return *children_[i]; }
    LogicalPlan &MutableChild(std::size_t i) noexcept { return *children_[i]; }

    // The output columns, in order, and their types.
    virtual std::vector<ColumnBinding> Bindings() const = 0;
    virtual std::vector<LogicalType> Types() const = 0;

    // Every expression the node holds, for passes that rewrite them in place.
    virtual std::vector<ExprPtr *> Expressions() { return {}; }

    virtual std::unique_ptr<LogicalPlan> Clone() const = 0;

    // The node on one line for EXPLAIN, without its children: "Filter (o.amount > 10)".
    virtual std::string Describe() const = 0;

protected:
    LogicalPlan(PlanKind kind, std::vector<std::unique_ptr<LogicalPlan>> children)
        : kind_(kind), children_(std::move(children))
    {
    }
    // Copies the node and clones its children.
    LogicalPlan(const LogicalPlan &other);

private:
    PlanKind kind_;
    std::vector<std::unique_ptr<LogicalPlan>> children_;
};

using PlanPtr = std::unique_ptr<LogicalPlan>;

template <typename Derived, PlanKind K>
class PlanNode : public LogicalPlan
{
public:
    static constexpr PlanKind kKind = K;

    static bool classof(const LogicalPlan *plan) noexcept { return plan->Kind() == K; }

    std::unique_ptr<LogicalPlan> Clone() const final
    {
        return std::make_unique<Derived>(static_cast<const Derived &>(*this));
    }

protected:
    explicit PlanNode(std::vector<PlanPtr> children = {}) : LogicalPlan(K, std::move(children)) {}
    PlanNode(const PlanNode &) = default;
};

// Expressions held in a vector, deep-copied with the node.
class ExprList
{
public:
    ExprList() = default;
    ExprList(std::vector<ExprPtr> exprs) : exprs_(std::move(exprs)) {}
    ExprList(const ExprList &other);
    ExprList(ExprList &&) noexcept = default;
    ExprList &operator=(ExprList &&) noexcept = default;

    std::vector<ExprPtr> &Get() noexcept { return exprs_; }
    const std::vector<ExprPtr> &Get() const noexcept { return exprs_; }
    std::size_t size() const noexcept { return exprs_.size(); }
    const BoundExpr &operator[](std::size_t i) const noexcept { return *exprs_[i]; }
    void AddPointers(std::vector<ExprPtr *> &out);
    std::vector<LogicalType> Types() const;
    std::string ToString() const; // "a, (b + 1)"

private:
    std::vector<ExprPtr> exprs_;
};

// One expression, deep-copied with the node; may be empty.
class ExprSlot
{
public:
    ExprSlot() = default;
    ExprSlot(ExprPtr expr) : expr_(std::move(expr)) {}
    ExprSlot(const ExprSlot &other) : expr_(other.expr_ ? other.expr_->Clone() : nullptr) {}
    ExprSlot(ExprSlot &&) noexcept = default;
    ExprSlot &operator=(ExprSlot &&) noexcept = default;

    ExprPtr &Get() noexcept { return expr_; }
    const BoundExpr *get() const noexcept { return expr_.get(); }
    explicit operator bool() const noexcept { return expr_ != nullptr; }
    const BoundExpr &operator*() const noexcept { return *expr_; }
    const BoundExpr *operator->() const noexcept { return expr_.get(); }

private:
    ExprPtr expr_;
};

// The column position that stands for a row's ID in a scan's column list; its type is BIGINT.
inline constexpr std::uint32_t kRowIdColumn = 0xFFFF'FFFF;

// Reads some columns of a table's live rows, optionally with filters applied as it goes.
// How a scan finds its rows through an index, when the optimizer picks one (planner/optimizer.h).
// A B+tree or hash index finds the rows whose first key columns equal `equal` and, for a
// B+tree, whose next key column is one of `in` or between `low` and `high`. A zone map lets the
// scan skip the row groups that `zones` rule out. Every value is a constant, and the scan still
// checks all its filters on each row it reads: an index only narrows what is read.
struct ZoneCondition
{
    std::size_t column = 0; // among the zone map's columns
    ExprSlot low;
    ExprSlot high;
    bool low_inclusive = true;
    bool high_inclusive = true;
};

// The order an index hands on the rows it finds (planner/optimizer.h, "Index order").
enum class IndexOrder : std::uint8_t
{
    kRowId,    // by row ID, as a full scan reads them
    kForward,  // in the index's key order
    kBackward, // in reverse key order
};

struct IndexAccess
{
    TableIndex *index = nullptr;
    ExprList equal;
    ExprList in;
    ExprSlot low;
    ExprSlot high;
    bool low_inclusive = true;
    bool high_inclusive = true;
    std::vector<ZoneCondition> zones;
    // A B+tree's rows in key order, for a sort above that the order serves; then `first_rows`,
    // if not 0, is how many the scan reads first (a LIMIT's), reading more only if asked.
    IndexOrder order = IndexOrder::kRowId;
    std::uint64_t first_rows = 0;
    // Some value reads an enclosing query's row (a correlated subquery's key): then the plan's
    // passes see the values too (ScanPlan::Expressions), so they keep that row's columns.
    bool reads_outer = false;

    // For EXPLAIN: "USING INDEX people_by_city (city = 'London')".
    std::string ToString(const Table &table) const;
};

class ScanPlan final : public PlanNode<ScanPlan, PlanKind::kScan>
{
public:
    ScanPlan(Table &table, std::string alias, std::uint32_t table_index,
             std::vector<std::uint32_t> columns);

    Table &GetTable() const noexcept { return *table_; }
    const std::string &Alias() const noexcept { return alias_; }
    std::uint32_t TableIndex() const noexcept { return table_index_; }
    // Table column positions, or kRowIdColumn.
    const std::vector<std::uint32_t> &Columns() const noexcept { return columns_; }
    std::vector<std::uint32_t> &MutableColumns() noexcept { return columns_; }
    // Conditions on the scanned columns, all of which a row must meet.
    ExprList &Filters() noexcept { return filters_; }
    const ExprList &Filters() const noexcept { return filters_; }
    // The index the scan reads through, if the optimizer chose one.
    const std::optional<IndexAccess> &Access() const noexcept { return access_; }
    void SetAccess(std::optional<IndexAccess> access) { access_ = std::move(access); }
    std::optional<IndexAccess> &MutableAccess() noexcept { return access_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override;
    std::vector<ExprPtr *> Expressions() override;
    std::string Describe() const override;

private:
    Table *table_;
    std::string alias_;
    std::uint32_t table_index_;
    std::vector<std::uint32_t> columns_;
    ExprList filters_;
    std::optional<IndexAccess> access_;
};

// Rows written in the query: VALUES (1, 'a'), (2, 'b').
class ValuesPlan final : public PlanNode<ValuesPlan, PlanKind::kValues>
{
public:
    ValuesPlan(std::vector<ExprList> rows, std::vector<LogicalType> types,
               std::uint32_t table_index);
    const std::vector<ExprList> &Rows() const noexcept { return rows_; }
    std::uint32_t TableIndex() const noexcept { return table_index_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override { return types_; }
    std::vector<ExprPtr *> Expressions() override;
    std::string Describe() const override;

private:
    std::vector<ExprList> rows_;
    std::vector<LogicalType> types_;
    std::uint32_t table_index_;
};

// One row of no columns: what SELECT reads when it has no FROM.
class SingleRowPlan final : public PlanNode<SingleRowPlan, PlanKind::kSingleRow>
{
public:
    SingleRowPlan() = default;
    std::vector<ColumnBinding> Bindings() const override { return {}; }
    std::vector<LogicalType> Types() const override { return {}; }
    std::string Describe() const override { return "SingleRow"; }
};

class FilterPlan final : public PlanNode<FilterPlan, PlanKind::kFilter>
{
public:
    FilterPlan(PlanPtr child, ExprPtr condition);
    const BoundExpr &Condition() const noexcept { return *condition_; }
    ExprPtr &MutableCondition() noexcept { return condition_.Get(); }

    std::vector<ColumnBinding> Bindings() const override { return Child(0).Bindings(); }
    std::vector<LogicalType> Types() const override { return Child(0).Types(); }
    std::vector<ExprPtr *> Expressions() override { return {&condition_.Get()}; }
    std::string Describe() const override;

private:
    ExprSlot condition_;
};

// Computes new columns from each input row.
class ProjectPlan final : public PlanNode<ProjectPlan, PlanKind::kProject>
{
public:
    ProjectPlan(PlanPtr child, std::vector<ExprPtr> exprs, std::uint32_t table_index);
    const ExprList &Exprs() const noexcept { return exprs_; }
    ExprList &MutableExprs() noexcept { return exprs_; }
    std::uint32_t TableIndex() const noexcept { return table_index_; }
    // Set when this projection is a view's query, which is read with the view owner's
    // privileges (engine/privileges.h).
    void SetView(std::string name) { view_ = std::move(name); }
    const std::optional<std::string> &View() const noexcept { return view_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override { return exprs_.Types(); }
    std::vector<ExprPtr *> Expressions() override;
    std::string Describe() const override;

private:
    ExprList exprs_;
    std::uint32_t table_index_;
    std::optional<std::string> view_;
};

// GROUP BY and aggregates: one row per group (one row in all when there are no groups), holding
// the group columns and then the aggregates.
class AggregatePlan final : public PlanNode<AggregatePlan, PlanKind::kAggregate>
{
public:
    AggregatePlan(PlanPtr child, std::vector<ExprPtr> groups, std::vector<ExprPtr> aggregates,
                  std::uint32_t group_index, std::uint32_t aggregate_index);
    const ExprList &Groups() const noexcept { return groups_; }
    const ExprList &Aggregates() const noexcept { return aggregates_; }
    ExprList &MutableAggregates() noexcept { return aggregates_; }
    std::uint32_t GroupIndex() const noexcept { return group_index_; }
    std::uint32_t AggregateIndex() const noexcept { return aggregate_index_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override;
    std::vector<ExprPtr *> Expressions() override;
    std::string Describe() const override;

private:
    ExprList groups_;
    ExprList aggregates_;
    std::uint32_t group_index_;
    std::uint32_t aggregate_index_;
};

enum class JoinKind : std::uint8_t
{
    kInner,
    kLeft,
    kRight,
    kFull,
    kCross,
    // What EXISTS and NOT EXISTS become (planner/optimizer.h): each left row once if some right
    // row meets the condition (semi), or if none does (anti). Only the left columns come out.
    kSemi,
    kAnti,
};

std::string_view JoinKindName(JoinKind kind) noexcept;

// Pairs rows of its two children; its output is the left columns, then the right ones (only the
// left ones for a semi or anti join).
class JoinPlan final : public PlanNode<JoinPlan, PlanKind::kJoin>
{
public:
    JoinPlan(JoinKind join, PlanPtr left, PlanPtr right, ExprPtr condition);
    JoinKind Join() const noexcept { return join_; }
    void SetJoin(JoinKind join) noexcept { join_ = join; }
    // Whether the executor hashes the left side rather than the right (planner/optimizer.h):
    // for a semi or anti join, whose sides can't simply be swapped.
    bool BuildLeft() const noexcept { return build_left_; }
    void SetBuildLeft(bool build_left) noexcept { build_left_ = build_left; }
    // An index of the right side's table (a scan) to look each left row's key up in, instead of
    // hashing the whole table, when the left side is small (planner/optimizer.h).
    TableIndex *LookupIndex() const noexcept { return lookup_index_; }
    void SetLookupIndex(TableIndex *index) noexcept { lookup_index_ = index; }
    // For a B+tree lookup under a top-N whose first sort keys are the index's columns after
    // the looked-up ones: each left row's matches in that order, only the first `cap` of them
    // and the rows tied with the last (planner/optimizer.h, "Index order"). 0: all.
    IndexOrder LookupOrder() const noexcept { return lookup_order_; }
    std::uint64_t LookupCap() const noexcept { return lookup_cap_; }
    void SetLookupOrder(IndexOrder order, std::uint64_t cap) noexcept
    {
        lookup_order_ = order;
        lookup_cap_ = cap;
    }
    // Null for a cross join.
    const BoundExpr *Condition() const noexcept { return condition_.get(); }
    ExprPtr &MutableCondition() noexcept { return condition_.Get(); }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override;
    std::vector<ExprPtr *> Expressions() override;
    std::string Describe() const override;

private:
    JoinKind join_;
    bool build_left_ = false;
    TableIndex *lookup_index_ = nullptr;
    IndexOrder lookup_order_ = IndexOrder::kRowId;
    std::uint64_t lookup_cap_ = 0;
    ExprSlot condition_;
};

struct SortKey
{
    ExprSlot expr;
    bool descending = false;
    bool nulls_first = true;
};

class SortPlan final : public PlanNode<SortPlan, PlanKind::kSort>
{
public:
    SortPlan(PlanPtr child, std::vector<SortKey> keys);
    const std::vector<SortKey> &Keys() const noexcept { return keys_; }
    // How many of the first keys the input's rows already come in the order of (an index
    // read in order): a top-N stops reading once a row is past its last kept one on them.
    std::size_t SortedPrefix() const noexcept { return sorted_prefix_; }
    void SetSortedPrefix(std::size_t keys) noexcept { sorted_prefix_ = keys; }

    std::vector<ColumnBinding> Bindings() const override { return Child(0).Bindings(); }
    std::vector<LogicalType> Types() const override { return Child(0).Types(); }
    std::vector<ExprPtr *> Expressions() override;
    std::string Describe() const override;

private:
    std::vector<SortKey> keys_;
    std::size_t sorted_prefix_ = 0;
};

class LimitPlan final : public PlanNode<LimitPlan, PlanKind::kLimit>
{
public:
    LimitPlan(PlanPtr child, std::optional<std::uint64_t> limit, std::uint64_t offset);
    std::optional<std::uint64_t> Limit() const noexcept { return limit_; }
    std::uint64_t Offset() const noexcept { return offset_; }

    std::vector<ColumnBinding> Bindings() const override { return Child(0).Bindings(); }
    std::vector<LogicalType> Types() const override { return Child(0).Types(); }
    std::string Describe() const override;

private:
    std::optional<std::uint64_t> limit_;
    std::uint64_t offset_;
};

class DistinctPlan final : public PlanNode<DistinctPlan, PlanKind::kDistinct>
{
public:
    explicit DistinctPlan(PlanPtr child);
    std::vector<ColumnBinding> Bindings() const override { return Child(0).Bindings(); }
    std::vector<LogicalType> Types() const override { return Child(0).Types(); }
    std::string Describe() const override { return "Distinct"; }
};

enum class SetOpKind : std::uint8_t
{
    kUnion,
    kIntersect,
    kExcept,
};

// UNION, INTERSECT or EXCEPT of two inputs with the same column types.
class SetOperationPlan final : public PlanNode<SetOperationPlan, PlanKind::kSetOperation>
{
public:
    SetOperationPlan(SetOpKind op, bool all, PlanPtr left, PlanPtr right,
                     std::uint32_t table_index);
    SetOpKind Op() const noexcept { return op_; }
    bool IsAll() const noexcept { return all_; }
    std::uint32_t TableIndex() const noexcept { return table_index_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override { return Child(0).Types(); }
    std::string Describe() const override;

private:
    SetOpKind op_;
    bool all_;
    std::uint32_t table_index_;
};

// INSERT: its child gives complete rows in the table's column order, already of the column
// types. It outputs the rows it inserted (for RETURNING).
class InsertPlan final : public PlanNode<InsertPlan, PlanKind::kInsert>
{
public:
    InsertPlan(Table &table, PlanPtr child, std::uint32_t table_index);
    Table &GetTable() const noexcept { return *table_; }
    std::uint32_t TableIndex() const noexcept { return table_index_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override;
    std::string Describe() const override;

private:
    Table *table_;
    std::uint32_t table_index_;
};

// UPDATE: its child gives each changed row's ID and then its complete new row. It outputs the
// new rows. `written` are the columns its SET assigns; every other column of a new row is the
// stored value, which lets the change skip what can't have changed.
class UpdatePlan final : public PlanNode<UpdatePlan, PlanKind::kUpdate>
{
public:
    UpdatePlan(Table &table, PlanPtr child, std::uint32_t table_index,
               std::vector<std::uint32_t> written);
    Table &GetTable() const noexcept { return *table_; }
    std::uint32_t TableIndex() const noexcept { return table_index_; }
    const std::vector<std::uint32_t> &Written() const noexcept { return written_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override;
    std::string Describe() const override;

private:
    Table *table_;
    std::uint32_t table_index_;
    std::vector<std::uint32_t> written_;
};

// DELETE: its child gives each deleted row's ID and then the complete row. It outputs the
// deleted rows.
class DeletePlan final : public PlanNode<DeletePlan, PlanKind::kDelete>
{
public:
    DeletePlan(Table &table, PlanPtr child, std::uint32_t table_index);
    Table &GetTable() const noexcept { return *table_; }
    std::uint32_t TableIndex() const noexcept { return table_index_; }

    std::vector<ColumnBinding> Bindings() const override;
    std::vector<LogicalType> Types() const override;
    std::string Describe() const override;

private:
    Table *table_;
    std::uint32_t table_index_;
};

// The plan as an indented tree, one node per line, for EXPLAIN.
std::string ExplainPlan(const LogicalPlan &plan);

} // namespace mapsql
