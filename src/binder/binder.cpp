#include "binder/binder.h"

#include "binder/expression_binder.h"
#include "binder/type_rules.h"
#include "catalog/database.h"
#include "common/casting.h"
#include "execution/cast.h"
#include "execution/expression_executor.h"
#include "parser/parser.h"
#include "parser/token.h"
#include "types/number.h"

#include <algorithm>
#include <memory>
#include <optional>

namespace mapsql
{
namespace
{

class QueryBinder;

// A column a FROM item makes visible.
struct ScopeColumn
{
    std::string name;
    LogicalType type;
    ColumnBinding binding;
    // A column of JOIN ... USING's right side: reachable only by its qualified name, since the
    // unqualified name means the merged column.
    bool hidden = false;
    // For a USING column of a RIGHT or FULL join, what the unqualified name means (the right
    // side's column, or coalesce(left, right)); otherwise the binding itself.
    std::shared_ptr<const BoundExpr> merged;
};

// A FROM item as names see it: its alias (or table name) and its columns.
struct ScopeEntry
{
    std::string alias;
    std::vector<ScopeColumn> columns;
};

struct CteDefinition
{
    std::string name;
    PlanPtr plan;
    std::vector<std::string> names;
};

// The CTEs a WITH clause defines, and those of the enclosing WITH clauses.
struct CteScope
{
    std::vector<std::shared_ptr<CteDefinition>> ctes;
    const CteScope *parent = nullptr;

    const CteDefinition *Find(std::string_view name) const
    {
        for (const CteScope *scope = this; scope != nullptr; scope = scope->parent)
        {
            for (const std::shared_ptr<CteDefinition> &cte : scope->ctes)
            {
                if (cte->name == name)
                {
                    return cte.get();
                }
            }
        }
        return nullptr;
    }
};

// The names one SELECT sees: the FROM items, then (with a depth) the enclosing queries'.
class QueryScope final : public ExpressionScope
{
public:
    QueryScope(QueryBinder &binder, QueryScope *outer, std::size_t level, const CteScope *ctes)
        : binder_(binder), outer_(outer), level_(level), ctes_(ctes)
    {
    }

    Result<ExprPtr> BindColumn(const ast::NameRef &name) override;
    Result<ExprPtr> BindSubquery(SubqueryKind kind, const ast::Query &query, ExprPtr operand,
                                 SourceSpan span) override;
    const ScriptNames *Names() const noexcept override;

    QueryScope *Outer() const noexcept { return outer_; }
    std::size_t Level() const noexcept { return level_; }
    const CteScope *Ctes() const noexcept { return ctes_; }

    std::vector<ScopeEntry> entries;

private:
    QueryBinder &binder_;
    QueryScope *outer_;
    std::size_t level_; // how many subqueries deep this query is
    const CteScope *ctes_;
};

Status NotFound(std::string message, SourceSpan span)
{
    return Status(ErrorCode::kNotFound, std::move(message)).WithSpan(span);
}

Status QueryTypeError(std::string message, SourceSpan span)
{
    return Status(ErrorCode::kTypeError, std::move(message)).WithSpan(span);
}

Status IncompleteQuery(SourceSpan span)
{
    return Status(ErrorCode::kSyntaxError, "the query is incomplete").WithSpan(span);
}

ExprPtr ColumnRef(ColumnBinding binding, LogicalType type, std::string name, SourceSpan span = {},
                  std::uint32_t depth = 0)
{
    return std::make_unique<BoundColumnRef>(binding, type, std::move(name), span, depth);
}

// References to every output column of a plan, named.
std::vector<ExprPtr> OutputRefs(const LogicalPlan &plan, const std::vector<std::string> &names)
{
    const std::vector<ColumnBinding> bindings = plan.Bindings();
    const std::vector<LogicalType> types = plan.Types();
    std::vector<ExprPtr> refs;
    for (std::size_t i = 0; i < bindings.size(); ++i)
    {
        refs.push_back(ColumnRef(bindings[i], types[i], names[i]));
    }
    return refs;
}

// The integer a literal such as the 2 of ORDER BY 2 spells, if the expression is one.
std::optional<std::int64_t> PositionLiteral(const ast::Expr &expr)
{
    const std::optional<ast::Literal> literal = ast::Literal::Cast(expr.Syntax());
    if (!literal || literal->Token() == nullptr || literal->Token()->Kind() != TokenKind::kInteger)
    {
        return std::nullopt;
    }
    const Result<Value> value = NumericLiteral(literal->Token()->Text());
    if (!value.IsOk())
    {
        return std::nullopt;
    }
    return value->GetInteger();
}

// The single name of an unqualified column reference such as `total`, if the expression is one.
std::optional<std::string> SimpleName(const ast::Expr &expr)
{
    const std::optional<ast::NameRef> ref = ast::NameRef::Cast(expr.Syntax());
    if (!ref)
    {
        return std::nullopt;
    }
    const std::vector<ast::Name> parts = ref->Parts();
    if (parts.size() != 1)
    {
        return std::nullopt;
    }
    return parts[0].Value();
}

bool ContainsAggregate(const BoundExpr &expr)
{
    bool found = false;
    ForEachExpr(expr, [&](const BoundExpr &node) { found = found || isa<BoundAggregate>(&node); });
    return found;
}

// Sets the depth of every column reference, for an expression moved into an enclosing query's
// view (USING's merged columns, referenced from a subquery).
void AddDepth(BoundExpr &expr, std::uint32_t depth)
{
    if (auto *ref = dyn_cast<BoundColumnRef>(&expr))
    {
        ref->SetDepth(ref->Depth() + depth);
    }
    for (ExprPtr &child : expr.MutableChildren())
    {
        AddDepth(*child, depth);
    }
}

// The name of a select item without an alias: a column's name, or the expression as written
// (as SQLite names it): `count(*)`, `a + 1`.
std::string DefaultName(const ast::Expr &expr)
{
    if (const std::optional<ast::NameRef> ref = ast::NameRef::Cast(expr.Syntax()))
    {
        const std::vector<ast::Name> parts = ref->Parts();
        if (!parts.empty())
        {
            return parts.back().Value();
        }
    }
    return std::string(expr.Text());
}

struct SelectItem
{
    ExprPtr expr;
    std::string name;
};

struct OrderKey
{
    std::optional<std::size_t> item; // a select item, by position
    ExprPtr expr;                    // otherwise an expression of the input
    bool descending = false;
    bool nulls_first = true;
};

// Binds a FROM item and returns its plan with the entries it adds to the scope.
struct BoundRelation
{
    PlanPtr plan;
    std::vector<ScopeEntry> entries;
};

class QueryBinder
{
public:
    explicit QueryBinder(Database &database, const ScriptNames *names = nullptr)
        : database_(database), names_(names)
    {
        correlated_.push_back(false);
    }

    const ScriptNames *Names() const noexcept { return names_; }

    Result<BoundQuery> BindQuery(const ast::Query &query, QueryScope *outer, std::size_t level,
                                 const CteScope *ctes);

    // A subquery one level deeper; Leave() says whether anything in it referred to an enclosing
    // query.
    std::size_t Enter()
    {
        correlated_.push_back(false);
        return correlated_.size() - 1;
    }
    bool Leave()
    {
        const bool correlated = correlated_.back();
        correlated_.pop_back();
        return correlated;
    }
    // A name used at `used_level` resolved in the query at `found_level`: every subquery between
    // them is correlated.
    void MarkCorrelated(std::size_t found_level, std::size_t used_level)
    {
        for (std::size_t level = found_level + 1; level <= used_level; ++level)
        {
            correlated_[level] = true;
        }
    }

    std::uint32_t NewIndex() noexcept { return next_index_++; }

private:
    Result<BoundQuery> BindBody(const SyntaxNode *body, QueryScope *outer, std::size_t level,
                                const CteScope *ctes, std::span<const ast::OrderItem> order);
    Result<BoundQuery> BindSelect(const ast::SelectCore &core, QueryScope *outer, std::size_t level,
                                  const CteScope *ctes, std::span<const ast::OrderItem> order);
    Result<BoundQuery> BindValues(const ast::ValuesCore &values, QueryScope *outer,
                                  std::size_t level, const CteScope *ctes);
    Result<BoundQuery> BindSetOperation(const ast::SetOperation &operation, QueryScope *outer,
                                        std::size_t level, const CteScope *ctes);
    Result<BoundRelation> BindFromItem(const SyntaxNode *item, QueryScope *outer, std::size_t level,
                                       const CteScope *ctes);
    Result<BoundRelation> BindJoin(const ast::Join &join, QueryScope *outer, std::size_t level,
                                   const CteScope *ctes);
    // Sorts a bound query by its output columns (for set operations and VALUES).
    Status BindOutputOrder(BoundQuery &query, std::span<const ast::OrderItem> order,
                           QueryScope *outer, std::size_t level, const CteScope *ctes);
    Status BindLimit(BoundQuery &query, const ast::Query &syntax);

