#include "engine/changes.h"

#include "binder/binder.h"
#include "binder/expression_binder.h"
#include "common/sql_text.h"
#include "execution/cast.h"
#include "execution/expression_executor.h"
#include "parser/parser.h"
#include "types/number.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <unordered_set>

namespace mapsql
{
namespace
{

using Row = std::vector<Value>;

Status Violation(std::string message)
{
    return Status(ErrorCode::kConstraintViolation, std::move(message));
}

// A key that compares values by what they mean: integers and DECIMALs of any scale alike (a
// referencing INTEGER column may meet a BIGINT key). nullopt if a part is NULL, which matches
// nothing.
std::optional<std::string> KeyOf(const Row &row, const std::vector<std::uint32_t> &columns)
{
    std::string key;
    for (const std::uint32_t column : columns)
    {
        const Value &value = row[column];
        if (value.IsNull())
        {
            return std::nullopt;
        }
        std::string part;
        const LogicalType &type = value.Type();
        if (type.IsInteger() || type.Id() == TypeId::kDecimal)
        {
            part = type.IsInteger() ? std::to_string(value.GetInteger())
                                    : FormatDecimal(value.GetInteger(), type.Scale());
            if (part.find('.') != std::string::npos)
            {
                while (part.back() == '0')
                {
                    part.pop_back();
                }
                if (part.back() == '.')
                {
                    part.pop_back();
                }
            }
            part = "n" + part;
        }
        else if (type.IsText())
        {
            part = "t" + std::string(value.GetBytes());
        }
        else
        {
            part = std::to_string(static_cast<int>(type.Id())) + value.ToString();
        }
        key += std::to_string(part.size()) + ":" + part;
    }
    return key;
}

// "(customer, day) = (7, '2026-12-24')", for messages.
std::string Describe(const Table &table, const std::vector<std::uint32_t> &columns, const Row &row)
{
    std::string names;
    std::string values;
    for (std::size_t i = 0; i < columns.size(); ++i)
    {
        const Value &value = row[columns[i]];
        names += (i > 0 ? ", " : "") + table.Columns()[columns[i]].name;
        values += (i > 0 ? ", " : "") + (value.Type().IsText() && !value.IsNull()
                                             ? QuoteSqlString(value.GetBytes())
                                             : value.ToString());
    }
    return "(" + names + ") = (" + values + ")";
}

// What a statement does to one table, with its rows as they were before it.
struct TableChanges
{
    Table *table = nullptr;
    std::map<std::uint64_t, Row> before;   // every row, by ID, as the table holds it now
    std::map<std::uint64_t, Row> replaced; // rows that get new values (ID → new row)
    std::set<std::uint64_t> deleted;
    std::vector<Row> inserted;
    bool changed_rows = false; // whether constraints on new rows need checking

    // The rows the table will have.
    std::vector<const Row *> Final() const
    {
        std::vector<const Row *> rows;
        for (const auto &[id, row] : before)
        {
            if (deleted.contains(id))
            {
                continue;
            }
            const auto found = replaced.find(id);
            rows.push_back(found != replaced.end() ? &found->second : &row);
        }
        for (const Row &row : inserted)
        {
            rows.push_back(&row);
        }
        return rows;
    }

    // The rows that are new or have new values: the ones whose constraints need checking.
    std::vector<const Row *> NewRows() const
    {
        std::vector<const Row *> rows;
        for (const auto &[id, row] : replaced)
        {
            if (!deleted.contains(id))
            {
                rows.push_back(&row);
            }
        }
        for (const Row &row : inserted)
        {
            rows.push_back(&row);
        }
        return rows;
    }

    // The current values of a row the statement hasn't deleted.
    const Row &Current(std::uint64_t id) const
    {
        const auto found = replaced.find(id);
        return found != replaced.end() ? found->second : before.at(id);
    }
};

class Changes
{
public:
    explicit Changes(Database &database) : database_(database) {}

