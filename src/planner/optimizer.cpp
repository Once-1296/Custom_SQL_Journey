#include "planner/optimizer.h"

#include "catalog/database.h"
#include "common/casting.h"
#include "execution/expression_executor.h"

#include <algorithm>
#include <cstddef>
#include <set>

namespace mapsql
{
namespace
{

using BindingSet = std::set<ColumnBinding>;

void UsedBindings(const BoundExpr &expr, BindingSet &out, std::uint32_t depth = 0);

void UsedBindingsOfPlan(const LogicalPlan &plan, BindingSet &out, std::uint32_t depth)
{
    // Expressions() only hands out slots; nothing is changed through them here.
    for (ExprPtr *slot : const_cast<LogicalPlan &>(plan).Expressions())
    {
        UsedBindings(**slot, out, depth);
    }
    for (const PlanPtr &child : plan.Children())
    {
        UsedBindingsOfPlan(*child, out, depth);
    }
}

// The columns an expression reads from the row it is evaluated on: its column references of
// depth 0, and those of the subqueries inside it that reach out to this row.
void UsedBindings(const BoundExpr &expr, BindingSet &out, std::uint32_t depth)
{
    if (const auto *ref = dyn_cast<BoundColumnRef>(&expr))
    {
        if (ref->Depth() == depth)
        {
            out.insert(ref->Binding());
        }
        return;
    }
    if (const auto *subquery = dyn_cast<BoundSubquery>(&expr))
    {
        UsedBindingsOfPlan(subquery->Plan(), out, depth + 1);
    }
    for (const ExprPtr &child : expr.Children())
    {
        UsedBindings(*child, out, depth);
    }
}

BindingSet Used(const BoundExpr &expr)
{
    BindingSet used;
    UsedBindings(expr, used);
    return used;
}

bool Covers(const std::vector<ColumnBinding> &bindings, const BindingSet &used)
{
    return std::all_of(
        used.begin(), used.end(), [&](const ColumnBinding &binding)
        { return std::find(bindings.begin(), bindings.end(), binding) != bindings.end(); });
}

bool HasSubquery(const BoundExpr &expr)
{
    bool found = false;
    ForEachExpr(expr, [&](const BoundExpr &node) { found = found || isa<BoundSubquery>(&node); });
    return found;
}

bool IsTrueConstant(const BoundExpr &expr)
{
    const auto *constant = dyn_cast<BoundConstant>(&expr);
    return constant != nullptr && !constant->GetValue().IsNull() &&
           constant->GetValue().Type().Id() == TypeId::kBoolean &&
           constant->GetValue().GetBoolean();
}

// ----- Constant folding, and optimizing subqueries --------------------------------------------

void FoldExpression(ExprPtr &expr, const OptimizeOptions &options)
{
    if (!isa<BoundConstant>(expr.get()) && IsFoldable(*expr))
    {
        ExecutionContext context;
        Result<Value> value = EvaluateConstant(*expr, context);
        if (value.IsOk())
        {
            expr = std::make_unique<BoundConstant>(std::move(*value), expr->Span());
            return;
        }
        // It fails: perhaps no row ever needs it. Fold what can be folded inside.
    }
    if (auto *subquery = dyn_cast<BoundSubquery>(expr.get()))
    {
        subquery->SetPlan(Optimize(subquery->TakePlan(), options));
    }
    for (ExprPtr &child : expr->MutableChildren())
    {
        FoldExpression(child, options);
    }
}

void FoldPlan(LogicalPlan &plan, const OptimizeOptions &options)
{
    for (ExprPtr *slot : plan.Expressions())
    {
        FoldExpression(*slot, options);
    }
    for (const PlanPtr &child : plan.Children())
    {
        FoldPlan(*child, options);
    }
}

// ----- Predicate pushdown ---------------------------------------------------------------------

void SplitDisjunction(ExprPtr expr, std::vector<ExprPtr> &out)
{
    if (auto *binary = dyn_cast<BoundBinary>(expr.get());
        binary != nullptr && binary->Op() == BinaryOp::kOr)
    {
        std::vector<ExprPtr> &children = binary->MutableChildren();
        SplitDisjunction(std::move(children[0]), out);
        SplitDisjunction(std::move(children[1]), out);
        return;
    }
    out.push_back(std::move(expr));
}

// Whether two conditions are the same, also when one is `a = b` and the other `b = a`.
bool SameCondition(const BoundExpr &a, const BoundExpr &b)
{
    if (a.Equals(b))
    {
        return true;
    }
    const auto *x = dyn_cast<BoundBinary>(&a);
    const auto *y = dyn_cast<BoundBinary>(&b);
    if (x == nullptr || y == nullptr || x->Op() != y->Op())
    {
        return false;
    }
    switch (x->Op())
    {
    case BinaryOp::kEqual:
    case BinaryOp::kNotEqual:
    case BinaryOp::kIsDistinctFrom:
    case BinaryOp::kIsNotDistinctFrom:
        return x->Child(0).Equals(y->Child(1)) && x->Child(1).Equals(y->Child(0));
    default:
        return false;
    }
}

// Takes out of each OR the conditions every branch of it has, as conditions of their own:
// (a AND b) OR (a AND c) is a AND (b OR c), in SQL's three-valued logic too. A join key that each
// branch repeats (TPC-H's Q19) then joins by hash instead of pairing every row with every row.
void FactorDisjunctions(std::vector<ExprPtr> &conditions)
{
    std::vector<ExprPtr> factored;
    for (ExprPtr &condition : conditions)
    {
        const auto *top = dyn_cast<BoundBinary>(condition.get());
        if (top == nullptr || top->Op() != BinaryOp::kOr)
        {
            continue;
        }
        std::vector<ExprPtr> branches;
        SplitDisjunction(std::move(condition), branches);
        std::vector<std::vector<ExprPtr>> parts(branches.size());
        for (std::size_t b = 0; b < branches.size(); ++b)
        {
            SplitConjunction(std::move(branches[b]), parts[b]);
        }
        std::vector<ExprPtr> common;
        for (std::size_t k = 0; k < parts[0].size();)
        {
            std::vector<std::size_t> at(parts.size(), 0); // where each branch has it
            bool everywhere = true;
            for (std::size_t b = 1; b < parts.size() && everywhere; ++b)
            {
                const auto found =
                    std::find_if(parts[b].begin(), parts[b].end(), [&](const ExprPtr &part)
                                 { return SameCondition(*part, *parts[0][k]); });
                everywhere = found != parts[b].end();
                at[b] = static_cast<std::size_t>(found - parts[b].begin());
            }
            if (!everywhere)
            {
                ++k;
                continue;
            }
            for (std::size_t b = 1; b < parts.size(); ++b)
            {
                parts[b].erase(parts[b].begin() + static_cast<std::ptrdiff_t>(at[b]));
            }
            common.push_back(std::move(parts[0][k]));
            parts[0].erase(parts[0].begin() + static_cast<std::ptrdiff_t>(k));
        }
        // A branch left with nothing is TRUE, and so is the OR: only the common part remains.
        const bool any_empty = std::any_of(parts.begin(), parts.end(),
                                           [](const std::vector<ExprPtr> &p) { return p.empty(); });
        ExprPtr rest;
        if (!any_empty)
        {
            for (std::vector<ExprPtr> &branch : parts)
            {
                ExprPtr joined = JoinConjunction(std::move(branch));
                rest =
                    rest == nullptr
                        ? std::move(joined)
                        : std::make_unique<BoundBinary>(BinaryOp::kOr, std::move(rest),
                                                        std::move(joined), LogicalType::Boolean());
            }
        }
        condition = std::move(rest);
        for (ExprPtr &part : common)
        {
            factored.push_back(std::move(part));
        }
    }
    std::erase_if(conditions, [](const ExprPtr &condition) { return condition == nullptr; });
    for (ExprPtr &part : factored)
    {
        conditions.push_back(std::move(part));
    }
}

PlanPtr WithFilter(PlanPtr plan, std::vector<ExprPtr> conditions)
{
    std::vector<ExprPtr> kept;
    for (ExprPtr &condition : conditions)
    {
        if (!IsTrueConstant(*condition))
        {
            kept.push_back(std::move(condition));
        }
    }
    if (kept.empty())
    {
        return plan;
    }
    return std::make_unique<FilterPlan>(std::move(plan), JoinConjunction(std::move(kept)));
}

// Replaces references to `bindings` with copies of the matching `exprs` (a projection's or an
// aggregate's group expressions), so a condition above the node can move below it.
void Substitute(ExprPtr &expr, const std::vector<ColumnBinding> &bindings,
                const std::vector<ExprPtr> &exprs)
{
    if (const auto *ref = dyn_cast<BoundColumnRef>(expr.get()); ref && ref->Depth() == 0)
    {
        for (std::size_t i = 0; i < bindings.size(); ++i)
        {
            if (bindings[i] == ref->Binding())
            {
                expr = exprs[i]->Clone();
                return;
            }
        }
        return;
    }
    for (ExprPtr &child : expr->MutableChildren())
    {
        Substitute(child, bindings, exprs);
    }
}

PlanPtr PushDown(PlanPtr plan, std::vector<ExprPtr> conditions);

// Pushes nothing into each child of a node conditions can't pass, and puts them above it.
PlanPtr StopAt(PlanPtr plan, std::vector<ExprPtr> conditions)
{
    for (PlanPtr &child : plan->MutableChildren())
    {
        child = PushDown(std::move(child), {});
    }
    return WithFilter(std::move(plan), std::move(conditions));
}

PlanPtr PushIntoJoin(PlanPtr plan, std::vector<ExprPtr> conditions)
{
    auto &join = *cast<JoinPlan>(plan.get());
    const std::vector<ColumnBinding> left_bindings = join.Child(0).Bindings();
    const std::vector<ColumnBinding> right_bindings = join.Child(1).Bindings();
    JoinKind kind = join.Join();
    std::vector<ExprPtr> left;
    std::vector<ExprPtr> right;
    std::vector<ExprPtr> on;
    std::vector<ExprPtr> above;
    // Conditions from above the join (WHERE) can go into a side whose rows the join never makes
    // up: either side of an inner or cross join, the left of a LEFT JOIN, the right of a RIGHT.
    const bool left_ok =
        kind == JoinKind::kInner || kind == JoinKind::kCross || kind == JoinKind::kLeft;
    const bool right_ok =
        kind == JoinKind::kInner || kind == JoinKind::kCross || kind == JoinKind::kRight;
    for (ExprPtr &condition : conditions)
    {
        const BindingSet used = Used(*condition);
        if (left_ok && Covers(left_bindings, used))
        {
            left.push_back(std::move(condition));
        }
        else if (right_ok && Covers(right_bindings, used))
        {
            right.push_back(std::move(condition));
        }
        else if (kind == JoinKind::kInner || kind == JoinKind::kCross)
        {
            on.push_back(std::move(condition));
        }
        else
        {
            above.push_back(std::move(condition));
        }
    }
    // The ON condition's parts can filter the side that must match: either side of an inner
    // join, the right of a LEFT JOIN, the left of a RIGHT JOIN.
    std::vector<ExprPtr> parts;
    if (ExprPtr &existing = join.MutableCondition(); existing != nullptr)
    {
        SplitConjunction(std::move(existing), parts);
        FactorDisjunctions(parts);
    }
    for (ExprPtr &part : parts)
    {
        const BindingSet used = Used(*part);
        if ((kind == JoinKind::kInner || kind == JoinKind::kRight) && Covers(left_bindings, used) &&
            !used.empty())
        {
            left.push_back(std::move(part));
        }
        else if ((kind == JoinKind::kInner || kind == JoinKind::kLeft) &&
                 Covers(right_bindings, used) && !used.empty())
        {
            right.push_back(std::move(part));
        }
        else
        {
            on.push_back(std::move(part));
        }
    }
    if (kind == JoinKind::kCross && !on.empty())
    {
        kind = JoinKind::kInner;
        join.SetJoin(kind);
    }
    std::vector<ExprPtr> kept_on;
    for (ExprPtr &part : on)
    {
        if (!IsTrueConstant(*part))
        {
            kept_on.push_back(std::move(part));
        }
    }
    join.MutableCondition() = JoinConjunction(std::move(kept_on));
    if (join.Condition() == nullptr && kind == JoinKind::kInner)
    {
        join.SetJoin(JoinKind::kCross);
    }
    std::vector<PlanPtr> &children = join.MutableChildren();
    children[0] = PushDown(std::move(children[0]), std::move(left));
    children[1] = PushDown(std::move(children[1]), std::move(right));
    return WithFilter(std::move(plan), std::move(above));
}

PlanPtr PushDown(PlanPtr plan, std::vector<ExprPtr> conditions)
{
    switch (plan->Kind())
    {
    case PlanKind::kFilter:
    {
        auto &filter = *cast<FilterPlan>(plan.get());
        SplitConjunction(std::move(filter.MutableCondition()), conditions);
        FactorDisjunctions(conditions);
        return PushDown(std::move(plan->MutableChildren()[0]), std::move(conditions));
    }
    case PlanKind::kScan:
    {
        auto &scan = *cast<ScanPlan>(plan.get());
        for (ExprPtr &condition : conditions)
        {
            if (!IsTrueConstant(*condition))
            {
                scan.Filters().Get().push_back(std::move(condition));
            }
        }
        return plan;
    }
    case PlanKind::kProject:
    {
        auto &project = *cast<ProjectPlan>(plan.get());
        const std::vector<ColumnBinding> bindings = project.Bindings();
        bool computes_subqueries = false;
        for (const ExprPtr &expr : project.Exprs().Get())
        {
            computes_subqueries = computes_subqueries || HasSubquery(*expr);
        }
        std::vector<ExprPtr> below;
        std::vector<ExprPtr> above;
        for (ExprPtr &condition : conditions)
        {
            if (HasSubquery(*condition) || computes_subqueries)
            {
                above.push_back(std::move(condition));
                continue;
            }
            Substitute(condition, bindings, project.Exprs().Get());
            below.push_back(std::move(condition));
        }
        plan->MutableChildren()[0] =
            PushDown(std::move(plan->MutableChildren()[0]), std::move(below));
        return WithFilter(std::move(plan), std::move(above));
    }
    case PlanKind::kSort:
    case PlanKind::kDistinct:
        plan->MutableChildren()[0] =
            PushDown(std::move(plan->MutableChildren()[0]), std::move(conditions));
        return plan;
    case PlanKind::kAggregate:
    {
        auto &aggregate = *cast<AggregatePlan>(plan.get());
        const std::vector<ColumnBinding> all = aggregate.Bindings();
        const std::vector<ColumnBinding> groups(
            all.begin(), all.begin() + static_cast<long>(aggregate.Groups().size()));
        bool groups_have_subqueries = false;
        for (const ExprPtr &group : aggregate.Groups().Get())
        {
            groups_have_subqueries = groups_have_subqueries || HasSubquery(*group);
        }
        std::vector<ExprPtr> below;
        std::vector<ExprPtr> above;
        for (ExprPtr &condition : conditions)
        {
            // Only a condition on the group columns alone means the same per input row; with no
            // GROUP BY, the empty input still makes a row, which a pushed filter can't remove.
            const BindingSet used = Used(*condition);
            if (!groups.empty() && !used.empty() && Covers(groups, used) &&
                !HasSubquery(*condition) && !groups_have_subqueries)
            {
                Substitute(condition, groups, aggregate.Groups().Get());
                below.push_back(std::move(condition));
            }
            else
            {
                above.push_back(std::move(condition));
            }
        }
        plan->MutableChildren()[0] =
            PushDown(std::move(plan->MutableChildren()[0]), std::move(below));
        return WithFilter(std::move(plan), std::move(above));
    }
    case PlanKind::kJoin:
        return PushIntoJoin(std::move(plan), std::move(conditions));
    case PlanKind::kValues:
    case PlanKind::kSingleRow:
    case PlanKind::kLimit:
    case PlanKind::kSetOperation:
    case PlanKind::kInsert:
    case PlanKind::kUpdate:
    case PlanKind::kDelete:
        return StopAt(std::move(plan), std::move(conditions));
    }
    return StopAt(std::move(plan), std::move(conditions));
}

// ----- Projection pushdown --------------------------------------------------------------------

BindingSet AllOf(const LogicalPlan &plan)
{
    const std::vector<ColumnBinding> bindings = plan.Bindings();
    return BindingSet(bindings.begin(), bindings.end());
}

void AddUsed(LogicalPlan &plan, BindingSet &needed)
{
    for (ExprPtr *slot : plan.Expressions())
    {
        UsedBindings(**slot, needed);
    }
}

// Makes each scan below `plan` read only the columns in `required` or used on the way down.
void Prune(LogicalPlan &plan, BindingSet required)
{
    switch (plan.Kind())
    {
    case PlanKind::kScan:
    {
        auto &scan = *cast<ScanPlan>(&plan);
        AddUsed(plan, required);
        std::vector<std::uint32_t> &columns = scan.MutableColumns();
        std::erase_if(columns, [&](std::uint32_t column)
                      { return !required.contains({scan.TableIndex(), column}); });
        return;
    }
    case PlanKind::kProject:
    case PlanKind::kAggregate:
    {
        // These compute every one of their columns from their input's.
        BindingSet needed;
        AddUsed(plan, needed);
        Prune(plan.MutableChild(0), std::move(needed));
        return;
    }
    case PlanKind::kFilter:
    case PlanKind::kSort:
    case PlanKind::kLimit:
    case PlanKind::kJoin:
        AddUsed(plan, required);
        for (const PlanPtr &child : plan.Children())
        {
            Prune(*child, required);
        }
        return;
    case PlanKind::kDistinct:
    case PlanKind::kSetOperation:
    case PlanKind::kInsert:
    case PlanKind::kUpdate:
    case PlanKind::kDelete:
        // These need every column of their input, by position.
        for (const PlanPtr &child : plan.Children())
        {
            Prune(*child, AllOf(*child));
        }
        return;
    case PlanKind::kValues:
    case PlanKind::kSingleRow:
        return;
    }
}

// ----- Index selection ------------------------------------------------------------------------

// A scan filter an index can use: column op constant, or column IN (constants).
struct Sargable
{
    std::uint32_t column = 0; // the table's
    BinaryOp op = BinaryOp::kEqual;
    std::vector<const BoundExpr *> values; // one, or an IN list's
    bool in = false;
    // The filter it is, and whether an index finding the value finds exactly the rows the filter
    // keeps: `column = value` on the column itself, of a type whose equal values have equal keys
    // (not REAL or DOUBLE, whose NaN and -0 compare unlike their keys).
    const BoundExpr *filter = nullptr;
    bool exact = false;
};

bool ExactEquality(const BoundExpr &column, BinaryOp op)
{
    const auto *ref = dyn_cast<BoundColumnRef>(&column);
    return op == BinaryOp::kEqual && ref != nullptr && ref->Type().Id() != TypeId::kReal &&
           ref->Type().Id() != TypeId::kDouble;
}

// Whether a cast keeps both the order and the equality of values: comparing the cast values
// gives what comparing the originals would.
bool KeepsOrder(const LogicalType &from, const LogicalType &to)
{
    const auto width = [](TypeId id)
    {
        switch (id)
        {
        case TypeId::kSmallInt:
            return 1;
        case TypeId::kInteger:
            return 2;
        case TypeId::kBigInt:
            return 3;
        default:
            return 0;
        }
    };
    if (from == to || (from.IsText() && to.IsText()))
    {
        return true;
    }
    if (width(from.Id()) > 0 && width(to.Id()) >= width(from.Id()))
    {
        return true;
    }
    if (from.Id() == TypeId::kReal && to.Id() == TypeId::kDouble)
    {
        return true;
    }
    if (from.Id() == TypeId::kDecimal && to.Id() == TypeId::kDecimal)
    {
        return to.Scale() >= from.Scale() &&
               to.Precision() - to.Scale() >= from.Precision() - from.Scale();
    }
    if (width(from.Id()) > 0 && to.Id() == TypeId::kDecimal)
    {
        return to.Precision() - to.Scale() >= 19; // holds any 64-bit integer
    }
    return false;
}

// The table column `expr` reads, when it is a column of the scan (through such casts only).
std::optional<std::uint32_t> IndexableColumn(const BoundExpr &expr, std::uint32_t table_index)
{
    const BoundExpr *at = &expr;
    while (const auto *cast = dyn_cast<BoundCast>(at))
    {
        if (!KeepsOrder(cast->Child(0).Type(), cast->Type()))
        {
            return std::nullopt;
        }
        at = &cast->Child(0);
    }
    const auto *ref = dyn_cast<BoundColumnRef>(at);
    if (ref == nullptr || ref->Depth() != 0 || ref->Binding().table != table_index ||
        ref->Binding().column == kRowIdColumn)
    {
        return std::nullopt;
    }
    return ref->Binding().column;
}

BinaryOp Flipped(BinaryOp op)
{
    switch (op)
    {
    case BinaryOp::kLess:
        return BinaryOp::kGreater;
    case BinaryOp::kLessEqual:
        return BinaryOp::kGreaterEqual;
    case BinaryOp::kGreater:
        return BinaryOp::kLess;
    case BinaryOp::kGreaterEqual:
        return BinaryOp::kLessEqual;
    default:
        return op;
    }
}

// A value an index can look up: a constant, or a kept plan's parameter (perhaps cast), which the
// scan evaluates when it starts.
bool IsLookupValue(const BoundExpr &expr)
{
    if (isa<BoundConstant>(&expr) || isa<BoundParameter>(&expr))
    {
        return true;
    }
    const auto *cast_expr = dyn_cast<BoundCast>(&expr);
    return cast_expr != nullptr && isa<BoundParameter>(cast_expr->Child(0));
}

std::vector<Sargable> SargableFilters(const ScanPlan &scan)
{
    std::vector<Sargable> found;
    for (const ExprPtr &filter : scan.Filters().Get())
    {
        if (const auto *binary = dyn_cast<BoundBinary>(filter.get()))
        {
            switch (binary->Op())
            {
            case BinaryOp::kEqual:
            case BinaryOp::kLess:
            case BinaryOp::kLessEqual:
            case BinaryOp::kGreater:
            case BinaryOp::kGreaterEqual:
                break;
            default:
                continue;
            }
            const std::optional<std::uint32_t> left =
                IndexableColumn(binary->Child(0), scan.TableIndex());
            const std::optional<std::uint32_t> right =
                IndexableColumn(binary->Child(1), scan.TableIndex());
            if (left && IsLookupValue(binary->Child(1)))
            {
                found.push_back({*left,
                                 binary->Op(),
                                 {&binary->Child(1)},
                                 false,
                                 filter.get(),
                                 ExactEquality(binary->Child(0), binary->Op())});
            }
            else if (right && IsLookupValue(binary->Child(0)))
            {
                found.push_back({*right,
                                 Flipped(binary->Op()),
                                 {&binary->Child(0)},
                                 false,
                                 filter.get(),
                                 ExactEquality(binary->Child(1), binary->Op())});
            }
        }
        else if (const auto *in = dyn_cast<BoundInList>(filter.get());
                 in != nullptr && !in->IsNegated())
        {
            const std::optional<std::uint32_t> column =
                IndexableColumn(in->Child(0), scan.TableIndex());
            Sargable item{column.value_or(0), BinaryOp::kEqual, {}, true, filter.get(), false};
            bool constants = column.has_value();
            for (std::size_t i = 1; i < in->Children().size() && constants; ++i)
            {
                constants = IsLookupValue(in->Child(i));
                item.values.push_back(&in->Child(i));
            }
            if (constants)
            {
                found.push_back(std::move(item));
            }
        }
    }
    return found;
}

ExprSlot ConstantSlot(const BoundExpr *value)
{
    return ExprSlot(value->Clone());
}

// The best way into the table for these filters, if any index helps, with the filters that
// index applies exactly (which the scan needn't check again) in `covered`.
std::optional<IndexAccess> ChooseAccess(const ScanPlan &scan,
                                        std::vector<const BoundExpr *> &covered)
{
    covered.clear();
    const std::vector<Sargable> filters = SargableFilters(scan);
    if (filters.empty())
    {
        return std::nullopt;
    }
    const auto find = [&](std::uint32_t column, bool equality) -> const Sargable *
    {
        for (const Sargable &filter : filters)
        {
            if (filter.column == column && !filter.in &&
                (filter.op == BinaryOp::kEqual) == equality)
            {
                return &filter;
            }
        }
        return nullptr;
    };
    const auto find_in = [&](std::uint32_t column) -> const Sargable *
    {
        for (const Sargable &filter : filters)
        {
            if (filter.column == column && filter.in)
            {
                return &filter;
            }
        }
        return nullptr;
    };
    std::optional<IndexAccess> best;
    int best_score = 0;
    for (const std::unique_ptr<TableIndex> &index : scan.GetTable().Indexes())
    {
        const IndexSchema &schema = index->Schema();
        if (schema.kind == IndexKind::kZoneMap)
        {
            continue;
        }
        IndexAccess access;
        access.index = index.get();
        std::vector<const BoundExpr *> exact;
        std::size_t pinned = 0;
        while (pinned < schema.columns.size())
        {
            const Sargable *equal = find(schema.columns[pinned], true);
            if (equal == nullptr)
            {
                break;
            }
            access.equal.Get().push_back(equal->values[0]->Clone());
            if (equal->exact)
            {
                exact.push_back(equal->filter);
            }
            ++pinned;
        }
        bool narrowed = false;
        if (pinned < schema.columns.size())
        {
            const std::uint32_t next = schema.columns[pinned];
            if (const Sargable *in = find_in(next))
            {
                for (const BoundExpr *value : in->values)
                {
                    access.in.Get().push_back(value->Clone());
                }
                narrowed = true;
            }
            else if (schema.kind == IndexKind::kBTree)
            {
                for (const Sargable &filter : filters)
                {
                    if (filter.column != next || filter.in || filter.op == BinaryOp::kEqual)
                    {
                        continue;
                    }
                    const bool lower =
                        filter.op == BinaryOp::kGreater || filter.op == BinaryOp::kGreaterEqual;
                    ExprSlot &bound = lower ? access.low : access.high;
                    if (!bound)
                    {
                        bound = ConstantSlot(filter.values[0]);
                        (lower ? access.low_inclusive : access.high_inclusive) =
                            filter.op == BinaryOp::kGreaterEqual ||
                            filter.op == BinaryOp::kLessEqual;
                        narrowed = true;
                    }
                }
            }
        }
        const bool whole_key = pinned == schema.columns.size();
        if (schema.kind == IndexKind::kHash && !whole_key &&
            !(narrowed && pinned + 1 == schema.columns.size()))
        {
            continue; // a hash index finds whole keys only
        }
        if (pinned == 0 && !narrowed)
        {
            continue;
        }
        const int score = (whole_key && schema.unique ? 1000 : 0) + static_cast<int>(pinned) * 10 +
                          (narrowed ? 5 : 0) + (whole_key ? 1 : 0);
        if (score > best_score)
        {
            best_score = score;
            best = std::move(access);
            covered = std::move(exact);
        }
    }
    if (best)
    {
        return best;
    }
    // No index finds the rows: a zone map may still let the scan skip row groups.
    for (const std::unique_ptr<TableIndex> &index : scan.GetTable().Indexes())
    {
        const IndexSchema &schema = index->Schema();
        if (schema.kind != IndexKind::kZoneMap)
        {
            continue;
        }
        IndexAccess access;
        access.index = index.get();
        for (std::size_t c = 0; c < schema.columns.size(); ++c)
        {
            for (const Sargable &filter : filters)
            {
                if (filter.column != schema.columns[c] || filter.in)
                {
                    continue;
                }
                ZoneCondition zone;
                zone.column = c;
                const bool inclusive =
                    filter.op != BinaryOp::kLess && filter.op != BinaryOp::kGreater;
                if (filter.op != BinaryOp::kLess && filter.op != BinaryOp::kLessEqual)
                {
                    zone.low = ConstantSlot(filter.values[0]);
                    zone.low_inclusive = inclusive;
                }
                if (filter.op != BinaryOp::kGreater && filter.op != BinaryOp::kGreaterEqual)
                {
                    zone.high = ConstantSlot(filter.values[0]);
                    zone.high_inclusive = inclusive;
                }
                access.zones.push_back(std::move(zone));
            }
        }
        if (!access.zones.empty())
        {
            return access;
        }
    }
    return std::nullopt;
}

void ChooseIndexes(LogicalPlan &plan)
{
    if (auto *scan = dyn_cast<ScanPlan>(&plan))
    {
        std::vector<const BoundExpr *> covered;
        scan->SetAccess(ChooseAccess(*scan, covered));
        std::erase_if(
            scan->Filters().Get(), [&](const ExprPtr &filter)
            { return std::find(covered.begin(), covered.end(), filter.get()) != covered.end(); });
    }
    // Subqueries' plans were optimized, indexes and all, when their expressions were folded.
    for (const PlanPtr &child : plan.Children())
    {
        ChooseIndexes(*child);
    }
}

} // namespace

PlanPtr Optimize(PlanPtr plan, const OptimizeOptions &options)
{
    FoldPlan(*plan, options);
    plan = PushDown(std::move(plan), {});
    // Before pruning, so that a column only a filter the index applies needed isn't read.
    if (options.use_indexes)
    {
        ChooseIndexes(*plan);
    }
    Prune(*plan, AllOf(*plan));
    return plan;
}

} // namespace mapsql