    // A view's query, bound on its own (it can't see the query that uses it), with the view's
    // column names.
    Result<BoundQuery> BindView(const ViewSchema &view, std::size_t level)
    {
        if (view_depth_ > 32)
        {
            return Status(ErrorCode::kInvalidArgument,
                          "the view " + view.name + " refers to views too deeply (a cycle?)");
        }
        const auto in_view = [&](const Status &status)
        { return Status(status.Code(), "in the view " + view.name + ": " + status.Message()); };
        MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseScript(view.sql));
        std::optional<ast::Query> query;
        for (const SyntaxNode *statement : ast::Script(tree.Root()).Statements())
        {
            query = ast::Query::Cast(statement->ChildOfKind(NodeKind::kQuery));
        }
        if (tree.HasErrors() || !query)
        {
            return Status(ErrorCode::kCorruption,
                          "the view " + view.name + "'s query doesn't parse");
        }
        ++view_depth_;
        Result<BoundQuery> bound = BindQuery(*query, nullptr, level, nullptr);
        --view_depth_;
        if (!bound.IsOk())
        {
            return in_view(bound.GetStatus());
        }
        if (!view.columns.empty())
        {
            if (view.columns.size() != bound->names.size())
            {
                return Status(ErrorCode::kInvalidArgument,
                              "the view " + view.name + " names " +
                                  std::to_string(view.columns.size()) +
                                  " columns, but its query now returns " +
                                  std::to_string(bound->names.size()));
            }
            bound->names = view.columns;
        }
        return bound;
    }

    // A plan whose output columns get a fresh table index (and possibly new names), so that two
    // uses of one CTE, say, never share bindings.
    BoundRelation Rename(PlanPtr plan, const std::vector<std::string> &names, std::string alias);

    Database &database_;
    const ScriptNames *names_;
    std::vector<bool> correlated_; // for each subquery level being bound
    std::uint32_t next_index_ = 0;
    int view_depth_ = 0;
};

// ----- Name resolution ----------------------------------------------------------------------

const ScriptNames *QueryScope::Names() const noexcept
{
    return binder_.Names();
}

Result<ExprPtr> QueryScope::BindColumn(const ast::NameRef &name)
{
    const std::vector<ast::Name> parts = name.Parts();
    const SourceSpan span = name.Span();
    const std::string text(name.Text());
    if (parts.empty() || parts.size() > 2)
    {
        return NotFound("there is no column " + text, span);
    }
    const std::string column = parts.back().Value();
    const std::optional<std::string> table =
        parts.size() == 2 ? std::optional<std::string>(parts[0].Value()) : std::nullopt;
    // The script's variable of that name (or row field), which must not clash with a column.
    const ScriptNames *names = binder_.Names();
    const Value *variable = nullptr;
    if (names != nullptr)
    {
        variable = table ? names->Field(*table, column) : names->Variable(column);
        if (table && variable == nullptr && names->IsRow(*table))
        {
            bool alias_exists = false;
            for (QueryScope *scope = this; scope != nullptr; scope = scope->outer_)
            {
                for (const ScopeEntry &entry : scope->entries)
                {
                    alias_exists = alias_exists || entry.alias == *table;
                }
            }
            if (!alias_exists)
            {
                return NotFound("the row " + *table + " has no field " + column, span);
            }
        }
        if (!table && variable == nullptr && names->IsRow(column))
        {
            return Status(ErrorCode::kTypeError,
                          column + " is a row; use one of its fields, as in " + column + ".name")
                .WithSpan(span);
        }
    }
    std::uint32_t depth = 0;
    for (QueryScope *scope = this; scope != nullptr; scope = scope->outer_, ++depth)
    {
        const ScopeColumn *found = nullptr;
        const ScopeEntry *found_in = nullptr;
        for (const ScopeEntry &entry : scope->entries)
        {
            if (table && entry.alias != *table)
            {
                continue;
            }
            for (const ScopeColumn &candidate : entry.columns)
            {
                if (candidate.name != column || (candidate.hidden && !table))
                {
                    continue;
                }
                if (found != nullptr)
                {
                    return NotFound("column " + column + " is ambiguous: " + found_in->alias +
                                        " and " + entry.alias + " both have one",
                                    span);
                }
                found = &candidate;
                found_in = &entry;
            }
            if (table && found == nullptr && variable == nullptr)
            {
                return NotFound(*table + " has no column " + column, span);
            }
        }
        if (found == nullptr)
        {
            continue;
        }
        if (variable != nullptr)
        {
            return NotFound(
                text + " is both a column of " + found_in->alias + " and " +
                    (table ? "a field of the row variable " + *table : std::string("a variable")) +
                    "; write " +
                    (table ? "the column with another alias" : found_in->alias + "." + column) +
                    " for the column",
                span);
        }
        binder_.MarkCorrelated(scope->level_, level_);
        if (found->merged != nullptr && !table)
        {
            ExprPtr merged = found->merged->Clone();
            AddDepth(*merged, depth);
            return merged;
        }
        return ColumnRef(found->binding, found->type, text, span, depth);
    }
    if (variable != nullptr)
    {
        return std::make_unique<BoundConstant>(*variable, span);
    }
    if (table)
    {
        return NotFound("there is no table " + *table + " in this query", span);
    }
    return NotFound("there is no column " + column, span);
}

Result<ExprPtr> QueryScope::BindSubquery(SubqueryKind kind, const ast::Query &query,
                                         ExprPtr operand, SourceSpan span)
{
    const std::size_t level = binder_.Enter();
    Result<BoundQuery> bound = binder_.BindQuery(query, this, level, ctes_);
    const bool correlated = binder_.Leave();
    MAPSQL_RETURN_IF_ERROR(bound.GetStatus());
    PlanPtr plan = std::move(bound->plan);
    const std::vector<LogicalType> types = plan->Types();
    if (kind == SubqueryKind::kExists)
    {
        return std::make_unique<BoundSubquery>(kind, std::move(plan), std::vector<ExprPtr>{},
                                               LogicalType::Boolean(), correlated, span);
    }
    if (types.size() != 1)
    {
        return QueryTypeError(std::string(kind == SubqueryKind::kScalar
                                              ? "a subquery used as a value"
                                              : "the subquery of IN") +
                                  " must return one column, not " + std::to_string(types.size()),
                              span);
    }
    if (kind == SubqueryKind::kScalar)
    {
        return std::make_unique<BoundSubquery>(kind, std::move(plan), std::vector<ExprPtr>{},
                                               types[0], correlated, span);
    }
    // IN: the operand and the subquery's column get one type, so equal values encode equally.
    const Result<OperatorTypes> comparison = ComparisonTypes(operand->Type(), types[0]);
    if (!comparison.IsOk())
    {
        return comparison.GetStatus().WithSpan(span);
    }
    LogicalType key = CommonType(operand->Type(), types[0]).value_or(operand->Type());
    if (IsNull(key))
    {
        key = LogicalType::Boolean(); // NULL IN (SELECT NULL): any type will do
    }
    if (!(types[0] == key))
    {
        std::vector<ExprPtr> casted;
        casted.push_back(ImplicitCast(std::move(OutputRefs(*plan, bound->names)[0]), key));
        plan =
            std::make_unique<ProjectPlan>(std::move(plan), std::move(casted), binder_.NewIndex());
    }
    std::vector<ExprPtr> children;
    children.push_back(ImplicitCast(std::move(operand), key));
    return std::make_unique<BoundSubquery>(kind, std::move(plan), std::move(children),
                                           LogicalType::Boolean(), correlated, span);
}

// ----- Queries ------------------------------------------------------------------------------

BoundRelation QueryBinder::Rename(PlanPtr plan, const std::vector<std::string> &names,
                                  std::string alias)
{
    const std::uint32_t index = NewIndex();
    std::vector<ExprPtr> refs = OutputRefs(*plan, names);
    ScopeEntry entry{std::move(alias), {}};
    for (std::size_t i = 0; i < refs.size(); ++i)
    {
        entry.columns.push_back(
            {names[i], refs[i]->Type(), {index, static_cast<std::uint32_t>(i)}, false, nullptr});
    }
    BoundRelation relation;
    relation.plan = std::make_unique<ProjectPlan>(std::move(plan), std::move(refs), index);
    relation.entries.push_back(std::move(entry));
    return relation;
}

Result<BoundQuery> QueryBinder::BindQuery(const ast::Query &query, QueryScope *outer,
                                          std::size_t level, const CteScope *ctes)
{
    CteScope own;
    own.parent = ctes;
    if (const std::optional<ast::WithClause> with = query.With())
    {
        if (with->IsRecursive())
        {
            return Status(ErrorCode::kNotSupported, "WITH RECURSIVE isn't supported yet")
                .WithSpan(with->Span());
        }
        for (const ast::Cte &cte : with->Ctes())
        {
            const std::optional<ast::Name> name = cte.Name();
            const std::optional<ast::Query> cte_query = cte.Query();
            if (!name || !cte_query)
            {
                return IncompleteQuery(cte.Span());
            }
            const std::string cte_name = name->Value();
            for (const std::shared_ptr<CteDefinition> &earlier : own.ctes)
            {
                if (earlier->name == cte_name)
                {
                    return Status(ErrorCode::kAlreadyExists,
                                  "the WITH clause defines " + cte_name + " twice")
                        .WithSpan(name->Span());
                }
            }
            MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindQuery(*cte_query, outer, level, &own));
            const std::vector<ast::Name> columns = cte.Columns();
            if (!columns.empty())
            {
                if (columns.size() != bound.names.size())
                {
                    return QueryTypeError(cte_name + " names " + std::to_string(columns.size()) +
                                              " columns, but its query returns " +
                                              std::to_string(bound.names.size()),
                                          cte.Span());
                }
                for (std::size_t i = 0; i < columns.size(); ++i)
                {
                    bound.names[i] = columns[i].Value();
                }
            }
            own.ctes.push_back(std::make_shared<CteDefinition>(
                CteDefinition{cte_name, std::move(bound.plan), std::move(bound.names)}));
        }
    }
    const CteScope *visible = own.ctes.empty() ? ctes : &own;
    const SyntaxNode *body = query.Body();
    if (body == nullptr)
    {
        return IncompleteQuery(query.Span());
    }
    const std::vector<ast::OrderItem> order = query.OrderBy();
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindBody(body, outer, level, visible, order));
    MAPSQL_RETURN_IF_ERROR(BindLimit(bound, query));
    return bound;
}