    Result<TableChanges *> For(Table &table)
    {
        auto [found, added] = tables_.try_emplace(&table);
        TableChanges &changes = found->second;
        if (added)
        {
            changes.table = &table;
            MAPSQL_RETURN_IF_ERROR(table.Scan(
                [&](RowId id, std::span<const Value> row)
                {
                    changes.before.emplace(id.Value(), Row(row.begin(), row.end()));
                    return Status::Ok();
                }));
        }
        return &changes;
    }

    // Foreign keys' actions, until no table has deletions or key changes left to look at.
    Status Cascade(std::vector<Table *> work)
    {
        for (int round = 0; !work.empty(); ++round)
        {
            if (round > 1000)
            {
                return Violation("foreign key actions don't come to an end (a cycle?)");
            }
            Table *parent = work.back();
            work.pop_back();
            for (Table *child : database_.ReferencingTables(*parent))
            {
                for (const ConstraintSchema &key : child->Constraints())
                {
                    if (key.kind == ConstraintKind::kForeignKey && key.references == parent->Name())
                    {
                        MAPSQL_ASSIGN_OR_RETURN(const bool more, Act(*parent, *child, key));
                        if (more && std::find(work.begin(), work.end(), child) == work.end())
                        {
                            work.push_back(child);
                        }
                    }
                }
            }
        }
        return Status::Ok();
    }

    Status Check()
    {
        for (auto &[table, changes] : tables_)
        {
            if (changes.changed_rows)
            {
                MAPSQL_RETURN_IF_ERROR(CheckTable(changes));
            }
        }
        return Status::Ok();
    }

    Status Write()
    {
        for (auto &[table, changes] : tables_)
        {
            for (const std::uint64_t id : changes.deleted)
            {
                MAPSQL_RETURN_IF_ERROR(table->Delete(RowId(id)));
            }
            for (const auto &[id, row] : changes.replaced)
            {
                if (!changes.deleted.contains(id))
                {
                    MAPSQL_RETURN_IF_ERROR(table->Update(RowId(id), row).GetStatus());
                }
            }
            for (const Row &row : changes.inserted)
            {
                MAPSQL_RETURN_IF_ERROR(table->Insert(row).GetStatus());
            }
        }
        return Status::Ok();
    }

private:
    // The values a child row gets for SET DEFAULT: each column's DEFAULT, or NULL.
    Result<Value> DefaultValue(const Table &table, std::uint32_t column)
    {
        const ColumnSchema &schema = table.Columns()[column];
        if (!schema.default_sql)
        {
            return Value::Null(schema.type);
        }
        MAPSQL_ASSIGN_OR_RETURN(const SyntaxTree tree, ParseExpression(*schema.default_sql));
        ExpressionBinder binder;
        Result<ExprPtr> bound = Status(ErrorCode::kInternal, "no DEFAULT expression");
        for (const SyntaxNode *child : tree.Root()->ChildNodes())
        {
            if (ast::Expr::classof(child))
            {
                bound = binder.Bind(ast::Expr(child));
            }
        }
        MAPSQL_RETURN_IF_ERROR(bound.GetStatus());
        ExecutionContext context;
        MAPSQL_ASSIGN_OR_RETURN(const Value value, EvaluateConstant(**bound, context));
        return CastValue(value, schema.type);
    }

