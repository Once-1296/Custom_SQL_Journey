#include "planner/optimizer.h"

#include "common/casting.h"
#include "execution/expression_executor.h"

#include <algorithm>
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

bool IsFoldable(const BoundExpr &expr)
{
    bool foldable = true;
    ForEachExpr(expr,
                [&](const BoundExpr &node)
                {
                    switch (node.Kind())
                    {
                    case BoundExprKind::kColumnRef:
                    case BoundExprKind::kSubquery:
                    case BoundExprKind::kUserCall:
                    case BoundExprKind::kAggregate:
                        foldable = false;
                        break;
                    default:
                        break;
                    }
                });
    return foldable;
}

void FoldExpression(ExprPtr &expr)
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
        subquery->SetPlan(Optimize(subquery->TakePlan()));
    }
    for (ExprPtr &child : expr->MutableChildren())
    {
        FoldExpression(child);
    }
}

void FoldPlan(LogicalPlan &plan)
{
    for (ExprPtr *slot : plan.Expressions())
    {
        FoldExpression(*slot);
    }
    for (const PlanPtr &child : plan.Children())
    {
        FoldPlan(*child);
    }
}

// ----- Predicate pushdown ---------------------------------------------------------------------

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

} // namespace

PlanPtr Optimize(PlanPtr plan)
{
    FoldPlan(*plan);
    plan = PushDown(std::move(plan), {});
    Prune(*plan, AllOf(*plan));
    return plan;
}

} // namespace mapsql