Result<BoundQuery> QueryBinder::BindBody(const SyntaxNode *body, QueryScope *outer,
                                         std::size_t level, const CteScope *ctes,
                                         std::span<const ast::OrderItem> order)
{
    if (const std::optional<ast::SelectCore> core = ast::SelectCore::Cast(body))
    {
        return BindSelect(*core, outer, level, ctes, order);
    }
    Result<BoundQuery> bound = Status(ErrorCode::kInternal, "an unknown query body");
    if (const std::optional<ast::ValuesCore> values = ast::ValuesCore::Cast(body))
    {
        bound = BindValues(*values, outer, level, ctes);
    }
    else if (const std::optional<ast::SetOperation> operation = ast::SetOperation::Cast(body))
    {
        bound = BindSetOperation(*operation, outer, level, ctes);
    }
    else if (const std::optional<ast::ParenQuery> paren = ast::ParenQuery::Cast(body))
    {
        const std::optional<ast::Query> inner = paren->Inner();
        if (!inner)
        {
            return IncompleteQuery(body->Span());
        }
        bound = BindQuery(*inner, outer, level, ctes);
    }
    else
    {
        return IncompleteQuery(body->Span());
    }
    MAPSQL_RETURN_IF_ERROR(bound.GetStatus());
    if (!order.empty())
    {
        MAPSQL_RETURN_IF_ERROR(BindOutputOrder(*bound, order, outer, level, ctes));
    }
    return bound;
}

Result<BoundRelation> QueryBinder::BindFromItem(const SyntaxNode *item, QueryScope *outer,
                                                std::size_t level, const CteScope *ctes)
{
    switch (item->Kind())
    {
    case NodeKind::kTableRef:
    {
        const ast::TableRef ref(item);
        const std::optional<ast::NameChain> chain = ref.Table();
        if (!chain)
        {
            return IncompleteQuery(item->Span());
        }
        const std::vector<ast::Name> parts = chain->Parts();
        if (parts.size() != 1)
        {
            return Status(ErrorCode::kNotSupported,
                          "qualified names such as " + std::string(chain->Text()) +
                              " aren't supported yet; MapSQL has no schemas")
                .WithSpan(chain->Span());
        }
        const std::string name = parts[0].Value();
        const std::optional<ast::Name> alias_name = ref.Alias();
        const std::string alias = alias_name ? alias_name->Value() : name;
        if (const CteDefinition *cte = ctes != nullptr ? ctes->Find(name) : nullptr)
        {
            return Rename(cte->plan->Clone(), cte->names, alias);
        }
        if (const ViewSchema *view = database_.FindView(name))
        {
            MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindView(*view, level));
            BoundRelation relation = Rename(std::move(bound.plan), bound.names, alias);
            cast<ProjectPlan>(relation.plan.get())->SetView(view->name);
            return relation;
        }
        Table *table = database_.FindTable(name);
        if (table == nullptr)
        {
            return NotFound("there is no table " + name, chain->Span());
        }
        const std::uint32_t index = NewIndex();
        std::vector<std::uint32_t> columns;
        ScopeEntry entry{alias, {}};
        for (std::uint32_t i = 0; i < table->Columns().size(); ++i)
        {
            columns.push_back(i);
            entry.columns.push_back(
                {table->Columns()[i].name, table->Columns()[i].type, {index, i}, false, nullptr});
        }
        BoundRelation relation;
        relation.plan = std::make_unique<ScanPlan>(*table, alias, index, std::move(columns));
        relation.entries.push_back(std::move(entry));
        return relation;
    }
    case NodeKind::kSubqueryRef:
    {
        const ast::SubqueryRef ref(item);
        const std::optional<ast::Query> query = ref.Query();
        const std::optional<ast::Name> alias = ref.Alias();
        if (!query || !alias)
        {
            return IncompleteQuery(item->Span());
        }
        // A derived table can't see the other FROM items, only the enclosing queries.
        MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindQuery(*query, outer, level, ctes));
        return Rename(std::move(bound.plan), bound.names, alias->Value());
    }
    case NodeKind::kParenJoin:
    {
        const SyntaxNode *inner = ast::ParenJoin(item).Inner();
        if (inner == nullptr)
        {
            return IncompleteQuery(item->Span());
        }
        return BindFromItem(inner, outer, level, ctes);
    }
    case NodeKind::kJoin:
        return BindJoin(ast::Join(item), outer, level, ctes);
    default:
        return IncompleteQuery(item->Span());
    }
}

Status CheckAliases(const std::vector<ScopeEntry> &left, const std::vector<ScopeEntry> &right,
                    SourceSpan span)
{
    for (const ScopeEntry &a : left)
    {
        for (const ScopeEntry &b : right)
        {
            if (a.alias == b.alias)
            {
                return Status(ErrorCode::kAlreadyExists,
                              "the name " + a.alias +
                                  " appears twice in FROM; give one of them an alias")
                    .WithSpan(span);
            }
        }
    }
    return Status::Ok();
}

// The one visible column of that name among the entries, for USING.
ScopeColumn *FindUsingColumn(std::vector<ScopeEntry> &entries, const std::string &name)
{
    ScopeColumn *found = nullptr;
    for (ScopeEntry &entry : entries)
    {
        for (ScopeColumn &column : entry.columns)
        {
            if (column.name == name && !column.hidden)
            {
                if (found != nullptr)
                {
                    return nullptr;
                }
                found = &column;
            }
        }
    }
    return found;
}