    // Applies one foreign key of `child` to the keys `parent` loses. Returns whether the child
    // changed (so its own referencing tables need a look).
    Result<bool> Act(Table &parent, Table &child, const ConstraintSchema &key)
    {
        MAPSQL_ASSIGN_OR_RETURN(TableChanges * parents, For(parent));
        // The keys the parent will still have, and those it loses (with the new key of a row
        // whose key changed, for ON UPDATE CASCADE).
        std::set<std::string> remaining;
        for (const Row *row : parents->Final())
        {
            if (std::optional<std::string> value = KeyOf(*row, key.referenced_columns))
            {
                remaining.insert(*value);
            }
        }
        struct Lost
        {
            bool deleted;
            const Row *old_row;
            const Row *new_row;
        };
        std::map<std::string, Lost> lost;
        for (const auto &[id, row] : parents->before)
        {
            const std::optional<std::string> old_key = KeyOf(row, key.referenced_columns);
            if (!old_key || remaining.contains(*old_key))
            {
                continue;
            }
            const bool deleted = parents->deleted.contains(id);
            const auto replaced = parents->replaced.find(id);
            if (!deleted && replaced == parents->replaced.end())
            {
                continue;
            }
            lost.emplace(*old_key, Lost{deleted, &row, deleted ? nullptr : &replaced->second});
        }
        if (lost.empty())
        {
            return false;
        }
        MAPSQL_ASSIGN_OR_RETURN(TableChanges * children, For(child));
        bool changed = false;
        std::vector<std::uint64_t> ids;
        for (const auto &[id, row] : children->before)
        {
            ids.push_back(id);
        }
        for (const std::uint64_t id : ids)
        {
            if (children->deleted.contains(id))
            {
                continue;
            }
            const Row &row = children->Current(id);
            const std::optional<std::string> reference = KeyOf(row, key.columns);
            if (!reference)
            {
                continue;
            }
            const auto found = lost.find(*reference);
            if (found == lost.end())
            {
                continue;
            }
            const Lost &gone = found->second;
            const ReferentialAction action = gone.deleted ? key.on_delete : key.on_update;
            switch (action)
            {
            case ReferentialAction::kNoAction:
            case ReferentialAction::kRestrict:
                return Violation("the FOREIGN KEY " + key.name + " of " + child.Name() +
                                 " still refers to the row of " + parent.Name() + " with " +
                                 Describe(parent, key.referenced_columns, *gone.old_row));
            case ReferentialAction::kCascade:
                if (gone.deleted)
                {
                    children->deleted.insert(id);
                }
                else
                {
                    Row updated = row;
                    for (std::size_t i = 0; i < key.columns.size(); ++i)
                    {
                        MAPSQL_ASSIGN_OR_RETURN(
                            updated[key.columns[i]],
                            CastValue((*gone.new_row)[key.referenced_columns[i]],
                                      child.Columns()[key.columns[i]].type));
                    }
                    children->replaced[id] = std::move(updated);
                }
                break;
            case ReferentialAction::kSetNull:
            case ReferentialAction::kSetDefault:
            {
                Row updated = row;
                for (const std::uint32_t column : key.columns)
                {
                    if (action == ReferentialAction::kSetNull)
                    {
                        updated[column] = Value::Null(child.Columns()[column].type);
                    }
                    else
                    {
                        MAPSQL_ASSIGN_OR_RETURN(updated[column], DefaultValue(child, column));
                    }
                }
                children->replaced[id] = std::move(updated);
                break;
            }
            }
            children->changed_rows = true;
            changed = true;
        }
        return changed;
    }

    Status CheckTable(TableChanges &changes)
    {
        const Table &table = *changes.table;
        const std::vector<const Row *> new_rows = changes.NewRows();
        for (const Row *row : new_rows)
        {
            MAPSQL_RETURN_IF_ERROR(table.CheckRow(*row));
        }
        for (const ConstraintSchema &constraint : table.Constraints())
        {
            switch (constraint.kind)
            {
            case ConstraintKind::kPrimaryKey:
            case ConstraintKind::kUnique:
            {
                std::unordered_set<std::string> seen;
                for (const Row *row : changes.Final())
                {
                    const std::optional<std::string> key = KeyOf(*row, constraint.columns);
                    if (key && !seen.insert(*key).second)
                    {
                        return Violation("rows of " + table.Name() + " would share " +
                                         Describe(table, constraint.columns, *row) +
                                         ", which the " +
                                         std::string(ConstraintKindName(constraint.kind)) + " " +
                                         constraint.name + " forbids");
                    }
                }
                break;
            }
            case ConstraintKind::kCheck:
                MAPSQL_RETURN_IF_ERROR(CheckCondition(table, constraint, new_rows));
                break;
            case ConstraintKind::kForeignKey:
            {
                Table *parent = database_.FindTable(constraint.references);
                if (parent == nullptr)
                {
                    return Status(ErrorCode::kCorruption,
                                  "the FOREIGN KEY " + constraint.name + " refers to a table " +
                                      "that doesn't exist: " + constraint.references);
                }
                MAPSQL_ASSIGN_OR_RETURN(TableChanges * parents, For(*parent));
                std::unordered_set<std::string> keys;
                for (const Row *row : parents->Final())
                {
                    if (std::optional<std::string> key = KeyOf(*row, constraint.referenced_columns))
                    {
                        keys.insert(*key);
                    }
                }
                for (const Row *row : new_rows)
                {
                    const std::optional<std::string> key = KeyOf(*row, constraint.columns);
                    if (key && !keys.contains(*key))
                    {
                        return Violation("the FOREIGN KEY " + constraint.name + " of " +
                                         table.Name() + " needs a row of " + parent->Name() +
                                         " for " + Describe(table, constraint.columns, *row));
                    }
                }
                break;
            }
            }
        }
        return Status::Ok();
    }

