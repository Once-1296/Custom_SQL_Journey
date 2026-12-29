#include "engine/changes.h"

#include "binder/binder.h"
#include "binder/expression_binder.h"
#include "common/casting.h"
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

// The values of a row's `columns`, or nullopt if one is NULL (a key with a NULL matches nothing).
std::optional<std::vector<Value>> KeyValues(const Row &row,
                                            const std::vector<std::uint32_t> &columns)
{
    std::vector<Value> values;
    for (const std::uint32_t column : columns)
    {
        if (row[column].IsNull())
        {
            return std::nullopt;
        }
        values.push_back(row[column]);
    }
    return values;
}

// What a statement does to one table: only the rows it changes, with their stored values read
// when first needed. Every other row is found through an index (Changes::StoredWithKey).
struct TableChanges
{
    Table *table = nullptr;
    std::map<std::uint64_t, Row> replaced; // rows that get new values (ID → new row)
    std::set<std::uint64_t> deleted;
    std::vector<Row> inserted;
    std::map<std::uint64_t, Row> stored; // stored values of rows read so far
    bool changed_rows = false;           // whether constraints on new rows need checking
    // The columns the statement's UPDATE assigns, when every replaced row came from it: each
    // other column of a replaced row is its stored value. Unknown (any column may have changed)
    // once a foreign key's action replaces rows too.
    std::optional<std::vector<std::uint32_t>> written;

    // Whether a replaced row's `columns` are its stored ones, as far as `written` tells.
    bool KeepsColumns(std::span<const std::uint32_t> columns) const
    {
        return written &&
               std::none_of(columns.begin(), columns.end(), [&](std::uint32_t column)
                            { return std::ranges::find(*written, column) != written->end(); });
    }

    // Whether the statement leaves the stored row as it is.
    bool Untouched(std::uint64_t id) const
    {
        return !deleted.contains(id) && !replaced.contains(id);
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
};

class Changes
{
public:
    explicit Changes(Database &database) : database_(database) {}

    Result<TableChanges *> For(Table &table)
    {
        auto [found, added] = tables_.try_emplace(&table);
        found->second.table = &table;
        return &found->second;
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
                    MAPSQL_RETURN_IF_ERROR((changes.written
                                                ? table->Update(RowId(id), row, *changes.written)
                                                : table->Update(RowId(id), row))
                                               .GetStatus());
                }
            }
            for (const Row &row : changes.inserted)
            {
                // CheckTable checked it, with every new row.
                MAPSQL_RETURN_IF_ERROR(table->InsertChecked(row).GetStatus());
            }
        }
        return Status::Ok();
    }