Result<BoundRelation> QueryBinder::BindJoin(const ast::Join &join, QueryScope *outer,
                                            std::size_t level, const CteScope *ctes)
{
    const SyntaxNode *left_syntax = join.Left();
    const SyntaxNode *right_syntax = join.Right();
    if (left_syntax == nullptr || right_syntax == nullptr)
    {
        return IncompleteQuery(join.Span());
    }
    MAPSQL_ASSIGN_OR_RETURN(BoundRelation left, BindFromItem(left_syntax, outer, level, ctes));
    MAPSQL_ASSIGN_OR_RETURN(BoundRelation right, BindFromItem(right_syntax, outer, level, ctes));
    MAPSQL_RETURN_IF_ERROR(CheckAliases(left.entries, right.entries, right_syntax->Span()));
    JoinKind kind = JoinKind::kInner;
    switch (join.GetType())
    {
    case ast::Join::Type::kInner:
        kind = JoinKind::kInner;
        break;
    case ast::Join::Type::kLeft:
        kind = JoinKind::kLeft;
        break;
    case ast::Join::Type::kRight:
        kind = JoinKind::kRight;
        break;
    case ast::Join::Type::kFull:
        kind = JoinKind::kFull;
        break;
    case ast::Join::Type::kCross:
        kind = JoinKind::kCross;
        break;
    }
    ExprPtr condition;
    if (const std::optional<ast::Expr> on = join.On())
    {
        QueryScope scope(*this, outer, level, ctes);
        scope.entries = left.entries;
        scope.entries.insert(scope.entries.end(), right.entries.begin(), right.entries.end());
        ExpressionBinder binder(&scope);
        binder.ForbidAggregates("ON");
        MAPSQL_ASSIGN_OR_RETURN(condition, binder.BindCondition(*on, "ON"));
    }
    else if (join.HasUsing())
    {
        std::vector<ExprPtr> equalities;
        for (const ast::Name &name : join.Using())
        {
            const std::string column = name.Value();
            ScopeColumn *l = FindUsingColumn(left.entries, column);
            ScopeColumn *r = FindUsingColumn(right.entries, column);
            if (l == nullptr || r == nullptr)
            {
                return NotFound("the USING column " + column + " must be in both sides of the " +
                                    "join, once each",
                                name.Span());
            }
            ExprPtr l_ref = ColumnRef(l->binding, l->type, column, name.Span());
            ExprPtr r_ref = ColumnRef(r->binding, r->type, column, name.Span());
            ExprPtr merged;
            if (kind == JoinKind::kRight)
            {
                merged = r_ref->Clone();
            }
            else if (kind == JoinKind::kFull)
            {
                // coalesce(left, right), as a CASE.
                const std::optional<LogicalType> type = CommonType(l->type, r->type);
                if (!type)
                {
                    return QueryTypeError("can't compare " + l->type.ToString() + " with " +
                                              r->type.ToString(),
                                          name.Span());
                }
                ExprPtr l_value = ImplicitCast(l_ref->Clone(), *type);
                std::vector<ExprPtr> children;
                children.push_back(std::make_unique<BoundUnary>(
                    UnaryOp::kIsNotNull, l_value->Clone(), LogicalType::Boolean(), name.Span()));
                children.push_back(std::move(l_value));
                children.push_back(ImplicitCast(r_ref->Clone(), *type));
                merged = std::make_unique<BoundCase>(std::move(children), *type, name.Span());
            }
            MAPSQL_ASSIGN_OR_RETURN(ExprPtr equal, MakeBinary(BinaryOp::kEqual, std::move(l_ref),
                                                              std::move(r_ref), name.Span()));
            equalities.push_back(std::move(equal));
            if (merged != nullptr)
            {
                l->type = merged->Type();
                l->merged = std::move(merged);
            }
            r->hidden = true;
        }
        condition = JoinConjunction(std::move(equalities));
    }
    else if (kind != JoinKind::kCross)
    {
        return IncompleteQuery(join.Span());
    }
    BoundRelation relation;
    relation.plan = std::make_unique<JoinPlan>(kind, std::move(left.plan), std::move(right.plan),
                                               std::move(condition));
    relation.entries = std::move(left.entries);
    for (ScopeEntry &entry : right.entries)
    {
        relation.entries.push_back(std::move(entry));
    }
    return relation;
}

// Replaces, after GROUP BY, every grouped expression with its group column and every aggregate
// with its aggregate column; any other column of the input left over is an error.
class GroupRewriter
{
public:
    GroupRewriter(const std::vector<ExprPtr> &groups, std::vector<ExprPtr> &aggregates,
                  std::uint32_t group_index, std::uint32_t aggregate_index)
        : groups_(groups), aggregates_(aggregates), group_index_(group_index),
          aggregate_index_(aggregate_index)
    {
    }

    Result<ExprPtr> Rewrite(ExprPtr expr)
    {
        for (std::size_t i = 0; i < groups_.size(); ++i)
        {
            if (expr->Equals(*groups_[i]))
            {
                return ColumnRef({group_index_, static_cast<std::uint32_t>(i)}, expr->Type(),
                                 expr->ToString(), expr->Span());
            }
        }
        if (isa<BoundAggregate>(expr.get()))
        {
            std::size_t position = aggregates_.size();
            for (std::size_t i = 0; i < aggregates_.size(); ++i)
            {
                if (expr->Equals(*aggregates_[i]))
                {
                    position = i;
                }
            }
            ExprPtr ref = ColumnRef({aggregate_index_, static_cast<std::uint32_t>(position)},
                                    expr->Type(), expr->ToString(), expr->Span());
            if (position == aggregates_.size())
            {
                aggregates_.push_back(std::move(expr));
            }
            return ref;
        }
        if (const auto *ref = dyn_cast<BoundColumnRef>(expr.get()); ref && ref->Depth() == 0)
        {
            return Ungrouped(*ref);
        }
        if (auto *subquery = dyn_cast<BoundSubquery>(expr.get()))
        {
            MAPSQL_RETURN_IF_ERROR(RewritePlan(subquery->MutablePlan(), 1));
        }
        for (ExprPtr &child : expr->MutableChildren())
        {
            MAPSQL_ASSIGN_OR_RETURN(child, Rewrite(std::move(child)));
        }
        return expr;
    }

private:
    static Status Ungrouped(const BoundColumnRef &ref)
    {
        return QueryTypeError(ref.Name() + " must appear in GROUP BY or in an aggregate",
                              ref.Span());
    }

    // A correlated subquery's references to this query's columns (at `depth`) now read the
    // group columns.
    Status RewritePlan(LogicalPlan &plan, std::uint32_t depth)
    {
        for (ExprPtr *slot : plan.Expressions())
        {
            MAPSQL_RETURN_IF_ERROR(RewriteOuter(**slot, depth));
        }
        for (const PlanPtr &child : plan.Children())
        {
            MAPSQL_RETURN_IF_ERROR(RewritePlan(*child, depth));
        }
        return Status::Ok();
    }

    Status RewriteOuter(BoundExpr &expr, std::uint32_t depth)
    {
        if (auto *ref = dyn_cast<BoundColumnRef>(&expr); ref && ref->Depth() == depth)
        {
            for (std::size_t i = 0; i < groups_.size(); ++i)
            {
                const auto *group = dyn_cast<BoundColumnRef>(groups_[i].get());
                if (group != nullptr && group->Binding() == ref->Binding())
                {
                    ref->SetBinding({group_index_, static_cast<std::uint32_t>(i)});
                    return Status::Ok();
                }
            }
            return Ungrouped(*ref);
        }
        if (auto *subquery = dyn_cast<BoundSubquery>(&expr))
        {
            MAPSQL_RETURN_IF_ERROR(RewritePlan(subquery->MutablePlan(), depth + 1));
        }
        for (ExprPtr &child : expr.MutableChildren())
        {
            MAPSQL_RETURN_IF_ERROR(RewriteOuter(*child, depth));
        }
        return Status::Ok();
    }

    const std::vector<ExprPtr> &groups_;
    std::vector<ExprPtr> &aggregates_;
    std::uint32_t group_index_;
    std::uint32_t aggregate_index_;
};

