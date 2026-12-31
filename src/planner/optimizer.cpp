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

// Whether any expression of `plan` or of a plan below it holds a subquery.
bool PlanHasSubquery(const LogicalPlan &plan)
{
    for (ExprPtr *slot : const_cast<LogicalPlan &>(plan).Expressions())
    {
        if (HasSubquery(**slot))
        {
            return true;
        }
    }
    return std::any_of(plan.Children().begin(), plan.Children().end(),
                       [](const PlanPtr &child) { return PlanHasSubquery(*child); });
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

// ----- Decorrelation --------------------------------------------------------------------------
//
// A correlated subquery runs again for every row of the query around it, which makes a query
// quadratic. Where its correlation is a conjunct of its WHERE (or of an inner join's ON), the
// subquery can instead run once, joined to the outer rows on that conjunct:
//
// - [NOT] EXISTS (SELECT ... FROM r WHERE r.k = o.k AND ...), a conjunct of a WHERE, becomes a
//   semi (anti) join of the outer rows with r on r.k = o.k;
// - o.x < (SELECT agg(...) FROM r WHERE r.k = o.k AND ...), with correlation only through such
//   equalities, becomes a left join with (SELECT r.k, agg(...) FROM r WHERE ... GROUP BY r.k)
//   on the keys, the subquery replaced by the aggregate's column. A group no outer key finds
//   gives NULL, as the subquery over no rows does; count, which gives 0 there, stays as it is.

// Gives out table indexes no node of the statement uses yet.
class IndexSource
{
public:
    explicit IndexSource(const LogicalPlan &plan) { See(plan); }
    std::uint32_t Next() noexcept { return next_++; }

private:
    void Take(std::uint32_t index) noexcept { next_ = std::max(next_, index + 1); }
    void See(const BoundExpr &expr)
    {
        if (const auto *ref = dyn_cast<BoundColumnRef>(&expr))
        {
            Take(ref->Binding().table);
        }
        if (const auto *subquery = dyn_cast<BoundSubquery>(&expr))
        {
            See(subquery->Plan());
        }
        for (const ExprPtr &child : expr.Children())
        {
            See(*child);
        }
    }
    void See(const LogicalPlan &plan)
    {
        // The index a node numbers its own columns with, if it has one (Bindings() would say, but
        // it is built afresh on each call, through every child of a join or filter).
        switch (plan.Kind())
        {
        case PlanKind::kScan:
            Take(cast<ScanPlan>(&plan)->TableIndex());
            break;
        case PlanKind::kAggregate:
            Take(cast<AggregatePlan>(&plan)->GroupIndex());
            Take(cast<AggregatePlan>(&plan)->AggregateIndex());
            break;
        case PlanKind::kSingleRow:
        case PlanKind::kFilter:
        case PlanKind::kJoin:
        case PlanKind::kSort:
        case PlanKind::kLimit:
        case PlanKind::kDistinct:
            break;
        case PlanKind::kValues:
            Take(cast<ValuesPlan>(&plan)->TableIndex());
            break;
        case PlanKind::kProject:
            Take(cast<ProjectPlan>(&plan)->TableIndex());
            break;
        case PlanKind::kSetOperation:
            Take(cast<SetOperationPlan>(&plan)->TableIndex());
            break;
        case PlanKind::kInsert:
            Take(cast<InsertPlan>(&plan)->TableIndex());
            break;
        case PlanKind::kUpdate:
            Take(cast<UpdatePlan>(&plan)->TableIndex());
            break;
        case PlanKind::kDelete:
            Take(cast<DeletePlan>(&plan)->TableIndex());
            break;
        }
        for (ExprPtr *slot : const_cast<LogicalPlan &>(plan).Expressions())
        {
            See(**slot);
        }
        for (const PlanPtr &child : plan.Children())
        {
            See(*child);
        }
    }

    std::uint32_t next_ = 0;
};

bool EscapesExpr(const BoundExpr &expr, std::uint32_t level);

// Whether a plan (at `level` below the query that holds it as a subquery) reads a column of a
// query `level` or more levels out.
bool Escapes(const LogicalPlan &plan, std::uint32_t level)
{
    for (ExprPtr *slot : const_cast<LogicalPlan &>(plan).Expressions())
    {
        if (EscapesExpr(**slot, level))
        {
            return true;
        }
    }
    return std::any_of(plan.Children().begin(), plan.Children().end(),
                       [&](const PlanPtr &child) { return Escapes(*child, level); });
}

bool EscapesExpr(const BoundExpr &expr, std::uint32_t level)
{
    if (const auto *ref = dyn_cast<BoundColumnRef>(&expr))
    {
        return ref->Depth() >= level;
    }
    if (const auto *subquery = dyn_cast<BoundSubquery>(&expr);
        subquery != nullptr && Escapes(subquery->Plan(), level + 1))
    {
        return true;
    }
    return std::any_of(expr.Children().begin(), expr.Children().end(),
                       [&](const ExprPtr &child) { return EscapesExpr(*child, level); });
}

// The depths of an expression's column references (it has no subqueries).
void RefDepths(const BoundExpr &expr, std::set<std::uint32_t> &depths)
{
    ForEachExpr(expr,
                [&](const BoundExpr &node)
                {
                    if (const auto *ref = dyn_cast<BoundColumnRef>(&node))
                    {
                        depths.insert(ref->Depth());
                    }
                });
}

// Makes a conjunct taken out of a subquery one of the query around it: its references to that
// query (depth 1) become references of the query itself, and those to queries further out come
// one level closer.
void Uncorrelate(BoundExpr &expr)
{
    if (auto *ref = dyn_cast<BoundColumnRef>(&expr); ref != nullptr && ref->Depth() >= 1)
    {
        ref->SetDepth(ref->Depth() - 1);
    }
    for (ExprPtr &child : expr.MutableChildren())
    {
        Uncorrelate(*child);
    }
}

// Takes the conjuncts that read the query around the subquery out of the filters and inner
// joins at the top of `plan` (a subquery's plan, below its select list) into `taken`. False if
// one of them reads it in a way a join can't (from inside a subquery of its own).
bool TakeCorrelated(LogicalPlan &plan, std::vector<ExprPtr> &taken)
{
    const auto take = [&](ExprPtr &condition) -> bool
    {
        std::vector<ExprPtr> parts;
        SplitConjunction(std::move(condition), parts);
        std::vector<ExprPtr> kept;
        for (ExprPtr &part : parts)
        {
            if (!EscapesExpr(*part, 1))
            {
                kept.push_back(std::move(part));
                continue;
            }
            if (HasSubquery(*part))
            {
                return false;
            }
            taken.push_back(std::move(part));
        }
        condition = kept.empty() ? std::make_unique<BoundConstant>(Value::Boolean(true))
                                 : JoinConjunction(std::move(kept));
        return true;
    };
    if (auto *filter = dyn_cast<FilterPlan>(&plan))
    {
        return take(filter->MutableCondition()) && TakeCorrelated(filter->MutableChild(0), taken);
    }
    if (auto *join = dyn_cast<JoinPlan>(&plan);
        join != nullptr && (join->Join() == JoinKind::kInner || join->Join() == JoinKind::kCross))
    {
        if (join->MutableCondition() != nullptr && !take(join->MutableCondition()))
        {
            return false;
        }
        return TakeCorrelated(join->MutableChild(0), taken) &&
               TakeCorrelated(join->MutableChild(1), taken);
    }
    return true;
}

// The node positions read by: a node that needs its input's columns by position can't have a
// join add columns below it.
bool ReadsByPosition(const LogicalPlan *parent)
{
    if (parent == nullptr)
    {
        return true;
    }
    switch (parent->Kind())
    {
    case PlanKind::kDistinct:
    case PlanKind::kSetOperation:
    case PlanKind::kInsert:
    case PlanKind::kUpdate:
    case PlanKind::kDelete:
        return true;
    default:
        return false;
    }
}

// EXISTS or NOT EXISTS as a semi or anti join of `input` with the subquery: the join, or null if
// the subquery doesn't fit.
PlanPtr ExistsJoin(PlanPtr &input, const BoundSubquery &subquery, bool negated)
{
    PlanPtr body = subquery.Plan().Clone();
    if (auto *project = dyn_cast<ProjectPlan>(body.get()); project != nullptr && !project->View())
    {
        body = std::move(project->MutableChildren()[0]); // which columns EXISTS sees doesn't matter
    }
    std::vector<ExprPtr> taken;
    if (!TakeCorrelated(*body, taken) || taken.empty() || Escapes(*body, 1))
    {
        return nullptr;
    }
    for (ExprPtr &part : taken)
    {
        Uncorrelate(*part);
    }
    return std::make_unique<JoinPlan>(negated ? JoinKind::kAnti : JoinKind::kSemi, std::move(input),
                                      std::move(body), JoinConjunction(std::move(taken)));
}

bool IsCount(const BoundExpr &expr)
{
    const auto *aggregate = dyn_cast<BoundAggregate>(&expr);
    return aggregate != nullptr && (aggregate->Aggregate() == AggregateKind::kCount ||
                                    aggregate->Aggregate() == AggregateKind::kCountStar);
}

// A correlated scalar subquery (SELECT f(agg(...)) FROM ... WHERE inner = outer AND ...) as a
// left join of `input` with its aggregate grouped by the inner keys: the join, with `value` set
// to the column that stands for the subquery, or null if it doesn't fit.
PlanPtr ScalarJoin(PlanPtr &input, const BoundSubquery &subquery, IndexSource &indexes,
                   ExprPtr &value)
{
    const auto *project = dyn_cast<ProjectPlan>(&subquery.Plan());
    if (project == nullptr || project->View() || project->Exprs().size() != 1 ||
        HasSubquery(project->Exprs()[0]))
    {
        return nullptr;
    }
    const auto *aggregate = dyn_cast<AggregatePlan>(&project->Child(0));
    if (aggregate == nullptr || aggregate->Groups().size() != 0)
    {
        return nullptr;
    }
    for (const ExprPtr &expr : aggregate->Aggregates().Get())
    {
        if (IsCount(*expr) || HasSubquery(*expr))
        {
            return nullptr;
        }
    }
    PlanPtr below = aggregate->Child(0).Clone();
    std::vector<ExprPtr> taken;
    if (!TakeCorrelated(*below, taken) || taken.empty() || Escapes(*below, 1))
    {
        return nullptr;
    }
    // Each must be inner = outer, one side reading only the subquery's rows, the other only
    // the outer row.
    std::vector<ExprPtr> inner_keys;
    std::vector<ExprPtr> outer_keys;
    for (ExprPtr &part : taken)
    {
        auto *equal = dyn_cast<BoundBinary>(part.get());
        if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
        {
            return nullptr;
        }
        std::set<std::uint32_t> a;
        std::set<std::uint32_t> b;
        RefDepths(equal->Child(0), a);
        RefDepths(equal->Child(1), b);
        const std::set<std::uint32_t> inner{0};
        const std::set<std::uint32_t> outer{1};
        std::vector<ExprPtr> &sides = equal->MutableChildren();
        if (a == inner && b == outer)
        {
            inner_keys.push_back(std::move(sides[0]));
            outer_keys.push_back(std::move(sides[1]));
        }
        else if (a == outer && b == inner)
        {
            inner_keys.push_back(std::move(sides[1]));
            outer_keys.push_back(std::move(sides[0]));
        }
        else
        {
            return nullptr;
        }
    }
    const std::uint32_t group_index = indexes.Next();
    std::vector<ExprPtr> project_exprs;
    project_exprs.push_back(project->Exprs()[0].Clone());
    std::vector<ExprPtr> condition;
    for (std::size_t k = 0; k < inner_keys.size(); ++k)
    {
        project_exprs.push_back(std::make_unique<BoundColumnRef>(
            ColumnBinding{group_index, static_cast<std::uint32_t>(k)}, inner_keys[k]->Type(),
            "key" + std::to_string(k)));
    }
    std::vector<ExprPtr> groups = std::move(inner_keys);
    std::vector<ExprPtr> aggregates;
    for (const ExprPtr &expr : aggregate->Aggregates().Get())
    {
        aggregates.push_back(expr->Clone());
    }
    auto grouped =
        std::make_unique<AggregatePlan>(std::move(below), std::move(groups), std::move(aggregates),
                                        group_index, aggregate->AggregateIndex());
    const std::uint32_t project_index = project->TableIndex();
    for (std::size_t k = 0; k < outer_keys.size(); ++k)
    {
        Uncorrelate(*outer_keys[k]);
        auto key = std::make_unique<BoundColumnRef>(
            ColumnBinding{project_index, static_cast<std::uint32_t>(k + 1)},
            project_exprs[k + 1]->Type(), "key" + std::to_string(k));
        condition.push_back(std::make_unique<BoundBinary>(
            BinaryOp::kEqual, std::move(outer_keys[k]), std::move(key), LogicalType::Boolean()));
    }
    value = std::make_unique<BoundColumnRef>(ColumnBinding{project_index, 0}, subquery.Type(),
                                             "subquery");
    auto keyed =
        std::make_unique<ProjectPlan>(std::move(grouped), std::move(project_exprs), project_index);
    return std::make_unique<JoinPlan>(JoinKind::kLeft, std::move(input), std::move(keyed),
                                      JoinConjunction(std::move(condition)));
}

// Replaces, in `expr`, each correlated scalar subquery that ScalarJoin can turn into a join of
// `input`, joining `input` as it goes.
void JoinScalars(ExprPtr &expr, PlanPtr &input, IndexSource &indexes)
{
    if (auto *subquery = dyn_cast<BoundSubquery>(expr.get()))
    {
        if (subquery->Subquery() == SubqueryKind::kScalar && subquery->IsCorrelated())
        {
            ExprPtr value;
            if (PlanPtr joined = ScalarJoin(input, *subquery, indexes, value))
            {
                input = std::move(joined);
                expr = std::move(value);
            }
        }
        return;
    }
    for (ExprPtr &child : expr->MutableChildren())
    {
        JoinScalars(child, input, indexes);
    }
}

// The EXISTS or NOT EXISTS a conjunct is, if it is one, correlated.
const BoundSubquery *CorrelatedExists(const BoundExpr &part, bool &negated)
{
    const BoundExpr *at = &part;
    negated = false;
    if (const auto *unary = dyn_cast<BoundUnary>(at);
        unary != nullptr && unary->Op() == UnaryOp::kNot)
    {
        negated = true;
        at = &unary->Child(0);
    }
    const auto *subquery = dyn_cast<BoundSubquery>(at);
    if (subquery == nullptr || subquery->Subquery() != SubqueryKind::kExists ||
        !subquery->IsCorrelated())
    {
        return nullptr;
    }
    return subquery;
}

void Decorrelate(PlanPtr &plan, const LogicalPlan *parent, IndexSource &indexes)
{
    if (auto *filter = dyn_cast<FilterPlan>(plan.get()))
    {
        std::vector<ExprPtr> parts;
        SplitConjunction(std::move(filter->MutableCondition()), parts);
        PlanPtr input = std::move(filter->MutableChildren()[0]);
        std::vector<ExprPtr> kept;
        for (ExprPtr &part : parts)
        {
            bool negated = false;
            if (const BoundSubquery *exists = CorrelatedExists(*part, negated))
            {
                if (PlanPtr joined = ExistsJoin(input, *exists, negated))
                {
                    input = std::move(joined);
                    continue;
                }
            }
            if (!ReadsByPosition(parent))
            {
                JoinScalars(part, input, indexes);
            }
            kept.push_back(std::move(part));
        }
        plan = kept.empty() ? std::move(input)
                            : std::make_unique<FilterPlan>(std::move(input),
                                                           JoinConjunction(std::move(kept)));
    }
    else if (auto *project = dyn_cast<ProjectPlan>(plan.get()))
    {
        PlanPtr &input = project->MutableChildren()[0];
        for (ExprPtr &expr : project->MutableExprs().Get())
        {
            JoinScalars(expr, input, indexes);
        }
    }
    for (PlanPtr &child : plan->MutableChildren())
    {
        Decorrelate(child, plan.get(), indexes);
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

// The table (index) every column an expression reads belongs to, if there is one such table and
// no subquery.
std::optional<std::uint32_t> OneTable(const BoundExpr &expr)
{
    if (HasSubquery(expr))
    {
        return std::nullopt;
    }
    const BindingSet used = Used(expr);
    if (used.empty() || used.begin()->table != std::prev(used.end())->table)
    {
        return std::nullopt;
    }
    return used.begin()->table;
}

// Adds, for an OR whose every branch has conditions on one table among others, the OR of those
// conditions alone: (a.x = 1 AND b.y = 2) OR (a.x = 3 AND b.y = 4) also gives
// (a.x = 1 OR a.x = 3), which can filter a's scan before any join (TPC-H's Q7 pairs two nations
// so). The OR itself stays, for the pairs.
void DeriveTableConditions(std::vector<ExprPtr> &conditions)
{
    std::vector<ExprPtr> derived;
    for (const ExprPtr &condition : conditions)
    {
        const auto *top = dyn_cast<BoundBinary>(condition.get());
        if (top == nullptr || top->Op() != BinaryOp::kOr || OneTable(*condition))
        {
            continue;
        }
        std::vector<ExprPtr> branches;
        SplitDisjunction(condition->Clone(), branches);
        std::vector<std::vector<ExprPtr>> parts(branches.size());
        for (std::size_t b = 0; b < branches.size(); ++b)
        {
            SplitConjunction(std::move(branches[b]), parts[b]);
        }
        std::set<std::uint32_t> tables;
        for (const ExprPtr &part : parts[0])
        {
            if (const std::optional<std::uint32_t> table = OneTable(*part))
            {
                tables.insert(*table);
            }
        }
        for (const std::uint32_t table : tables)
        {
            ExprPtr any;
            bool everywhere = true;
            for (std::size_t b = 0; b < parts.size() && everywhere; ++b)
            {
                std::vector<ExprPtr> mine;
                for (const ExprPtr &part : parts[b])
                {
                    if (OneTable(*part) == table)
                    {
                        mine.push_back(part->Clone());
                    }
                }
                everywhere = !mine.empty();
                if (everywhere)
                {
                    ExprPtr joined = JoinConjunction(std::move(mine));
                    any = any == nullptr
                              ? std::move(joined)
                              : std::make_unique<BoundBinary>(BinaryOp::kOr, std::move(any),
                                                              std::move(joined),
                                                              LogicalType::Boolean());
                }
            }
            if (everywhere)
            {
                derived.push_back(std::move(any));
            }
        }
    }
    for (ExprPtr &condition : derived)
    {
        // Once: the OR may pass through more than one filter (a view's).
        if (std::none_of(conditions.begin(), conditions.end(),
                         [&](const ExprPtr &other) { return other->Equals(*condition); }))
        {
            conditions.push_back(std::move(condition));
        }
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
    // up: either side of an inner or cross join, the left of a LEFT JOIN, the right of a RIGHT,
    // the left (and only) side a semi or anti join hands on.
    const bool semi = kind == JoinKind::kSemi;
    const bool anti = kind == JoinKind::kAnti;
    const bool left_ok = kind == JoinKind::kInner || kind == JoinKind::kCross ||
                         kind == JoinKind::kLeft || semi || anti;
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
    // join, the right of a LEFT JOIN, the left of a RIGHT JOIN, the right of an anti join and
    // either side of a semi join.
    std::vector<ExprPtr> parts;
    if (ExprPtr &existing = join.MutableCondition(); existing != nullptr)
    {
        SplitConjunction(std::move(existing), parts);
        FactorDisjunctions(parts);
        DeriveTableConditions(parts);
    }
    for (ExprPtr &part : parts)
    {
        const BindingSet used = Used(*part);
        if ((kind == JoinKind::kInner || kind == JoinKind::kRight || semi) &&
            Covers(left_bindings, used) && !used.empty())
        {
            left.push_back(std::move(part));
        }
        else if ((kind == JoinKind::kInner || kind == JoinKind::kLeft || semi || anti) &&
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
        DeriveTableConditions(conditions);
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

// ----- Index joins ----------------------------------------------------------------------------
//
// A hash join reads its whole right side to hash it. When that side is a table scan and the
// join's equalities give the first columns of one of its indexes, and the left side is small,
// looking each left row's key up in the index reads only the rows that can match (a user's
// home feed: the posts of the users they follow). The scan's filters still apply to the rows
// found, and the whole condition decides the pairs.

// What a lookup costs, in rows of a scan: a B+tree descent, a page per row found and the
// per-row work of converting its key, where a scan reads a column of a batch at a time (and on
// many threads). TPC-H at scale 10 looked up 570,000 orders' lineitems at 8 and ran 20x slower.
constexpr double kLookupsPerScan = 100;
// And only for few rows in all: estimates of joined, filtered inputs can be far too small (Q8's
// orders of one region), and the executor gives up looking up after many more (JoinOperator).
constexpr double kMostLookups = 20000;

// The index of `scan`'s table whose leading columns the condition's equalities with the other
// side give (all of a hash index's), the longest such prefix.
TableIndex *LookupIndexFor(const ScanPlan &scan, const BoundExpr &condition,
                           const std::vector<ColumnBinding> &other)
{
    std::vector<ExprPtr> parts;
    SplitConjunction(condition.Clone(), parts);
    std::vector<std::uint32_t> keyed; // the scan's columns an equality with the other side gives
    for (const ExprPtr &part : parts)
    {
        const auto *equal = dyn_cast<BoundBinary>(part.get());
        if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
        {
            continue;
        }
        for (std::size_t side = 0; side < 2; ++side)
        {
            const auto *ref = dyn_cast<BoundColumnRef>(&equal->Child(side));
            const BindingSet used = Used(equal->Child(1 - side));
            if (ref != nullptr && ref->Depth() == 0 && ref->Binding().table == scan.TableIndex() &&
                ref->Binding().column != kRowIdColumn && !used.empty() && Covers(other, used) &&
                !HasSubquery(equal->Child(1 - side)))
            {
                keyed.push_back(ref->Binding().column);
            }
        }
    }
    TableIndex *best = nullptr;
    std::size_t best_length = 0;
    for (const std::unique_ptr<TableIndex> &index : scan.GetTable().Indexes())
    {
        const IndexSchema &schema = index->Schema();
        if (schema.kind == IndexKind::kZoneMap)
        {
            continue;
        }
        std::size_t length = 0;
        while (length < schema.columns.size() &&
               std::find(keyed.begin(), keyed.end(), schema.columns[length]) != keyed.end())
        {
            ++length;
        }
        if (schema.kind == IndexKind::kHash && length < schema.columns.size())
        {
            continue;
        }
        if (length > best_length)
        {
            best = index.get();
            best_length = length;
        }
    }
    return best;
}

// ----- Join ordering --------------------------------------------------------------------------
//
// The inner and cross joins of a query are put in an order from estimated row counts, instead of
// the order of its FROM: starting from the smallest input, each step joins the input, among
// those an equality connects to what is joined so far, that gives the fewest rows, and the
// smaller side of each join is the one hashed (the executor reads a join's right side into
// memory). Estimates come from each table's row count, a fixed share of rows for each kind of
// filter, and, for an equality between tables, the row count of a table whose unique key it
// covers (a foreign key's join finds one row per row). Outer, semi and anti joins keep their
// order but hash their smaller side: a LEFT JOIN with a small left side becomes a RIGHT JOIN,
// and a semi or anti join with a small left side hashes the left.

constexpr double kSmallJoin = 1000; // rows: below this, the written order is kept

// The scans in a plan, by table index, through the nodes that pass their columns on.
void ScansOf(const LogicalPlan &plan, std::vector<const ScanPlan *> &out)
{
    if (const auto *scan = dyn_cast<ScanPlan>(&plan))
    {
        out.push_back(scan);
        return;
    }
    switch (plan.Kind())
    {
    case PlanKind::kFilter:
    case PlanKind::kJoin:
    case PlanKind::kSort:
    case PlanKind::kLimit:
        for (const PlanPtr &child : plan.Children())
        {
            ScansOf(*child, out);
        }
        return;
    default:
        return;
    }
}

const ScanPlan *ScanOf(const std::vector<const ScanPlan *> &scans, std::uint32_t table_index)
{
    for (const ScanPlan *scan : scans)
    {
        if (scan->TableIndex() == table_index)
        {
            return scan;
        }
    }
    return nullptr;
}

// The table column an expression is (through casts), and the scan it comes from.
std::optional<std::pair<const ScanPlan *, std::uint32_t>>
ScanColumn(const BoundExpr &expr, const std::vector<const ScanPlan *> &scans)
{
    const BoundExpr *at = &expr;
    while (const auto *cast_expr = dyn_cast<BoundCast>(at))
    {
        at = &cast_expr->Child(0);
    }
    const auto *ref = dyn_cast<BoundColumnRef>(at);
    if (ref == nullptr || ref->Depth() != 0 || ref->Binding().column == kRowIdColumn)
    {
        return std::nullopt;
    }
    const ScanPlan *scan = ScanOf(scans, ref->Binding().table);
    if (scan == nullptr)
    {
        return std::nullopt;
    }
    return std::make_pair(scan, ref->Binding().column);
}

// Whether `columns` of a table hold all the columns of one of its unique indexes.
bool CoversUniqueKey(const Table &table, const std::vector<std::uint32_t> &columns)
{
    for (const std::unique_ptr<TableIndex> &index : table.Indexes())
    {
        const IndexSchema &schema = index->Schema();
        if (schema.unique && !schema.columns.empty() &&
            std::all_of(
                schema.columns.begin(), schema.columns.end(), [&](std::uint32_t column)
                { return std::find(columns.begin(), columns.end(), column) != columns.end(); }))
        {
            return true;
        }
    }
    return false;
}

// Whether `column` is the first column of a B+tree or hash index of the table.
bool LeadsAnIndex(const Table &table, std::uint32_t column)
{
    return std::any_of(table.Indexes().begin(), table.Indexes().end(),
                       [&](const std::unique_ptr<TableIndex> &index)
                       {
                           const IndexSchema &schema = index->Schema();
                           return schema.kind != IndexKind::kZoneMap && !schema.columns.empty() &&
                                  schema.columns[0] == column;
                       });
}

// The share of a scan's rows a filter keeps, roughly.
double FilterShare(const BoundExpr &filter, const ScanPlan &scan)
{
    if (const auto *binary = dyn_cast<BoundBinary>(&filter))
    {
        switch (binary->Op())
        {
        case BinaryOp::kAnd:
            return FilterShare(binary->Child(0), scan) * FilterShare(binary->Child(1), scan);
        case BinaryOp::kOr:
            return std::min(1.0, FilterShare(binary->Child(0), scan) +
                                     FilterShare(binary->Child(1), scan));
        case BinaryOp::kEqual:
        {
            const std::vector<const ScanPlan *> scans{&scan};
            const double rows = static_cast<double>(scan.GetTable().RowCount());
            for (const BoundExpr *side : {&binary->Child(0), &binary->Child(1)})
            {
                const auto column = ScanColumn(*side, scans);
                if (column && CoversUniqueKey(scan.GetTable(), {column->second}))
                {
                    return rows > 1 ? 1 / rows : 1;
                }
                // A column an index starts with was indexed to find a few rows by: a user's
                // posts, a post's comments. Without statistics of its values, say 50.
                if (column && LeadsAnIndex(scan.GetTable(), column->second) && rows > 500)
                {
                    return 50 / rows;
                }
            }
            return 0.1;
        }
        case BinaryOp::kLess:
        case BinaryOp::kLessEqual:
        case BinaryOp::kGreater:
        case BinaryOp::kGreaterEqual:
            return 0.4;
        case BinaryOp::kNotEqual:
            return 0.9;
        default:
            return 0.5;
        }
    }
    if (const auto *in = dyn_cast<BoundInList>(&filter))
    {
        const double share = 0.1 * static_cast<double>(in->Children().size() - 1);
        return in->IsNegated() ? 1 - std::min(0.9, share) : std::min(1.0, share);
    }
    if (const auto *unary = dyn_cast<BoundUnary>(&filter))
    {
        if (unary->Op() == UnaryOp::kNot)
        {
            return 1 - FilterShare(unary->Child(0), scan) / 2;
        }
        return unary->Op() == UnaryOp::kIsNull ? 0.1 : 0.5;
    }
    return 0.25; // LIKE, functions, subqueries
}

double EstimateRows(const LogicalPlan &plan);

// The rows of `left` joined with `right` on `conditions` (its equalities between the two).
double JoinRows(const LogicalPlan &left, double left_rows, const LogicalPlan &right,
                double right_rows, const std::vector<const BoundExpr *> &conditions)
{
    std::vector<const ScanPlan *> left_scans;
    std::vector<const ScanPlan *> right_scans;
    ScansOf(left, left_scans);
    ScansOf(right, right_scans);
    // Per side, the columns each of its tables is equated on.
    std::vector<std::pair<const ScanPlan *, std::vector<std::uint32_t>>> keyed[2];
    bool equi = false;
    for (const BoundExpr *condition : conditions)
    {
        const auto *equal = dyn_cast<BoundBinary>(condition);
        if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
        {
            continue;
        }
        for (int flip = 0; flip < 2; ++flip)
        {
            const auto a = ScanColumn(equal->Child(flip == 0 ? 0 : 1), left_scans);
            const auto b = ScanColumn(equal->Child(flip == 0 ? 1 : 0), right_scans);
            if (!a || !b)
            {
                continue;
            }
            equi = true;
            for (int side = 0; side < 2; ++side)
            {
                const auto &[scan, column] = side == 0 ? *a : *b;
                auto found = std::find_if(keyed[side].begin(), keyed[side].end(),
                                          [&](const auto &entry) { return entry.first == scan; });
                if (found == keyed[side].end())
                {
                    keyed[side].push_back({scan, {}});
                    found = keyed[side].end() - 1;
                }
                found->second.push_back(column);
            }
        }
    }
    if (!equi)
    {
        // A condition without equalities still removes some pairs.
        return left_rows * right_rows * (conditions.empty() ? 1.0 : 0.25);
    }
    // Where the equalities cover a unique key of a table, each row of the other side finds at
    // most one of its rows: the join has the other side's rows, times the share of the table's
    // rows its own side kept. Otherwise nothing says how many rows share a key (there are no
    // statistics of distinct values yet), and a join of many rows to many can be far bigger
    // than either side (TPC-H's Q5 pairs customers and suppliers by nation): assume it is.
    double unique = 0;
    for (int side = 0; side < 2; ++side)
    {
        for (const auto &[scan, columns] : keyed[side])
        {
            if (CoversUniqueKey(scan->GetTable(), columns))
            {
                unique = std::max(unique, static_cast<double>(scan->GetTable().RowCount()));
            }
        }
    }
    if (unique > 0)
    {
        return left_rows * right_rows / unique;
    }
    return std::min(left_rows * right_rows, 10 * std::max(left_rows, right_rows));
}

double EstimateRows(const LogicalPlan &plan)
{
    switch (plan.Kind())
    {
    case PlanKind::kScan:
    {
        const auto &scan = *cast<ScanPlan>(&plan);
        const double rows = static_cast<double>(scan.GetTable().RowCount());
        double share = 1;
        for (const ExprPtr &filter : scan.Filters().Get())
        {
            share *= FilterShare(*filter, scan);
        }
        return rows * share;
    }
    case PlanKind::kValues:
        return static_cast<double>(cast<ValuesPlan>(&plan)->Rows().size());
    case PlanKind::kSingleRow:
        return 1;
    case PlanKind::kFilter:
        return EstimateRows(plan.Child(0)) * 0.5;
    case PlanKind::kAggregate:
        return cast<AggregatePlan>(&plan)->Groups().size() == 0
                   ? 1
                   : std::max(1.0, EstimateRows(plan.Child(0)) / 10);
    case PlanKind::kDistinct:
        return EstimateRows(plan.Child(0)) / 2;
    case PlanKind::kLimit:
    {
        const double rows = EstimateRows(plan.Child(0));
        const auto limit = cast<LimitPlan>(&plan)->Limit();
        return limit ? std::min(rows, static_cast<double>(*limit)) : rows;
    }
    case PlanKind::kJoin:
    {
        const auto &join = *cast<JoinPlan>(&plan);
        const double left = EstimateRows(join.Child(0));
        const double right = EstimateRows(join.Child(1));
        std::vector<ExprPtr> parts;
        if (join.Condition() != nullptr)
        {
            SplitConjunction(join.Condition()->Clone(), parts);
        }
        std::vector<const BoundExpr *> conditions;
        for (const ExprPtr &part : parts)
        {
            conditions.push_back(part.get());
        }
        switch (join.Join())
        {
        case JoinKind::kSemi:
        case JoinKind::kAnti:
            return left / 2;
        case JoinKind::kLeft:
            return std::max(left, JoinRows(join.Child(0), left, join.Child(1), right, conditions));
        case JoinKind::kRight:
            return std::max(right, JoinRows(join.Child(0), left, join.Child(1), right, conditions));
        case JoinKind::kFull:
            return std::max(left + right,
                            JoinRows(join.Child(0), left, join.Child(1), right, conditions));
        default:
            return JoinRows(join.Child(0), left, join.Child(1), right, conditions);
        }
    }
    case PlanKind::kSetOperation:
        return EstimateRows(plan.Child(0)) + EstimateRows(plan.Child(1));
    default:
        return plan.Children().empty() ? 1 : EstimateRows(plan.Child(0));
    }
}

bool IsInnerJoin(const LogicalPlan &plan)
{
    const auto *join = dyn_cast<JoinPlan>(&plan);
    return join != nullptr &&
           (join->Join() == JoinKind::kInner || join->Join() == JoinKind::kCross);
}

// The inputs of a tree of inner and cross joins, and all their conditions' conjuncts.
void FlattenJoins(PlanPtr plan, std::vector<PlanPtr> &inputs, std::vector<ExprPtr> &conditions)
{
    if (!IsInnerJoin(*plan))
    {
        inputs.push_back(std::move(plan));
        return;
    }
    auto &join = *cast<JoinPlan>(plan.get());
    if (join.MutableCondition() != nullptr)
    {
        SplitConjunction(std::move(join.MutableCondition()), conditions);
    }
    FlattenJoins(std::move(join.MutableChildren()[0]), inputs, conditions);
    FlattenJoins(std::move(join.MutableChildren()[1]), inputs, conditions);
}

struct JoinStep
{
    PlanPtr plan;
    double rows = 0;
    double cost = 0; // the rows of every join and hashed input below
};

std::vector<ExprPtr> CloneAll(const std::vector<ExprPtr> &exprs)
{
    std::vector<ExprPtr> copies;
    for (const ExprPtr &expr : exprs)
    {
        copies.push_back(expr->Clone());
    }
    return copies;
}

// Joins two inputs with the conditions only they (together) read, hashing the smaller one
// (the right side) unless `keep_sides`.
JoinStep JoinTwo(JoinStep left, JoinStep right, std::vector<ExprPtr> &conditions, bool keep_sides)
{
    std::vector<ColumnBinding> bindings = left.plan->Bindings();
    for (const ColumnBinding &binding : right.plan->Bindings())
    {
        bindings.push_back(binding);
    }
    std::vector<ExprPtr> on;
    std::vector<const BoundExpr *> taken;
    for (ExprPtr &condition : conditions)
    {
        if (condition != nullptr && Covers(bindings, Used(*condition)))
        {
            taken.push_back(condition.get());
            on.push_back(std::move(condition));
        }
    }
    std::erase_if(conditions, [](const ExprPtr &condition) { return condition == nullptr; });
    const double rows = JoinRows(*left.plan, left.rows, *right.plan, right.rows, taken);
    // A table scan with an index the equalities lead, joined with few rows, is better looked
    // up (ChooseIndexJoins) than hashed: it goes on the right, the few rows on the left.
    const auto looked_up = [&](const JoinStep &table, const JoinStep &few)
    {
        const auto *scan = dyn_cast<ScanPlan>(table.plan.get());
        if (scan == nullptr || scan->Access() || on.empty())
        {
            return false;
        }
        const double table_rows = static_cast<double>(scan->GetTable().RowCount());
        if (table_rows < kSmallJoin || few.rows * kLookupsPerScan > table_rows ||
            few.rows > kMostLookups)
        {
            return false;
        }
        const ExprPtr condition = JoinConjunction(CloneAll(on));
        return LookupIndexFor(*scan, *condition, few.plan->Bindings()) != nullptr;
    };
    if (!keep_sides && looked_up(left, right))
    {
        std::swap(left, right);
    }
    double cost = 0;
    if (looked_up(right, left))
    {
        cost = left.cost + rows + kLookupsPerScan * left.rows;
    }
    else
    {
        if (!keep_sides && left.rows < right.rows)
        {
            std::swap(left, right);
        }
        // What the join makes, and the right side hashed (a row hashed costs about two probed).
        cost = left.cost + right.cost + rows + left.rows + 2 * right.rows;
    }
    const JoinKind kind = on.empty() ? JoinKind::kCross : JoinKind::kInner;
    return {std::make_unique<JoinPlan>(kind, std::move(left.plan), std::move(right.plan),
                                       JoinConjunction(std::move(on))),
            rows, cost};
}

// Whether a condition reads both `a`'s and `b`'s columns and nothing else, being an equality.
bool Connects(const BoundExpr &condition, const std::vector<ColumnBinding> &a,
              const std::vector<ColumnBinding> &b)
{
    const auto *equal = dyn_cast<BoundBinary>(&condition);
    if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
    {
        return false;
    }
    const BindingSet used = Used(condition);
    const bool reads_a = std::any_of(used.begin(), used.end(), [&](const ColumnBinding &x)
                                     { return std::find(a.begin(), a.end(), x) != a.end(); });
    const bool reads_b = std::any_of(used.begin(), used.end(), [&](const ColumnBinding &x)
                                     { return std::find(b.begin(), b.end(), x) != b.end(); });
    std::vector<ColumnBinding> both = a;
    both.insert(both.end(), b.begin(), b.end());
    return reads_a && reads_b && Covers(both, used);
}

// The inputs in the written order, left-deep, as the binder made them.
JoinStep WrittenOrder(std::vector<JoinStep> inputs, std::vector<ExprPtr> conditions)
{
    JoinStep joined = std::move(inputs[0]);
    for (std::size_t i = 1; i < inputs.size(); ++i)
    {
        joined = JoinTwo(std::move(joined), std::move(inputs[i]), conditions, true);
    }
    if (!conditions.empty())
    {
        joined.plan = WithFilter(std::move(joined.plan), std::move(conditions));
    }
    return joined;
}

// Starting from input `first`, joins the input that gives the fewest rows next, among those an
// equality connects to what is joined so far.
JoinStep GreedyOrder(std::vector<JoinStep> inputs, std::vector<ExprPtr> conditions,
                     std::size_t first)
{
    JoinStep joined = std::move(inputs[first]);
    inputs.erase(inputs.begin() + static_cast<std::ptrdiff_t>(first));
    while (!inputs.empty())
    {
        const std::vector<ColumnBinding> have = joined.plan->Bindings();
        std::optional<std::size_t> best;
        double best_rows = 0;
        for (std::size_t i = 0; i < inputs.size(); ++i)
        {
            const std::vector<ColumnBinding> next = inputs[i].plan->Bindings();
            std::vector<const BoundExpr *> edges;
            std::vector<ColumnBinding> both = have;
            both.insert(both.end(), next.begin(), next.end());
            bool connected = false;
            for (const ExprPtr &condition : conditions)
            {
                if (Covers(both, Used(*condition)))
                {
                    edges.push_back(condition.get());
                    connected = connected || Connects(*condition, have, next);
                }
            }
            if (!connected)
            {
                continue;
            }
            const double rows =
                JoinRows(*joined.plan, joined.rows, *inputs[i].plan, inputs[i].rows, edges);
            if (!best || rows < best_rows)
            {
                best = i;
                best_rows = rows;
            }
        }
        if (!best)
        {
            // Nothing connects: a cross join with the smallest input left.
            best = 0;
            for (std::size_t i = 1; i < inputs.size(); ++i)
            {
                if (inputs[i].rows < inputs[*best].rows)
                {
                    best = i;
                }
            }
        }
        JoinStep next = std::move(inputs[*best]);
        inputs.erase(inputs.begin() + static_cast<std::ptrdiff_t>(*best));
        joined = JoinTwo(std::move(joined), std::move(next), conditions, false);
    }
    if (!conditions.empty())
    {
        joined.plan = WithFilter(std::move(joined.plan), std::move(conditions));
    }
    return joined;
}

void OrderJoins(PlanPtr &plan, bool by_position);

// Orders a tree of inner and cross joins; its inputs first.
void OrderJoinTree(PlanPtr &plan, bool by_position)
{
    std::vector<PlanPtr> inputs;
    std::vector<ExprPtr> conditions;
    FlattenJoins(std::move(plan), inputs, conditions);
    std::vector<JoinStep> steps;
    double total = 0;
    for (PlanPtr &input : inputs)
    {
        OrderJoins(input, by_position);
        const double rows = EstimateRows(*input);
        total += rows;
        steps.push_back({std::move(input), rows, 0});
    }
    std::vector<ExprPtr> conditions_copy;
    std::vector<JoinStep> steps_copy;
    for (const ExprPtr &condition : conditions)
    {
        conditions_copy.push_back(condition->Clone());
    }
    for (const JoinStep &step : steps)
    {
        steps_copy.push_back({step.plan->Clone(), step.rows, 0});
    }
    JoinStep written = WrittenOrder(std::move(steps), std::move(conditions));
    if (total < kSmallJoin || by_position)
    {
        plan = std::move(written.plan);
        return;
    }
    // Each input as the first: one greedy order each, the cheapest kept.
    JoinStep best = std::move(written);
    for (std::size_t first = 0; first < steps_copy.size(); ++first)
    {
        std::vector<JoinStep> inputs_again;
        for (const JoinStep &step : steps_copy)
        {
            inputs_again.push_back({step.plan->Clone(), step.rows, 0});
        }
        std::vector<ExprPtr> conditions_again;
        for (const ExprPtr &condition : conditions_copy)
        {
            conditions_again.push_back(condition->Clone());
        }
        JoinStep greedy = GreedyOrder(std::move(inputs_again), std::move(conditions_again), first);
        if (greedy.cost < best.cost)
        {
            best = std::move(greedy);
        }
    }
    plan = std::move(best.plan);
}

// Reorders the joins below `plan`. `by_position`: something above reads its columns by position,
// so its own columns must stay in their order.
void OrderJoins(PlanPtr &plan, bool by_position)
{
    if (IsInnerJoin(*plan))
    {
        OrderJoinTree(plan, by_position);
        return;
    }
    if (auto *join = dyn_cast<JoinPlan>(plan.get()))
    {
        OrderJoins(join->MutableChildren()[0], by_position);
        OrderJoins(join->MutableChildren()[1], by_position);
        const double left = EstimateRows(join->Child(0));
        const double right = EstimateRows(join->Child(1));
        if (left + right >= kSmallJoin && left < right)
        {
            if (join->Join() == JoinKind::kSemi || join->Join() == JoinKind::kAnti)
            {
                join->SetBuildLeft(true);
            }
            else if (join->Join() == JoinKind::kLeft && !by_position)
            {
                std::swap(join->MutableChildren()[0], join->MutableChildren()[1]);
                join->SetJoin(JoinKind::kRight);
            }
        }
        return;
    }
    bool children_by_position = by_position;
    switch (plan->Kind())
    {
    case PlanKind::kProject:
    case PlanKind::kAggregate:
        children_by_position = false;
        break;
    case PlanKind::kDistinct:
    case PlanKind::kSetOperation:
    case PlanKind::kInsert:
    case PlanKind::kUpdate:
    case PlanKind::kDelete:
        children_by_position = true;
        break;
    default:
        break;
    }
    for (PlanPtr &child : plan->MutableChildren())
    {
        OrderJoins(child, children_by_position);
    }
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

// Whether `expr` reads an enclosing query's column anywhere in it.
bool ReadsOuterRow(const BoundExpr &expr)
{
    if (const auto *ref = dyn_cast<BoundColumnRef>(&expr))
    {
        return ref->Depth() > 0;
    }
    return std::any_of(expr.Children().begin(), expr.Children().end(), [](const ExprPtr &child)
                       { return child != nullptr && ReadsOuterRow(*child); });
}

// An enclosing query's column, which a correlated subquery's scan reads once per outer row.
bool IsOuterColumn(const BoundExpr &expr)
{
    const auto *ref = dyn_cast<BoundColumnRef>(&expr);
    return ref != nullptr && ref->Depth() > 0;
}

// A value an index can look up: a constant, a kept plan's parameter or an enclosing query's
// column (perhaps cast), which the scan evaluates when it starts.
bool IsLookupValue(const BoundExpr &expr)
{
    if (isa<BoundConstant>(&expr) || isa<BoundParameter>(&expr) || IsOuterColumn(expr))
    {
        return true;
    }
    const auto *cast_expr = dyn_cast<BoundCast>(&expr);
    return cast_expr != nullptr &&
           (isa<BoundParameter>(cast_expr->Child(0)) || IsOuterColumn(cast_expr->Child(0)));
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
    // The table an index join looks rows up in is read only through that index.
    if (const auto *join = dyn_cast<JoinPlan>(&plan); join != nullptr && join->LookupIndex())
    {
        ChooseIndexes(plan.MutableChild(0));
        return;
    }
    if (auto *scan = dyn_cast<ScanPlan>(&plan))
    {
        std::vector<const BoundExpr *> covered;
        scan->SetAccess(ChooseAccess(*scan, covered));
        if (std::optional<IndexAccess> &access = scan->MutableAccess())
        {
            const auto outer = [](const ExprSlot &slot) { return slot && ReadsOuterRow(*slot); };
            access->reads_outer =
                std::any_of(access->equal.Get().begin(), access->equal.Get().end(),
                            [](const ExprPtr &value) { return ReadsOuterRow(*value); }) ||
                std::any_of(access->in.Get().begin(), access->in.Get().end(),
                            [](const ExprPtr &value) { return ReadsOuterRow(*value); }) ||
                outer(access->low) || outer(access->high) ||
                std::any_of(access->zones.begin(), access->zones.end(),
                            [&](const ZoneCondition &zone)
                            { return outer(zone.low) || outer(zone.high); });
        }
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

void ChooseIndexJoins(LogicalPlan &plan)
{
    for (const PlanPtr &child : plan.Children())
    {
        ChooseIndexJoins(*child);
    }
    auto *join = dyn_cast<JoinPlan>(&plan);
    if (join == nullptr || join->Condition() == nullptr || join->BuildLeft())
    {
        return;
    }
    switch (join->Join())
    {
    case JoinKind::kInner:
    case JoinKind::kLeft:
    case JoinKind::kSemi:
    case JoinKind::kAnti:
        break;
    default:
        return; // the right side's unmatched rows would need the whole table
    }
    const auto *scan = dyn_cast<ScanPlan>(&join->Child(1));
    if (scan == nullptr || scan->Access())
    {
        return;
    }
    const double table_rows = static_cast<double>(scan->GetTable().RowCount());
    const double left_rows = EstimateRows(join->Child(0));
    if (table_rows < kSmallJoin || left_rows * kLookupsPerScan > table_rows ||
        left_rows > kMostLookups)
    {
        return;
    }
    join->SetLookupIndex(LookupIndexFor(*scan, *join->Condition(), join->Child(0).Bindings()));
}

// ----- Index order ----------------------------------------------------------------------------
//
// A top-N (a sort under a LIMIT) whose first keys are the columns a B+tree index orders the rows
// by, after those its lookup pins, needn't read every row: read in the index's order, the rows
// come sorted on those keys, and once the top-N holds its rows, the first row past the last of
// them on those keys means every later one is too. The sort stays (later keys break ties).
// Two shapes gain:
//
// - The sort reads (through projections, filters and the left side of index joins, which keep
//   their input's order) a scan that pins the index's first columns: the scan reads its rows in
//   index order, its first batch the LIMIT's size, and the sort stops early (SortedPrefix).
// - The sort reads (through projections only, which keep every row) an inner index join whose
//   right side's index orders by the sort's keys after the looked-up columns, and whose
//   condition is just those lookups: each left row's matches are taken in that order and only
//   the first LIMIT of them, with the rows tied with the last: no other can be among the first
//   LIMIT of the join (a feed's latest posts of each followee). The right side must have no
//   filters of its own, which could drop rows the count took.

// How many of the sort keys `keys` (table columns, for the sort keys whose expression is a
// column) an index gives in order after its first `pinned` columns, and in which direction.
// A key on a pinned column is constant there and matches too. 0 if the order doesn't serve.
std::size_t KeysInIndexOrder(const IndexSchema &schema, std::size_t pinned,
                             const std::vector<ColumnBinding> &keys,
                             const std::vector<SortKey> &sort_keys, IndexOrder &order)
{
    std::size_t next = pinned;
    std::size_t matched = 0;
    std::optional<bool> backward;
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        const std::uint32_t column = keys[i].column;
        const auto pinned_end = schema.columns.begin() + static_cast<std::ptrdiff_t>(pinned);
        if (std::find(schema.columns.begin(), pinned_end, column) != pinned_end)
        {
            matched = i + 1;
            continue;
        }
        const SortKey &key = sort_keys[i];
        // The index sorts NULL as the smallest value: first ascending, last descending.
        if (next >= schema.columns.size() || schema.columns[next] != column ||
            key.nulls_first == key.descending)
        {
            break;
        }
        const bool descending_column = next < schema.descending.size() && schema.descending[next];
        const bool back = key.descending != descending_column;
        if (backward && *backward != back)
        {
            break;
        }
        backward = back;
        ++next;
        matched = i + 1;
    }
    if (!backward)
    {
        return 0;
    }
    order = *backward ? IndexOrder::kBackward : IndexOrder::kForward;
    return matched;
}

// The number of the index's first columns an equality of `condition` with `left` gives, and
// whether every part of the condition is one of those equalities.
std::size_t LookedUpColumns(const IndexSchema &schema, const ScanPlan &scan,
                            const BoundExpr &condition, const std::vector<ColumnBinding> &left,
                            bool &only_lookups)
{
    std::vector<ExprPtr> parts;
    SplitConjunction(condition.Clone(), parts);
    std::vector<std::uint32_t> keyed;
    for (const ExprPtr &part : parts)
    {
        const auto *equal = dyn_cast<BoundBinary>(part.get());
        if (equal == nullptr || equal->Op() != BinaryOp::kEqual)
        {
            continue;
        }
        for (std::size_t side = 0; side < 2; ++side)
        {
            const auto *ref = dyn_cast<BoundColumnRef>(&equal->Child(side));
            const BindingSet used = Used(equal->Child(1 - side));
            if (ref != nullptr && ref->Depth() == 0 && ref->Binding().table == scan.TableIndex() &&
                !used.empty() && Covers(left, used) && !HasSubquery(equal->Child(1 - side)))
            {
                keyed.push_back(ref->Binding().column);
                break;
            }
        }
    }
    std::size_t length = 0;
    while (length < schema.columns.size() &&
           std::find(keyed.begin(), keyed.end(), schema.columns[length]) != keyed.end())
    {
        ++length;
    }
    only_lookups = parts.size() == length && keyed.size() == length;
    return length;
}

// The first of `keys` that are columns of the scan's table.
void KeepScanKeys(std::vector<ColumnBinding> &keys, const ScanPlan &scan)
{
    const auto other = std::find_if(keys.begin(), keys.end(), [&](const ColumnBinding &key)
                                    { return key.table != scan.TableIndex(); });
    keys.erase(other, keys.end());
}

void OrderSort(SortPlan &sort, std::uint64_t wanted)
{
    std::vector<ColumnBinding> keys;
    for (const SortKey &key : sort.Keys())
    {
        const auto *ref = dyn_cast<BoundColumnRef>(key.expr.get());
        if (ref == nullptr || ref->Depth() != 0)
        {
            break;
        }
        keys.push_back(ref->Binding());
    }
    bool every_row = true; // whether each row below reaches the sort
    LogicalPlan *node = &sort.MutableChild(0);
    while (!keys.empty())
    {
        if (auto *project = dyn_cast<ProjectPlan>(node))
        {
            for (std::size_t i = 0; i < keys.size(); ++i)
            {
                const auto *ref = keys[i].table == project->TableIndex()
                                      ? dyn_cast<BoundColumnRef>(&project->Exprs()[keys[i].column])
                                      : nullptr;
                if (ref == nullptr || ref->Depth() != 0)
                {
                    keys.resize(i);
                    break;
                }
                keys[i] = ref->Binding();
            }
            node = &node->MutableChild(0);
            continue;
        }
        if (isa<FilterPlan>(node))
        {
            every_row = false;
            node = &node->MutableChild(0);
            continue;
        }
        if (auto *join = dyn_cast<JoinPlan>(node))
        {
            if (join->LookupIndex() == nullptr || join->BuildLeft() ||
                join->Join() == JoinKind::kRight || join->Join() == JoinKind::kFull ||
                join->Join() == JoinKind::kCross)
            {
                return;
            }
            const std::vector<ColumnBinding> left = join->Child(0).Bindings();
            std::size_t on_left = 0;
            while (on_left < keys.size() &&
                   std::find(left.begin(), left.end(), keys[on_left]) != left.end())
            {
                ++on_left;
            }
            if (on_left > 0)
            {
                keys.resize(on_left);
                every_row = false;
                node = &node->MutableChild(0);
                continue;
            }
            const auto *scan = dyn_cast<ScanPlan>(&join->Child(1));
            TableIndex *index = join->LookupIndex();
            if (!every_row || join->Join() != JoinKind::kInner || scan == nullptr ||
                !scan->Filters().Get().empty() || !isa<BTreeIndex>(index))
            {
                return;
            }
            KeepScanKeys(keys, *scan);
            const IndexSchema &schema = index->Schema();
            bool only_lookups = false;
            const std::size_t looked_up =
                LookedUpColumns(schema, *scan, *join->Condition(), left, only_lookups);
            IndexOrder order = IndexOrder::kRowId;
            const std::size_t in_order =
                KeysInIndexOrder(schema, looked_up, keys, sort.Keys(), order);
            // Ties are told apart by the whole key, so the keys must reach its last column.
            std::size_t covered = looked_up;
            for (std::size_t i = 0; i < in_order; ++i)
            {
                const auto end = schema.columns.begin() + static_cast<std::ptrdiff_t>(looked_up);
                covered += std::find(schema.columns.begin(), end, keys[i].column) == end ? 1u : 0u;
            }
            if (only_lookups && looked_up > 0 && in_order > 0 && covered == schema.columns.size())
            {
                join->SetLookupOrder(order, wanted);
            }
            return;
        }
        if (auto *scan = dyn_cast<ScanPlan>(node))
        {
            std::optional<IndexAccess> &access = scan->MutableAccess();
            if (!access || !isa<BTreeIndex>(access->index) || access->in.size() > 0)
            {
                return;
            }
            KeepScanKeys(keys, *scan);
            IndexOrder order = IndexOrder::kRowId;
            const std::size_t in_order = KeysInIndexOrder(
                access->index->Schema(), access->equal.size(), keys, sort.Keys(), order);
            if (in_order > 0)
            {
                access->order = order;
                access->first_rows = wanted;
                sort.SetSortedPrefix(in_order);
            }
            return;
        }
        return;
    }
}

// Finds the top-Ns: sorts under a LIMIT, through projections (as the executor's top-N does).
void UseIndexOrder(LogicalPlan &plan)
{
    if (const auto *limit = dyn_cast<LimitPlan>(&plan); limit != nullptr && limit->Limit())
    {
        LogicalPlan *below = &plan.MutableChild(0);
        while (isa<ProjectPlan>(below))
        {
            below = &below->MutableChild(0);
        }
        if (auto *sort = dyn_cast<SortPlan>(below))
        {
            OrderSort(*sort, *limit->Limit() + limit->Offset());
        }
    }
    for (const PlanPtr &child : plan.Children())
    {
        UseIndexOrder(*child);
    }
}

} // namespace

PlanPtr Optimize(PlanPtr plan, const OptimizeOptions &options)
{
    // Most statements have no subquery to take apart: no need to walk and rebuild their filters.
    if (PlanHasSubquery(*plan))
    {
        IndexSource indexes(*plan);
        Decorrelate(plan, nullptr, indexes);
    }
    FoldPlan(*plan, options);
    plan = PushDown(std::move(plan), {});
    OrderJoins(plan, true);
    // Before pruning, so that a column only a filter the index applies needed isn't read.
    if (options.use_indexes)
    {
        ChooseIndexJoins(*plan);
        ChooseIndexes(*plan);
        UseIndexOrder(*plan);
    }
    Prune(*plan, AllOf(*plan));
    return plan;
}

} // namespace mapsql