private:
    // A row as the table stores it, read once.
    Result<const Row *> Stored(TableChanges &changes, std::uint64_t id)
    {
        auto found = changes.stored.find(id);
        if (found == changes.stored.end())
        {
            MAPSQL_ASSIGN_OR_RETURN(Row row, changes.table->Get(RowId(id)));
            found = changes.stored.emplace(id, std::move(row)).first;
        }
        return &found->second;
    }

    // A row's values as the statement leaves them (it must not be deleting it).
    Result<const Row *> Current(TableChanges &changes, std::uint64_t id)
    {
        const auto replaced = changes.replaced.find(id);
        if (replaced != changes.replaced.end())
        {
            return &replaced->second;
        }
        return Stored(changes, id);
    }

    // The stored rows of `table` whose `columns` equal `values` (in those columns' types): through
    // an index whose first columns are these, or by reading the whole table when none is.
    Result<std::vector<RowId>> StoredWithKey(Table &table,
                                             const std::vector<std::uint32_t> &columns,
                                             const std::vector<Value> &values)
    {
        for (const std::unique_ptr<TableIndex> &index : table.Indexes())
        {
            const IndexSchema &schema = index->Schema();
            if (schema.kind == IndexKind::kZoneMap || schema.columns.size() < columns.size() ||
                (schema.kind == IndexKind::kHash && schema.columns.size() != columns.size()))
            {
                continue;
            }
            std::vector<Value> ordered;
            for (std::size_t i = 0; i < columns.size(); ++i)
            {
                const auto at = std::find(columns.begin(), columns.end(), schema.columns[i]);
                if (at == columns.end())
                {
                    break;
                }
                ordered.push_back(values[static_cast<std::size_t>(at - columns.begin())]);
            }
            if (ordered.size() != columns.size())
            {
                continue;
            }
            if (auto *tree = dyn_cast<BTreeIndex>(index.get()))
            {
                return tree->Find(ordered);
            }
            return cast<HashTableIndex>(index.get())->Find(ordered);
        }
        std::vector<RowId> ids;
        Row key_row(table.Columns().size());
        for (std::size_t i = 0; i < columns.size(); ++i)
        {
            key_row[columns[i]] = values[i];
        }
        const std::optional<std::string> wanted = KeyOf(key_row, columns);
        MAPSQL_RETURN_IF_ERROR(table.Scan(
            [&](RowId id, std::span<const Value> row)
            {
                if (KeyOf(Row(row.begin(), row.end()), columns) == wanted)
                {
                    ids.push_back(id);
                }
                return Status::Ok();
            }));
        return ids;
    }

    // Key values in another table's column types, or nullopt if one doesn't convert exactly (so
    // no row there can have that key).
    static Result<std::optional<std::vector<Value>>>
    Converted(const std::vector<Value> &values, const Table &table,
              const std::vector<std::uint32_t> &columns)
    {
        std::vector<Value> converted;
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(std::optional<Value> value,
                                    CastExactly(values[i], table.Columns()[columns[i]].type));
            if (!value)
            {
                return std::optional<std::vector<Value>>();
            }
            converted.push_back(std::move(*value));
        }
        return std::optional<std::vector<Value>>(std::move(converted));
    }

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
        // A key the parent's deleted or re-keyed rows had is lost unless a new row has it or a
        // row the statement leaves alone still does.
        std::set<std::string> new_keys;
        for (const Row *row : parents->NewRows())
        {
            if (std::optional<std::string> value = KeyOf(*row, key.referenced_columns))
            {
                new_keys.insert(*value);
            }
        }
        struct Lost
        {
            bool deleted;
            Row old_row;
            std::optional<Row> new_row;
        };
        std::map<std::string, Lost> lost;
        std::set<std::uint64_t> leaving(parents->deleted.begin(), parents->deleted.end());
        for (const auto &[id, row] : parents->replaced)
        {
            leaving.insert(id);
        }
        for (const std::uint64_t id : leaving)
        {
            MAPSQL_ASSIGN_OR_RETURN(const Row *old, Stored(*parents, id));
            const std::optional<std::string> old_key = KeyOf(*old, key.referenced_columns);
            if (!old_key || new_keys.contains(*old_key) || lost.contains(*old_key))
            {
                continue;
            }
            MAPSQL_ASSIGN_OR_RETURN(const std::vector<RowId> holders,
                                    StoredWithKey(parent, key.referenced_columns,
                                                  *KeyValues(*old, key.referenced_columns)));
            if (std::any_of(holders.begin(), holders.end(),
                            [&](RowId holder) { return parents->Untouched(holder.Value()); }))
            {
                continue;
            }
            const bool deleted = parents->deleted.contains(id);
            lost.emplace(*old_key, Lost{deleted, *old,
                                        deleted ? std::nullopt
                                                : std::optional<Row>(parents->replaced.at(id))});
        }
        if (lost.empty())
        {
            return false;
        }
        MAPSQL_ASSIGN_OR_RETURN(TableChanges * children, For(child));
        bool changed = false;
        for (const auto &[lost_key, gone] : lost)
        {
            // The child rows that may refer to it: stored ones with the key (through an index on
            // the foreign key's columns when there is one), and those the statement changes.
            std::set<std::uint64_t> candidates;
            MAPSQL_ASSIGN_OR_RETURN(
                const std::optional<std::vector<Value>> in_child,
                Converted(*KeyValues(gone.old_row, key.referenced_columns), child, key.columns));
            if (in_child)
            {
                MAPSQL_ASSIGN_OR_RETURN(const std::vector<RowId> stored,
                                        StoredWithKey(child, key.columns, *in_child));
                for (const RowId id : stored)
                {
                    candidates.insert(id.Value());
                }
            }
            for (const auto &[id, row] : children->replaced)
            {
                candidates.insert(id);
            }
            for (const std::uint64_t id : candidates)
            {
                if (children->deleted.contains(id))
                {
                    continue;
                }
                MAPSQL_ASSIGN_OR_RETURN(const Row *current, Current(*children, id));
                const Row row = *current;
                const std::optional<std::string> reference = KeyOf(row, key.columns);
                if (!reference || *reference != lost_key)
                {
                    continue;
                }
                const ReferentialAction action = gone.deleted ? key.on_delete : key.on_update;
                switch (action)
                {
                case ReferentialAction::kNoAction:
                case ReferentialAction::kRestrict:
                    return Violation("the FOREIGN KEY " + key.name + " of " + child.Name() +
                                     " still refers to the row of " + parent.Name() + " with " +
                                     Describe(parent, key.referenced_columns, gone.old_row));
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
                        children->written.reset();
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
                    children->written.reset();
                    break;
                }
                }
                children->changed_rows = true;
                changed = true;
            }
        }
        return changed;
    }

    Status CheckTable(TableChanges &changes)
    {
        Table &table = *changes.table;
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
                // A new key may not repeat among the new rows, nor be held by a stored row the
                // statement leaves alone (the constraint's index finds those). A replaced row
                // whose key columns the UPDATE doesn't assign keeps the key it had, which no
                // other stored row holds, so only the new rows need comparing with it.
                const bool kept = changes.KeepsColumns(constraint.columns);
                const std::size_t replaced_rows = new_rows.size() - changes.inserted.size();
                std::unordered_set<std::string> seen;
                for (std::size_t r = 0; r < new_rows.size(); ++r)
                {
                    const Row *row = new_rows[r];
                    const std::optional<std::string> key = KeyOf(*row, constraint.columns);
                    if (!key)
                    {
                        continue;
                    }
                    bool shared = !seen.insert(*key).second;
                    if (!shared && !(kept && r < replaced_rows))
                    {
                        MAPSQL_ASSIGN_OR_RETURN(
                            const std::vector<RowId> holders,
                            StoredWithKey(table, constraint.columns,
                                          *KeyValues(*row, constraint.columns)));
                        shared = std::any_of(holders.begin(), holders.end(), [&](RowId holder)
                                             { return changes.Untouched(holder.Value()); });
                    }
                    if (shared)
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
                // The parent row must be one the statement adds or changes, or a stored one it
                // leaves alone (the referenced key's index finds those).
                MAPSQL_ASSIGN_OR_RETURN(TableChanges * parents, For(*parent));
                std::unordered_set<std::string> new_keys;
                for (const Row *row : parents->NewRows())
                {
                    if (std::optional<std::string> key = KeyOf(*row, constraint.referenced_columns))
                    {
                        new_keys.insert(*key);
                    }
                }
                for (const Row *row : new_rows)
                {
                    const std::optional<std::string> key = KeyOf(*row, constraint.columns);
                    if (!key || new_keys.contains(*key))
                    {
                        continue;
                    }
                    MAPSQL_ASSIGN_OR_RETURN(const std::optional<std::vector<Value>> in_parent,
                                            Converted(*KeyValues(*row, constraint.columns), *parent,
                                                      constraint.referenced_columns));
                    bool found = false;
                    if (in_parent)
                    {
                        MAPSQL_ASSIGN_OR_RETURN(
                            const std::vector<RowId> holders,
                            StoredWithKey(*parent, constraint.referenced_columns, *in_parent));
                        found = std::any_of(holders.begin(), holders.end(), [&](RowId holder)
                                            { return parents->Untouched(holder.Value()); });
                    }
                    if (!found)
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
                            std::span<const std::vector<Value>> rows,
                            std::span<const std::uint32_t> written)
{
    // An UPDATE that assigns no column of a PRIMARY KEY or UNIQUE constraint keeps each row's
    // key, which no other row holds; with no other constraints, that is all there is to know.
    const auto keeps_every_key = [&]
    {
        return kind == PlanKind::kUpdate && !written.empty() &&
               std::all_of(table.Constraints().begin(), table.Constraints().end(),
                           [&](const ConstraintSchema &constraint)
                           {
                               return (constraint.kind == ConstraintKind::kPrimaryKey ||
                                       constraint.kind == ConstraintKind::kUnique) &&
                                      std::ranges::find_first_of(constraint.columns, written) ==
                                          constraint.columns.end();
                           });
    };
    // Without constraints of its own (or keys the statement keeps) or tables that refer to it, a
    // table only needs its rows checked; nothing else has to be read.
    if ((table.Constraints().empty() || keeps_every_key()) &&
        database_.ReferencingTables(table).empty())
    {
        for (const std::vector<Value> &row : rows)
        {
            MAPSQL_RETURN_IF_ERROR(table.CheckRow(row));
        }
        if (kind == PlanKind::kDelete)
        {
            return table.DeleteMany(ids);
        }
        for (std::size_t i = 0; i < std::max(ids.size(), rows.size()); ++i)
        {
            switch (kind)
            {
            case PlanKind::kInsert:
                MAPSQL_RETURN_IF_ERROR(table.Insert(rows[i]).GetStatus());
                break;
            case PlanKind::kUpdate:
                MAPSQL_RETURN_IF_ERROR((written.empty() ? table.Update(ids[i], rows[i])
                                                        : table.Update(ids[i], rows[i], written))
                                           .GetStatus());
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
        if (!written.empty())
        {
            target->written.emplace(written.begin(), written.end());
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