Result<BoundQuery> QueryBinder::BindSelect(const ast::SelectCore &core, QueryScope *outer,
                                           std::size_t level, const CteScope *ctes,
                                           std::span<const ast::OrderItem> order)
{
    QueryScope scope(*this, outer, level, ctes);

    // FROM: each item, cross joined with the ones before it.
    PlanPtr plan;
    for (const SyntaxNode *item : core.From())
    {
        MAPSQL_ASSIGN_OR_RETURN(BoundRelation relation, BindFromItem(item, outer, level, ctes));
        MAPSQL_RETURN_IF_ERROR(CheckAliases(scope.entries, relation.entries, item->Span()));
        plan = plan == nullptr ? std::move(relation.plan)
                               : std::make_unique<JoinPlan>(JoinKind::kCross, std::move(plan),
                                                            std::move(relation.plan), nullptr);
        for (ScopeEntry &entry : relation.entries)
        {
            scope.entries.push_back(std::move(entry));
        }
    }
    if (plan == nullptr)
    {
        plan = std::make_unique<SingleRowPlan>();
    }

    if (const std::optional<ast::Expr> where = core.Where())
    {
        ExpressionBinder binder(&scope);
        binder.ForbidAggregates("WHERE");
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr condition, binder.BindCondition(*where, "WHERE"));
        plan = std::make_unique<FilterPlan>(std::move(plan), std::move(condition));
    }

    // The select list.
    ExpressionBinder binder(&scope);
    binder.AllowAggregates();
    std::vector<SelectItem> items;
    for (const ast::SelectItem &item : core.Items())
    {
        if (item.IsWildcard())
        {
            const std::optional<ast::Name> table = item.WildcardTable();
            const std::string wanted = table ? table->Value() : std::string();
            bool matched = false;
            for (const ScopeEntry &entry : scope.entries)
            {
                if (table && entry.alias != wanted)
                {
                    continue;
                }
                matched = true;
                for (const ScopeColumn &column : entry.columns)
                {
                    if (column.hidden && !table)
                    {
                        continue;
                    }
                    ExprPtr expr =
                        column.merged != nullptr && !table
                            ? column.merged->Clone()
                            : ColumnRef(column.binding, column.type,
                                        table ? entry.alias + "." + column.name : column.name,
                                        item.Span());
                    items.push_back({std::move(expr), column.name});
                }
            }
            if (!matched)
            {
                return NotFound(table ? "there is no table " + wanted + " in FROM"
                                      : std::string("SELECT * needs a FROM clause"),
                                item.Span());
            }
            continue;
        }
        const std::optional<ast::Expr> expr = item.Expr();
        if (!expr)
        {
            return IncompleteQuery(item.Span());
        }
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, binder.Bind(*expr));
        const std::optional<ast::Name> alias = item.Alias();
        items.push_back({std::move(bound), alias ? alias->Value() : DefaultName(*expr)});
    }

    // GROUP BY: expressions of the input, select-list positions, or select-list aliases.
    std::vector<ExprPtr> groups;
    for (const ast::Expr &group : core.GroupBy())
    {
        if (const std::optional<std::int64_t> position = PositionLiteral(group))
        {
            if (*position < 1 || static_cast<std::size_t>(*position) > items.size())
            {
                return QueryTypeError("GROUP BY " + std::to_string(*position) +
                                          " is out of range: the select list has " +
                                          std::to_string(items.size()) + " columns",
                                      group.Span());
            }
            const ExprPtr &item = items[static_cast<std::size_t>(*position) - 1].expr;
            if (ContainsAggregate(*item))
            {
                return QueryTypeError("GROUP BY " + std::to_string(*position) +
                                          " refers to an aggregate",
                                      group.Span());
            }
            groups.push_back(item->Clone());
            continue;
        }
        ExpressionBinder group_binder(&scope);
        group_binder.ForbidAggregates("GROUP BY");
        Result<ExprPtr> bound = group_binder.Bind(group);
        if (!bound.IsOk() && bound.GetStatus().Code() == ErrorCode::kNotFound)
        {
            // Not an input column: perhaps a select-list alias.
            if (const std::optional<std::string> name = SimpleName(group))
            {
                for (const SelectItem &item : items)
                {
                    if (item.name == *name && !ContainsAggregate(*item.expr))
                    {
                        bound = item.expr->Clone();
                        break;
                    }
                }
            }
        }
        MAPSQL_RETURN_IF_ERROR(bound.GetStatus());
        groups.push_back(std::move(*bound));
    }

    ExprPtr having;
    if (const std::optional<ast::Expr> having_syntax = core.Having())
    {
        MAPSQL_ASSIGN_OR_RETURN(having, binder.BindCondition(*having_syntax, "HAVING"));
    }

    // ORDER BY: a select-list position or name, or an expression of the input.
    std::vector<OrderKey> keys;
    for (const ast::OrderItem &item : order)
    {
        const std::optional<ast::Expr> expr = item.Expr();
        if (!expr)
        {
            return IncompleteQuery(item.Span());
        }
        OrderKey key;
        key.descending = item.IsDescending();
        key.nulls_first = item.NullsFirst().value_or(!key.descending);
        if (const std::optional<std::int64_t> position = PositionLiteral(*expr))
        {
            if (*position < 1 || static_cast<std::size_t>(*position) > items.size())
            {
                return QueryTypeError("ORDER BY " + std::to_string(*position) +
                                          " is out of range: the select list has " +
                                          std::to_string(items.size()) + " columns",
                                      expr->Span());
            }
            key.item = static_cast<std::size_t>(*position) - 1;
        }
        else if (const std::optional<std::string> name = SimpleName(*expr))
        {
            for (std::size_t i = 0; i < items.size() && !key.item; ++i)
            {
                if (items[i].name == *name)
                {
                    key.item = i;
                }
            }
        }
        if (!key.item)
        {
            MAPSQL_ASSIGN_OR_RETURN(key.expr, binder.Bind(*expr));
        }
        keys.push_back(std::move(key));
    }

    // Aggregation, when there is a GROUP BY, a HAVING or an aggregate anywhere.
    bool aggregated = !groups.empty() || having != nullptr;
    for (const SelectItem &item : items)
    {
        aggregated = aggregated || ContainsAggregate(*item.expr);
    }
    for (const OrderKey &key : keys)
    {
        aggregated = aggregated || (key.expr != nullptr && ContainsAggregate(*key.expr));
    }
    if (aggregated)
    {
        const std::uint32_t group_index = NewIndex();
        const std::uint32_t aggregate_index = NewIndex();
        std::vector<ExprPtr> aggregates;
        GroupRewriter rewriter(groups, aggregates, group_index, aggregate_index);
        for (SelectItem &item : items)
        {
            MAPSQL_ASSIGN_OR_RETURN(item.expr, rewriter.Rewrite(std::move(item.expr)));
        }
        if (having != nullptr)
        {
            MAPSQL_ASSIGN_OR_RETURN(having, rewriter.Rewrite(std::move(having)));
        }
        for (OrderKey &key : keys)
        {
            if (key.expr != nullptr)
            {
                MAPSQL_ASSIGN_OR_RETURN(key.expr, rewriter.Rewrite(std::move(key.expr)));
            }
        }
        plan = std::make_unique<AggregatePlan>(std::move(plan), std::move(groups),
                                               std::move(aggregates), group_index, aggregate_index);
        if (having != nullptr)
        {
            plan = std::make_unique<FilterPlan>(std::move(plan), std::move(having));
        }
    }

    // The projection: the select list, then any ORDER BY expressions it doesn't have.
    std::vector<ExprPtr> exprs;
    std::vector<std::string> names;
    for (SelectItem &item : items)
    {
        exprs.push_back(std::move(item.expr));
        names.push_back(std::move(item.name));
    }
    const std::size_t visible = exprs.size();
    for (OrderKey &key : keys)
    {
        if (key.item)
        {
            continue;
        }
        for (std::size_t i = 0; i < visible && !key.item; ++i)
        {
            if (key.expr->Equals(*exprs[i]))
            {
                key.item = i;
            }
        }
        if (key.item)
        {
            continue;
        }
        if (core.IsDistinct())
        {
            return QueryTypeError("with SELECT DISTINCT, ORDER BY expressions must appear in the "
                                  "select list",
                                  key.expr->Span());
        }
        key.item = exprs.size();
        names.push_back(key.expr->ToString());
        exprs.push_back(std::move(key.expr));
    }
    const std::uint32_t project_index = NewIndex();
    std::vector<LogicalType> types;
    for (const ExprPtr &expr : exprs)
    {
        types.push_back(expr->Type());
    }
    plan = std::make_unique<ProjectPlan>(std::move(plan), std::move(exprs), project_index);
    if (core.IsDistinct())
    {
        plan = std::make_unique<DistinctPlan>(std::move(plan));
    }
    if (!keys.empty())
    {
        std::vector<SortKey> sort;
        for (const OrderKey &key : keys)
        {
            const auto position = static_cast<std::uint32_t>(*key.item);
            sort.push_back({ColumnRef({project_index, position}, types[position], names[position]),
                            key.descending, key.nulls_first});
        }
        plan = std::make_unique<SortPlan>(std::move(plan), std::move(sort));
    }
    if (names.size() > visible)
    {
        // Drop the columns that were only there to sort by.
        std::vector<ExprPtr> refs = OutputRefs(*plan, names);
        refs.resize(visible);
        names.resize(visible);
        plan = std::make_unique<ProjectPlan>(std::move(plan), std::move(refs), NewIndex());
    }
    return BoundQuery{std::move(plan), std::move(names)};
}

