#include "planner/logical_plan.h"

#include "catalog/database.h"
#include "index/table_index.h"

namespace mapsql
{
namespace
{

std::vector<PlanPtr> One(PlanPtr child)
{
    std::vector<PlanPtr> children;
    children.push_back(std::move(child));
    return children;
}

std::vector<PlanPtr> Two(PlanPtr left, PlanPtr right)
{
    std::vector<PlanPtr> children;
    children.push_back(std::move(left));
    children.push_back(std::move(right));
    return children;
}

std::vector<ColumnBinding> Numbered(std::uint32_t table_index, std::size_t count)
{
    std::vector<ColumnBinding> bindings;
    for (std::size_t i = 0; i < count; ++i)
    {
        bindings.push_back({table_index, static_cast<std::uint32_t>(i)});
    }
    return bindings;
}

void Explain(const LogicalPlan &plan, int depth, std::string &out)
{
    out += std::string(static_cast<std::size_t>(depth) * 2, ' ') + plan.Describe() + "\n";
    for (const PlanPtr &child : plan.Children())
    {
        Explain(*child, depth + 1, out);
    }
}

// For EXPLAIN: how an index hands on its rows.
std::string IndexOrderText(IndexOrder order)
{
    switch (order)
    {
    case IndexOrder::kRowId:
        return "";
    case IndexOrder::kForward:
        return " IN ORDER";
    case IndexOrder::kBackward:
        return " IN REVERSE ORDER";
    }
    return "";
}

} // namespace

LogicalPlan::LogicalPlan(const LogicalPlan &other) : kind_(other.kind_)
{
    children_.reserve(other.children_.size());
    for (const PlanPtr &child : other.children_)
    {
        children_.push_back(child->Clone());
    }
}

ExprList::ExprList(const ExprList &other)
{
    exprs_.reserve(other.exprs_.size());
    for (const ExprPtr &expr : other.exprs_)
    {
        exprs_.push_back(expr->Clone());
    }
}

void ExprList::AddPointers(std::vector<ExprPtr *> &out)
{
    for (ExprPtr &expr : exprs_)
    {
        out.push_back(&expr);
    }
}

std::vector<LogicalType> ExprList::Types() const
{
    std::vector<LogicalType> types;
    for (const ExprPtr &expr : exprs_)
    {
        types.push_back(expr->Type());
    }
    return types;
}

std::string ExprList::ToString() const
{
    std::string text;
    for (std::size_t i = 0; i < exprs_.size(); ++i)
    {
        text += (i > 0 ? ", " : "") + exprs_[i]->ToString();
    }
    return text;
}

ScanPlan::ScanPlan(Table &table, std::string alias, std::uint32_t table_index,
                   std::vector<std::uint32_t> columns)
    : table_(&table), alias_(std::move(alias)), table_index_(table_index),
      columns_(std::move(columns))
{
}

std::vector<ColumnBinding> ScanPlan::Bindings() const
{
    std::vector<ColumnBinding> bindings;
    for (const std::uint32_t column : columns_)
    {
        bindings.push_back({table_index_, column});
    }
    return bindings;
}

std::vector<LogicalType> ScanPlan::Types() const
{
    std::vector<LogicalType> types;
    for (const std::uint32_t column : columns_)
    {
        types.push_back(column == kRowIdColumn ? LogicalType::BigInt()
                                               : table_->Columns()[column].type);
    }
    return types;
}

std::vector<ExprPtr *> ScanPlan::Expressions()
{
    std::vector<ExprPtr *> exprs;
    filters_.AddPointers(exprs);
    // The access's values too: in a correlated subquery they read the enclosing row, whose
    // columns projection pushdown must keep (and other passes rewrite).
    if (access_ && access_->reads_outer)
    {
        access_->equal.AddPointers(exprs);
        access_->in.AddPointers(exprs);
        for (ExprSlot *slot : {&access_->low, &access_->high})
        {
            if (*slot)
            {
                exprs.push_back(&slot->Get());
            }
        }
        for (ZoneCondition &zone : access_->zones)
        {
            for (ExprSlot *slot : {&zone.low, &zone.high})
            {
                if (*slot)
                {
                    exprs.push_back(&slot->Get());
                }
            }
        }
    }
    return exprs;
}

std::string ScanPlan::Describe() const
{
    std::string text = "Scan " + table_->Name();
    if (alias_ != table_->Name())
    {
        text += " AS " + alias_;
    }
    text += " [";
    for (std::size_t i = 0; i < columns_.size(); ++i)
    {
        text += (i > 0 ? ", " : "") + (columns_[i] == kRowIdColumn
                                           ? std::string("rowid")
                                           : table_->Columns()[columns_[i]].name);
    }
    text += "]";
    for (std::size_t i = 0; i < filters_.size(); ++i)
    {
        text += (i == 0 ? " WHERE " : " AND ") + filters_[i].ToString();
    }
    if (access_)
    {
        text += " " + access_->ToString(*table_);
    }
    return text;
}

std::string IndexAccess::ToString(const Table &table) const
{
    const IndexSchema &schema = index->Schema();
    const auto column = [&](std::size_t i) { return table.Columns()[schema.columns[i]].name; };
    std::vector<std::string> parts;
    for (std::size_t i = 0; i < equal.size(); ++i)
    {
        parts.push_back(column(i) + " = " + equal[i].ToString());
    }
    const std::size_t next = equal.size();
    if (in.size() > 0)
    {
        parts.push_back(column(next) + " IN (" + in.ToString() + ")");
    }
    if (low)
    {
        parts.push_back(column(next) + (low_inclusive ? " >= " : " > ") + low->ToString());
    }
    if (high)
    {
        parts.push_back(column(next) + (high_inclusive ? " <= " : " < ") + high->ToString());
    }
    for (const ZoneCondition &zone : zones)
    {
        if (zone.low)
        {
            parts.push_back(column(zone.column) + (zone.low_inclusive ? " >= " : " > ") +
                            zone.low->ToString());
        }
        if (zone.high)
        {
            parts.push_back(column(zone.column) + (zone.high_inclusive ? " <= " : " < ") +
                            zone.high->ToString());
        }
    }
    std::string text = "USING " +
                       std::string(schema.kind == IndexKind::kZoneMap ? "ZONES " : "INDEX ") +
                       schema.name + " (";
    for (std::size_t i = 0; i < parts.size(); ++i)
    {
        text += (i > 0 ? ", " : "") + parts[i];
    }
    return text + ")" + IndexOrderText(order);
}

ValuesPlan::ValuesPlan(std::vector<ExprList> rows, std::vector<LogicalType> types,
                       std::uint32_t table_index)
    : rows_(std::move(rows)), types_(std::move(types)), table_index_(table_index)
{
}

std::vector<ColumnBinding> ValuesPlan::Bindings() const
{
    return Numbered(table_index_, types_.size());
}

std::vector<ExprPtr *> ValuesPlan::Expressions()
{
    std::vector<ExprPtr *> exprs;
    for (ExprList &row : rows_)
    {
        row.AddPointers(exprs);
    }
    return exprs;
}

std::string ValuesPlan::Describe() const
{
    std::string text = "Values ";
    for (std::size_t i = 0; i < rows_.size(); ++i)
    {
        text += (i > 0 ? ", (" : "(") + rows_[i].ToString() + ")";
    }
    return text;
}

FilterPlan::FilterPlan(PlanPtr child, ExprPtr condition)
    : PlanNode(One(std::move(child))), condition_(std::move(condition))
{
}

std::string FilterPlan::Describe() const
{
    return "Filter " + condition_->ToString();
}

ProjectPlan::ProjectPlan(PlanPtr child, std::vector<ExprPtr> exprs, std::uint32_t table_index)
    : PlanNode(One(std::move(child))), exprs_(std::move(exprs)), table_index_(table_index)
{
}

std::vector<ColumnBinding> ProjectPlan::Bindings() const
{
    return Numbered(table_index_, exprs_.size());
}

std::vector<ExprPtr *> ProjectPlan::Expressions()
{
    std::vector<ExprPtr *> exprs;
    exprs_.AddPointers(exprs);
    return exprs;
}

std::string ProjectPlan::Describe() const
{
    return "Project " + exprs_.ToString();
}

AggregatePlan::AggregatePlan(PlanPtr child, std::vector<ExprPtr> groups,
                             std::vector<ExprPtr> aggregates, std::uint32_t group_index,
                             std::uint32_t aggregate_index)
    : PlanNode(One(std::move(child))), groups_(std::move(groups)),
      aggregates_(std::move(aggregates)), group_index_(group_index),
      aggregate_index_(aggregate_index)
{
}

std::vector<ColumnBinding> AggregatePlan::Bindings() const
{
    std::vector<ColumnBinding> bindings = Numbered(group_index_, groups_.size());
    for (const ColumnBinding &binding : Numbered(aggregate_index_, aggregates_.size()))
    {
        bindings.push_back(binding);
    }
    return bindings;
}

std::vector<LogicalType> AggregatePlan::Types() const
{
    std::vector<LogicalType> types = groups_.Types();
    for (const LogicalType &type : aggregates_.Types())
    {
        types.push_back(type);
    }
    return types;
}

std::vector<ExprPtr *> AggregatePlan::Expressions()
{
    std::vector<ExprPtr *> exprs;
    groups_.AddPointers(exprs);
    aggregates_.AddPointers(exprs);
    return exprs;
}

std::string AggregatePlan::Describe() const
{
    std::string text = "Aggregate";
    if (aggregates_.size() > 0)
    {
        text += " " + aggregates_.ToString();
    }
    if (groups_.size() > 0)
    {
        text += " BY " + groups_.ToString();
    }
    return text;
}

std::string_view JoinKindName(JoinKind kind) noexcept
{
    switch (kind)
    {
    case JoinKind::kInner:
        return "InnerJoin";
    case JoinKind::kLeft:
        return "LeftJoin";
    case JoinKind::kRight:
        return "RightJoin";
    case JoinKind::kFull:
        return "FullJoin";
    case JoinKind::kCross:
        return "CrossJoin";
    case JoinKind::kSemi:
        return "SemiJoin";
    case JoinKind::kAnti:
        return "AntiJoin";
    }
    return "Join";
}

JoinPlan::JoinPlan(JoinKind join, PlanPtr left, PlanPtr right, ExprPtr condition)
    : PlanNode(Two(std::move(left), std::move(right))), join_(join),
      condition_(std::move(condition))
{
}

std::vector<ColumnBinding> JoinPlan::Bindings() const
{
    std::vector<ColumnBinding> bindings = Child(0).Bindings();
    if (join_ == JoinKind::kSemi || join_ == JoinKind::kAnti)
    {
        return bindings;
    }
    for (const ColumnBinding &binding : Child(1).Bindings())
    {
        bindings.push_back(binding);
    }
    return bindings;
}

std::vector<LogicalType> JoinPlan::Types() const
{
    std::vector<LogicalType> types = Child(0).Types();
    if (join_ == JoinKind::kSemi || join_ == JoinKind::kAnti)
    {
        return types;
    }
    for (const LogicalType &type : Child(1).Types())
    {
        types.push_back(type);
    }
    return types;
}

std::vector<ExprPtr *> JoinPlan::Expressions()
{
    if (!condition_)
    {
        return {};
    }
    return {&condition_.Get()};
}

std::string JoinPlan::Describe() const
{
    std::string text(JoinKindName(join_));
    if (condition_)
    {
        text += " ON " + condition_->ToString();
    }
    if (build_left_)
    {
        text += " HASHING LEFT";
    }
    if (lookup_index_ != nullptr)
    {
        text += " USING INDEX " + lookup_index_->Schema().name + IndexOrderText(lookup_order_);
        if (lookup_cap_ > 0)
        {
            text += ", FIRST " + std::to_string(lookup_cap_) + " EACH";
        }
    }
    return text;
}

SortPlan::SortPlan(PlanPtr child, std::vector<SortKey> keys)
    : PlanNode(One(std::move(child))), keys_(std::move(keys))
{
}

std::vector<ExprPtr *> SortPlan::Expressions()
{
    std::vector<ExprPtr *> exprs;
    for (SortKey &key : keys_)
    {
        exprs.push_back(&key.expr.Get());
    }
    return exprs;
}

std::string SortPlan::Describe() const
{
    std::string text = "Sort ";
    for (std::size_t i = 0; i < keys_.size(); ++i)
    {
        const SortKey &key = keys_[i];
        text += (i > 0 ? ", " : "") + key.expr->ToString() + (key.descending ? " DESC" : "");
        // NULLs are the smallest values, so they come first ascending and last descending.
        if (key.nulls_first == key.descending)
        {
            text += key.nulls_first ? " NULLS FIRST" : " NULLS LAST";
        }
    }
    if (sorted_prefix_ > 0)
    {
        text += " (" + std::to_string(sorted_prefix_) + " IN ORDER)";
    }
    return text;
}

LimitPlan::LimitPlan(PlanPtr child, std::optional<std::uint64_t> limit, std::uint64_t offset)
    : PlanNode(One(std::move(child))), limit_(limit), offset_(offset)
{
}

std::string LimitPlan::Describe() const
{
    std::string text = "Limit";
    if (limit_)
    {
        text += " " + std::to_string(*limit_);
    }
    if (offset_ > 0)
    {
        text += " OFFSET " + std::to_string(offset_);
    }
    return text;
}

DistinctPlan::DistinctPlan(PlanPtr child) : PlanNode(One(std::move(child))) {}

SetOperationPlan::SetOperationPlan(SetOpKind op, bool all, PlanPtr left, PlanPtr right,
                                   std::uint32_t table_index)
    : PlanNode(Two(std::move(left), std::move(right))), op_(op), all_(all),
      table_index_(table_index)
{
}

std::vector<ColumnBinding> SetOperationPlan::Bindings() const
{
    return Numbered(table_index_, Child(0).Types().size());
}

std::string SetOperationPlan::Describe() const
{
    const char *name = op_ == SetOpKind::kUnion       ? "Union"
                       : op_ == SetOpKind::kIntersect ? "Intersect"
                                                      : "Except";
    return std::string(name) + (all_ ? "All" : "");
}

InsertPlan::InsertPlan(Table &table, PlanPtr child, std::uint32_t table_index)
    : PlanNode(One(std::move(child))), table_(&table), table_index_(table_index)
{
}

std::vector<ColumnBinding> InsertPlan::Bindings() const
{
    return Numbered(table_index_, table_->Columns().size());
}

std::vector<LogicalType> InsertPlan::Types() const
{
    return table_->ColumnTypes();
}

std::string InsertPlan::Describe() const
{
    return "Insert " + table_->Name();
}

UpdatePlan::UpdatePlan(Table &table, PlanPtr child, std::uint32_t table_index,
                       std::vector<std::uint32_t> written)
    : PlanNode(One(std::move(child))), table_(&table), table_index_(table_index),
      written_(std::move(written))
{
}

std::vector<ColumnBinding> UpdatePlan::Bindings() const
{
    return Numbered(table_index_, table_->Columns().size());
}

std::vector<LogicalType> UpdatePlan::Types() const
{
    return table_->ColumnTypes();
}

std::string UpdatePlan::Describe() const
{
    return "Update " + table_->Name();
}

DeletePlan::DeletePlan(Table &table, PlanPtr child, std::uint32_t table_index)
    : PlanNode(One(std::move(child))), table_(&table), table_index_(table_index)
{
}

std::vector<ColumnBinding> DeletePlan::Bindings() const
{
    return Numbered(table_index_, table_->Columns().size());
}

std::vector<LogicalType> DeletePlan::Types() const
{
    return table_->ColumnTypes();
}

std::string DeletePlan::Describe() const
{
    return "Delete " + table_->Name();
}

std::string ExplainPlan(const LogicalPlan &plan)
{
    std::string out;
    Explain(plan, 0, out);
    return out;
}

} // namespace mapsql