    Status CheckCondition(const Table &table, const ConstraintSchema &constraint,
                          const std::vector<const Row *> &rows)
    {
        if (rows.empty())
        {
            return Status::Ok();
        }
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr condition,
                                BindRowExpression(database_, table.Name(), table.Columns(),
                                                  constraint.check_sql, 0, "CHECK"));
        DataChunk chunk;
        chunk.Initialize(table.ColumnTypes());
        for (const Row *row : rows)
        {
            chunk.AppendRow(*row);
        }
        std::vector<ColumnBinding> layout;
        for (std::uint32_t i = 0; i < table.Columns().size(); ++i)
        {
            layout.push_back({0, i});
        }
        ExecutionContext context(&database_);
        MAPSQL_ASSIGN_OR_RETURN(ExpressionEvaluator evaluator,
                                ExpressionEvaluator::Create(*condition, layout, context));
        MAPSQL_ASSIGN_OR_RETURN(const Vector *result, evaluator.Evaluate(chunk));
        for (std::size_t i = 0; i < chunk.size; ++i)
        {
            if (!result->IsNull(i) && result->GetInteger(i) == 0)
            {
                return Violation("a row of " + table.Name() + " breaks the CHECK constraint " +
                                 constraint.name + ": " + constraint.check_sql);
            }
        }
        return Status::Ok();
    }

    Database &database_;
    std::map<Table *, TableChanges> tables_;
};

} // namespace

Status ChangeApplier::Apply(PlanKind kind, Table &table, std::span<const RowId> ids,
                            std::span<const std::vector<Value>> rows)
{
    // Without constraints of its own or tables that refer to it, a table only needs its rows
    // checked; nothing else has to be read.
    if (table.Constraints().empty() && database_.ReferencingTables(table).empty())
    {
        for (const std::vector<Value> &row : rows)
        {
            MAPSQL_RETURN_IF_ERROR(table.CheckRow(row));
        }
        for (std::size_t i = 0; i < std::max(ids.size(), rows.size()); ++i)
        {
            switch (kind)
            {
            case PlanKind::kInsert:
                MAPSQL_RETURN_IF_ERROR(table.Insert(rows[i]).GetStatus());
                break;
            case PlanKind::kUpdate:
                MAPSQL_RETURN_IF_ERROR(table.Update(ids[i], rows[i]).GetStatus());
                break;
            default:
                MAPSQL_RETURN_IF_ERROR(table.Delete(ids[i]));
                break;
            }
        }
        return Status::Ok();
    }
    Changes changes(database_);
    MAPSQL_ASSIGN_OR_RETURN(TableChanges * target, changes.For(table));
    switch (kind)
    {
    case PlanKind::kInsert:
        target->inserted.assign(rows.begin(), rows.end());
        break;
    case PlanKind::kUpdate:
        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            target->replaced[ids[i].Value()] = rows[i];
        }
        break;
    default:
        for (const RowId id : ids)
        {
            target->deleted.insert(id.Value());
        }
        break;
    }
    target->changed_rows = kind != PlanKind::kDelete;
    if (kind != PlanKind::kInsert)
    {
        MAPSQL_RETURN_IF_ERROR(changes.Cascade({&table}));
    }
    MAPSQL_RETURN_IF_ERROR(changes.Check());
    return changes.Write();
}

} // namespace mapsql