Result<BoundQuery> QueryBinder::BindValues(const ast::ValuesCore &values, QueryScope *outer,
                                           std::size_t level, const CteScope *ctes)
{
    QueryScope scope(*this, outer, level, ctes);
    ExpressionBinder binder(&scope);
    binder.ForbidAggregates("VALUES");
    std::vector<std::vector<ExprPtr>> rows;
    for (const ast::Row &row : values.Rows())
    {
        std::vector<ExprPtr> bound_row;
        for (const ast::Expr &value : row.Values())
        {
            MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, binder.Bind(value));
            bound_row.push_back(std::move(bound));
        }
        if (!rows.empty() && bound_row.size() != rows[0].size())
        {
            return QueryTypeError(
                "every row of VALUES must have the same number of values: this one "
                "has " +
                    std::to_string(bound_row.size()) + ", the first " +
                    std::to_string(rows[0].size()),
                row.Span());
        }
        rows.push_back(std::move(bound_row));
    }
    if (rows.empty())
    {
        return IncompleteQuery(values.Span());
    }
    std::vector<LogicalType> types(rows[0].size());
    for (std::size_t column = 0; column < types.size(); ++column)
    {
        for (const std::vector<ExprPtr> &row : rows)
        {
            const std::optional<LogicalType> common =
                CommonType(types[column], row[column]->Type());
            if (!common)
            {
                return QueryTypeError("VALUES can't mix " + types[column].ToString() + " and " +
                                          row[column]->Type().ToString() + " in column " +
                                          std::to_string(column + 1),
                                      row[column]->Span());
            }
            types[column] = *common;
        }
    }
    std::vector<ExprList> lists;
    for (std::vector<ExprPtr> &row : rows)
    {
        for (std::size_t column = 0; column < row.size(); ++column)
        {
            row[column] = ImplicitCast(std::move(row[column]), types[column]);
        }
        lists.emplace_back(std::move(row));
    }
    std::vector<std::string> names;
    for (std::size_t column = 0; column < types.size(); ++column)
    {
        names.push_back("column" + std::to_string(column + 1));
    }
    return BoundQuery{std::make_unique<ValuesPlan>(std::move(lists), std::move(types), NewIndex()),
                      std::move(names)};
}

Result<BoundQuery> QueryBinder::BindSetOperation(const ast::SetOperation &operation,
                                                 QueryScope *outer, std::size_t level,
                                                 const CteScope *ctes)
{
    const SyntaxNode *left_syntax = operation.Left();
    const SyntaxNode *right_syntax = operation.Right();
    if (left_syntax == nullptr || right_syntax == nullptr)
    {
        return IncompleteQuery(operation.Span());
    }
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery left, BindBody(left_syntax, outer, level, ctes, {}));
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery right, BindBody(right_syntax, outer, level, ctes, {}));
    SetOpKind op = SetOpKind::kUnion;
    std::string word = "UNION";
    switch (operation.GetOp())
    {
    case ast::SetOperation::Op::kUnion:
        break;
    case ast::SetOperation::Op::kIntersect:
        op = SetOpKind::kIntersect;
        word = "INTERSECT";
        break;
    case ast::SetOperation::Op::kExcept:
        op = SetOpKind::kExcept;
        word = "EXCEPT";
        break;
    }
    const std::vector<LogicalType> left_types = left.plan->Types();
    const std::vector<LogicalType> right_types = right.plan->Types();
    if (left_types.size() != right_types.size())
    {
        return QueryTypeError(
            "both sides of " + word + " must have the same number of columns, not " +
                std::to_string(left_types.size()) + " and " + std::to_string(right_types.size()),
            operation.Span());
    }
    std::vector<LogicalType> types;
    for (std::size_t i = 0; i < left_types.size(); ++i)
    {
        const std::optional<LogicalType> common = CommonType(left_types[i], right_types[i]);
        if (!common)
        {
            return QueryTypeError(word + " can't combine " + left_types[i].ToString() + " and " +
                                      right_types[i].ToString() + " in column " +
                                      std::to_string(i + 1),
                                  operation.Span());
        }
        types.push_back(*common);
    }
    // Convert a side whose types differ from the shared ones.
    const auto convert = [&](BoundQuery &side)
    {
        if (side.plan->Types() == types)
        {
            return;
        }
        std::vector<ExprPtr> refs = OutputRefs(*side.plan, side.names);
        for (std::size_t i = 0; i < refs.size(); ++i)
        {
            refs[i] = ImplicitCast(std::move(refs[i]), types[i]);
        }
        side.plan =
            std::make_unique<ProjectPlan>(std::move(side.plan), std::move(refs), NewIndex());
    };
    convert(left);
    convert(right);
    PlanPtr plan = std::make_unique<SetOperationPlan>(op, operation.IsAll(), std::move(left.plan),
                                                      std::move(right.plan), NewIndex());
    return BoundQuery{std::move(plan), std::move(left.names)};
}

Status QueryBinder::BindOutputOrder(BoundQuery &query, std::span<const ast::OrderItem> order,
                                    QueryScope *outer, std::size_t level, const CteScope *ctes)
{
    // The output columns, as one nameless FROM entry.
    QueryScope scope(*this, outer, level, ctes);
    const std::vector<ColumnBinding> bindings = query.plan->Bindings();
    const std::vector<LogicalType> types = query.plan->Types();
    ScopeEntry entry;
    for (std::size_t i = 0; i < bindings.size(); ++i)
    {
        entry.columns.push_back({query.names[i], types[i], bindings[i], false, nullptr});
    }
    scope.entries.push_back(std::move(entry));
    ExpressionBinder binder(&scope);
    binder.ForbidAggregates("this ORDER BY");
    std::vector<SortKey> keys;
    for (const ast::OrderItem &item : order)
    {
        const std::optional<ast::Expr> expr = item.Expr();
        if (!expr)
        {
            return IncompleteQuery(item.Span());
        }
        SortKey key;
        key.descending = item.IsDescending();
        key.nulls_first = item.NullsFirst().value_or(!key.descending);
        if (const std::optional<std::int64_t> position = PositionLiteral(*expr))
        {
            if (*position < 1 || static_cast<std::size_t>(*position) > bindings.size())
            {
                return QueryTypeError("ORDER BY " + std::to_string(*position) +
                                          " is out of range: the query has " +
                                          std::to_string(bindings.size()) + " columns",
                                      expr->Span());
            }
            const auto i = static_cast<std::size_t>(*position) - 1;
            key.expr = ColumnRef(bindings[i], types[i], query.names[i]);
        }
        else
        {
            MAPSQL_ASSIGN_OR_RETURN(key.expr.Get(), binder.Bind(*expr));
        }
        keys.push_back(std::move(key));
    }
    query.plan = std::make_unique<SortPlan>(std::move(query.plan), std::move(keys));
    return Status::Ok();
}

// The value of LIMIT or OFFSET: a constant integer of 0 or more, or NULL for none.
Result<std::optional<std::uint64_t>> CountClause(const ast::Expr &expr, std::string_view clause)
{
    ExpressionBinder binder;
    binder.ForbidAggregates(std::string(clause));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, binder.Bind(expr));
    if (!bound->Type().IsInteger() && !IsNull(bound->Type()))
    {
        return QueryTypeError(std::string(clause) + " needs an integer, not " +
                                  bound->Type().ToString(),
                              expr.Span());
    }
    ExecutionContext context;
    Result<Value> value = EvaluateConstant(*bound, context);
    if (!value.IsOk())
    {
        return std::move(value).GetStatus().WithSpan(expr.Span());
    }
    if (value->IsNull())
    {
        return std::optional<std::uint64_t>();
    }
    if (value->GetInteger() < 0)
    {
        return Status(ErrorCode::kDataError, std::string(clause) + " can't be negative (" +
                                                 std::to_string(value->GetInteger()) + ")")
            .WithSpan(expr.Span());
    }
    return std::optional<std::uint64_t>(static_cast<std::uint64_t>(value->GetInteger()));
}

Status QueryBinder::BindLimit(BoundQuery &query, const ast::Query &syntax)
{
    const std::optional<ast::Expr> limit_syntax = syntax.Limit();
    const std::optional<ast::Expr> offset_syntax = syntax.Offset();
    if (!limit_syntax && !offset_syntax)
    {
        return Status::Ok();
    }
    std::optional<std::uint64_t> limit;
    std::uint64_t offset = 0;
    if (limit_syntax)
    {
        MAPSQL_ASSIGN_OR_RETURN(limit, CountClause(*limit_syntax, "LIMIT"));
    }
    if (offset_syntax)
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::optional<std::uint64_t> value,
                                CountClause(*offset_syntax, "OFFSET"));
        offset = value.value_or(0);
    }
    query.plan = std::make_unique<LimitPlan>(std::move(query.plan), limit, offset);
    return Status::Ok();
}

// ----- Changing data ----------------------------------------------------------------------------

Result<Table *> FindTargetTable(Database &database, const std::optional<ast::NameChain> &chain,
                                SourceSpan whole)
{
    if (!chain)
    {
        return IncompleteQuery(whole);
    }
    const std::vector<ast::Name> parts = chain->Parts();
    if (parts.size() != 1)
    {
        return Status(ErrorCode::kNotSupported, "qualified names such as " +
                                                    std::string(chain->Text()) +
                                                    " aren't supported yet; MapSQL has no schemas")
            .WithSpan(chain->Span());
    }
    Table *table = database.FindTable(parts[0].Value());
    if (table == nullptr && database.FindView(parts[0].Value()) != nullptr)
    {
        return Status(ErrorCode::kNotSupported,
                      parts[0].Value() + " is a view; INSERT, UPDATE and DELETE change tables only")
            .WithSpan(chain->Span());
    }
    if (table == nullptr)
    {
        return NotFound("there is no table " + parts[0].Value(), chain->Span());
    }
    return table;
}

// A value for a column: converted as CAST converts between numbers and between texts (checking
// VARCHAR lengths and DECIMAL digits when it runs); any other type is an error.
Result<ExprPtr> ConvertForColumn(ExprPtr value, const Table &table, const ColumnSchema &column)
{
    return ConvertForAssignment(std::move(value), column.type,
                                "the column " + table.Name() + "." + column.name);
}

// A column's DEFAULT, bound, or a NULL of its type.
Result<ExprPtr> DefaultValue(const Table &table, const ColumnSchema &column)
{
    if (!column.default_sql)
    {
        return MakeNull(column.type);
    }
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseExpression(*column.default_sql));
    const SyntaxNode *root = nullptr;
    for (const SyntaxNode *child : tree.Root()->ChildNodes())
    {
        if (ast::Expr::classof(child))
        {
            root = child;
        }
    }
    if (tree.HasErrors() || root == nullptr)
    {
        return Status(ErrorCode::kCorruption, "the DEFAULT of " + table.Name() + "." + column.name +
                                                  " doesn't parse: " + *column.default_sql);
    }
    ExpressionBinder binder;
    binder.ForbidAggregates("DEFAULT");
    Result<ExprPtr> bound = binder.Bind(ast::Expr(root));
    if (!bound.IsOk())
    {
        // The span points into the DEFAULT's text, not the statement's.
        return Status(bound.GetStatus().Code(), "the DEFAULT of " + table.Name() + "." +
                                                    column.name + ": " +
                                                    bound.GetStatus().Message());
    }
    return ConvertForColumn(std::move(*bound), table, column);
}

// The scope of RETURNING: the changed rows, under the table's name (or alias).
Result<BoundQuery> BindReturning(QueryBinder &binder, PlanPtr plan, const Table &table,
                                 const std::string &alias,
                                 const std::vector<ast::SelectItem> &items)
{
    std::vector<std::string> names = table.ColumnNames();
    if (items.empty())
    {
        return BoundQuery{std::move(plan), std::move(names), false};
    }
    QueryScope scope(binder, nullptr, 0, nullptr);
    ScopeEntry entry{alias, {}};
    const std::vector<ColumnBinding> bindings = plan->Bindings();
    for (std::size_t i = 0; i < bindings.size(); ++i)
    {
        entry.columns.push_back({names[i], table.Columns()[i].type, bindings[i], false, nullptr});
    }
    scope.entries.push_back(std::move(entry));
    ExpressionBinder expressions(&scope);
    expressions.ForbidAggregates("RETURNING");
    std::vector<ExprPtr> exprs;
    std::vector<std::string> output;
    for (const ast::SelectItem &item : items)
    {
        if (item.IsWildcard())
        {
            for (std::size_t i = 0; i < bindings.size(); ++i)
            {
                exprs.push_back(ColumnRef(bindings[i], table.Columns()[i].type, names[i]));
                output.push_back(names[i]);
            }
            continue;
        }
        const std::optional<ast::Expr> expr = item.Expr();
        if (!expr)
        {
            return IncompleteQuery(item.Span());
        }
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, expressions.Bind(*expr));
        exprs.push_back(std::move(bound));
        const std::optional<ast::Name> name = item.Alias();
        output.push_back(name ? name->Value() : DefaultName(*expr));
    }
    PlanPtr project =
        std::make_unique<ProjectPlan>(std::move(plan), std::move(exprs), binder.NewIndex());
    return BoundQuery{std::move(project), std::move(output), true};
}

// A scan of a table's rows with their row IDs (column 0), for UPDATE and DELETE, filtered by
// WHERE; `scope` gets the table's columns.
Result<PlanPtr> ScanTargetRows(Table &table, const std::string &alias,
                               const std::optional<ast::Expr> &where, QueryScope &scope,
                               std::uint32_t index)
{
    std::vector<std::uint32_t> columns = {kRowIdColumn};
    ScopeEntry entry{alias, {}};
    for (std::uint32_t i = 0; i < table.Columns().size(); ++i)
    {
        columns.push_back(i);
        entry.columns.push_back(
            {table.Columns()[i].name, table.Columns()[i].type, {index, i}, false, nullptr});
    }
    scope.entries.push_back(std::move(entry));
    PlanPtr plan = std::make_unique<ScanPlan>(table, alias, index, std::move(columns));
    if (where)
    {
        ExpressionBinder expressions(&scope);
        expressions.ForbidAggregates("WHERE");
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr condition, expressions.BindCondition(*where, "WHERE"));
        plan = std::make_unique<FilterPlan>(std::move(plan), std::move(condition));
    }
    return plan;
}

Result<BoundQuery> BindInsertStatement(QueryBinder &binder, Database &database,
                                       const ast::InsertStmt &statement)
{
    MAPSQL_ASSIGN_OR_RETURN(Table * table,
                            FindTargetTable(database, statement.Table(), statement.Span()));
    // The listed columns, or all of them.
    std::vector<std::size_t> targets;
    const std::vector<ast::Name> listed = statement.Columns();
    for (const ast::Name &name : listed)
    {
        const std::optional<std::uint32_t> column = table->FindColumn(name.Value());
        if (!column)
        {
            return NotFound("the table " + table->Name() + " has no column " + name.Value(),
                            name.Span());
        }
        if (std::find(targets.begin(), targets.end(), *column) != targets.end())
        {
            return Status(ErrorCode::kAlreadyExists,
                          "the column " + name.Value() + " is listed twice")
                .WithSpan(name.Span());
        }
        targets.push_back(*column);
    }
    if (listed.empty() && !statement.IsDefaultValues())
    {
        for (std::size_t i = 0; i < table->Columns().size(); ++i)
        {
            targets.push_back(i);
        }
    }
    PlanPtr source;
    std::vector<ExprPtr> values;
    if (statement.IsDefaultValues())
    {
        targets.clear();
        source = std::make_unique<SingleRowPlan>();
    }
    else
    {
        const std::optional<ast::Query> query = statement.Query();
        if (!query)
        {
            return IncompleteQuery(statement.Span());
        }
        MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, binder.BindQuery(*query, nullptr, 0, nullptr));
        if (bound.names.size() != targets.size())
        {
            return QueryTypeError("INSERT into " + std::to_string(targets.size()) +
                                      " columns got rows of " + std::to_string(bound.names.size()) +
                                      " values",
                                  query->Span());
        }
        values = OutputRefs(*bound.plan, bound.names);
        for (ExprPtr &value : values)
        {
            // Point conversion errors at the source query.
            value =
                std::make_unique<BoundColumnRef>(cast<BoundColumnRef>(value.get())->Binding(),
                                                 value->Type(), value->ToString(), query->Span());
        }
        source = std::move(bound.plan);
    }
    std::vector<ExprPtr> row;
    for (std::size_t i = 0; i < table->Columns().size(); ++i)
    {
        const ColumnSchema &column = table->Columns()[i];
        const auto target = std::find(targets.begin(), targets.end(), i);
        if (target == targets.end())
        {
            MAPSQL_ASSIGN_OR_RETURN(ExprPtr value, DefaultValue(*table, column));
            row.push_back(std::move(value));
            continue;
        }
        const auto position = static_cast<std::size_t>(target - targets.begin());
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr value,
                                ConvertForColumn(std::move(values[position]), *table, column));
        row.push_back(std::move(value));
    }
    PlanPtr project =
        std::make_unique<ProjectPlan>(std::move(source), std::move(row), binder.NewIndex());
    PlanPtr insert = std::make_unique<InsertPlan>(*table, std::move(project), binder.NewIndex());
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindReturning(binder, std::move(insert), *table,
                                                            table->Name(), statement.Returning()));
    for (const std::size_t target : targets)
    {
        bound.written.push_back(static_cast<std::uint32_t>(target));
    }
    return bound;
}

Result<BoundQuery> BindUpdateStatement(QueryBinder &binder, Database &database,
                                       const ast::UpdateStmt &statement)
{
    MAPSQL_ASSIGN_OR_RETURN(Table * table,
                            FindTargetTable(database, statement.Table(), statement.Span()));
    const std::optional<ast::Name> alias_name = statement.Alias();
    const std::string alias = alias_name ? alias_name->Value() : table->Name();
    QueryScope scope(binder, nullptr, 0, nullptr);
    const std::uint32_t index = binder.NewIndex();
    MAPSQL_ASSIGN_OR_RETURN(PlanPtr plan,
                            ScanTargetRows(*table, alias, statement.Where(), scope, index));
    std::vector<ExprPtr> assigned(table->Columns().size());
    ExpressionBinder expressions(&scope);
    expressions.ForbidAggregates("UPDATE");
    for (const ast::Assignment &assignment : statement.Assignments())
    {
        const std::optional<ast::Name> name = assignment.Column();
        const std::optional<ast::Expr> value = assignment.Value();
        if (!name || !value)
        {
            return IncompleteQuery(assignment.Span());
        }
        const std::optional<std::uint32_t> column = table->FindColumn(name->Value());
        if (!column)
        {
            return NotFound("the table " + table->Name() + " has no column " + name->Value(),
                            name->Span());
        }
        if (assigned[*column] != nullptr)
        {
            return Status(ErrorCode::kAlreadyExists,
                          "the column " + name->Value() + " is assigned twice")
                .WithSpan(name->Span());
        }
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, expressions.Bind(*value));
        MAPSQL_ASSIGN_OR_RETURN(assigned[*column], ConvertForColumn(std::move(bound), *table,
                                                                    table->Columns()[*column]));
    }
    // The row ID, then the complete new row.
    std::vector<ExprPtr> row;
    std::vector<std::uint32_t> written;
    row.push_back(ColumnRef({index, kRowIdColumn}, LogicalType::BigInt(), "rowid"));
    for (std::uint32_t i = 0; i < table->Columns().size(); ++i)
    {
        if (assigned[i] != nullptr)
        {
            written.push_back(i);
        }
        row.push_back(assigned[i] != nullptr ? std::move(assigned[i])
                                             : ColumnRef({index, i}, table->Columns()[i].type,
                                                         table->Columns()[i].name));
    }
    plan = std::make_unique<ProjectPlan>(std::move(plan), std::move(row), binder.NewIndex());
    PlanPtr update =
        std::make_unique<UpdatePlan>(*table, std::move(plan), binder.NewIndex(), written);
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindReturning(binder, std::move(update), *table,
                                                            alias, statement.Returning()));
    bound.written = std::move(written);
    bound.target_scan = index;
    return bound;
}

Result<BoundQuery> BindDeleteStatement(QueryBinder &binder, Database &database,
                                       const ast::DeleteStmt &statement)
{
    MAPSQL_ASSIGN_OR_RETURN(Table * table,
                            FindTargetTable(database, statement.Table(), statement.Span()));
    const std::optional<ast::Name> alias_name = statement.Alias();
    const std::string alias = alias_name ? alias_name->Value() : table->Name();
    QueryScope scope(binder, nullptr, 0, nullptr);
    const std::uint32_t index = binder.NewIndex();
    MAPSQL_ASSIGN_OR_RETURN(PlanPtr plan,
                            ScanTargetRows(*table, alias, statement.Where(), scope, index));
    PlanPtr remove = std::make_unique<DeletePlan>(*table, std::move(plan), binder.NewIndex());
    MAPSQL_ASSIGN_OR_RETURN(BoundQuery bound, BindReturning(binder, std::move(remove), *table,
                                                            alias, statement.Returning()));
    bound.target_scan = index;
    return bound;
}

} // namespace

Result<ExprPtr> BindRowExpression(Database &database, std::string_view table_name,
                                  std::span<const ColumnSchema> columns, std::string_view sql,
                                  std::uint32_t table_index, std::string_view clause)
{
    const auto without_span = [&](const Status &status)
    {
        return Status(status.Code(),
                      std::string(clause) + " (" + std::string(sql) + "): " + status.Message());
    };
    MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseExpression(sql));
    const SyntaxNode *root = nullptr;
    for (const SyntaxNode *child : tree.Root()->ChildNodes())
    {
        if (ast::Expr::classof(child))
        {
            root = child;
        }
    }
    if (tree.HasErrors() || root == nullptr)
    {
        return Status(ErrorCode::kSyntaxError,
                      std::string(clause) + " (" + std::string(sql) + ") doesn't parse");
    }
    QueryBinder binder(database);
    QueryScope scope(binder, nullptr, 0, nullptr);
    ScopeEntry entry{std::string(table_name), {}};
    for (std::uint32_t i = 0; i < columns.size(); ++i)
    {
        entry.columns.push_back(
            {columns[i].name, columns[i].type, {table_index, i}, false, nullptr});
    }
    scope.entries.push_back(std::move(entry));
    ExpressionBinder expressions(&scope);
    expressions.ForbidAggregates(std::string(clause));
    Result<ExprPtr> bound = expressions.BindCondition(ast::Expr(root), clause);
    if (!bound.IsOk())
    {
        return without_span(bound.GetStatus());
    }
    bool has_subquery = false;
    ForEachExpr(**bound, [&](const BoundExpr &node)
                { has_subquery = has_subquery || isa<BoundSubquery>(&node); });
    if (has_subquery)
    {
        return Status(ErrorCode::kNotSupported,
                      std::string(clause) + " (" + std::string(sql) + ") can't contain a subquery");
    }
    return bound;
}

Result<BoundQuery> Binder::BindInsert(const ast::InsertStmt &statement)
{
    QueryBinder binder(database_, names_);
    return BindInsertStatement(binder, database_, statement);
}

Result<BoundQuery> Binder::BindUpdate(const ast::UpdateStmt &statement)
{
    QueryBinder binder(database_, names_);
    return BindUpdateStatement(binder, database_, statement);
}

Result<BoundQuery> Binder::BindDelete(const ast::DeleteStmt &statement)
{
    QueryBinder binder(database_, names_);
    return BindDeleteStatement(binder, database_, statement);
}

Result<ExprPtr> Binder::BindExpression(const ast::Expr &expr, bool condition,
                                       std::string_view clause)
{
    QueryBinder binder(database_, names_);
    QueryScope scope(binder, nullptr, 0, nullptr);
    ExpressionBinder expressions(&scope);
    expressions.ForbidAggregates(clause.empty() ? std::string("this expression")
                                                : std::string(clause));
    if (condition)
    {
        return expressions.BindCondition(expr, clause);
    }
    return expressions.Bind(expr);
}

Result<BoundQuery> Binder::BindQuery(const ast::Query &query)
{
    QueryBinder binder(database_, names_);
    return binder.BindQuery(query, nullptr, 0, nullptr);
}

} // namespace mapsql
