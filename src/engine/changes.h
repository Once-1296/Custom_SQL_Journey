#pragma once

// Applying an INSERT, UPDATE or DELETE with its constraints: PRIMARY KEY, UNIQUE, CHECK and
// FOREIGN KEY (NOT NULL and the types are checked too). The executor collects the statement's
// rows and hands them over here.
//
// Everything is decided before anything is written, on the state the statement would leave:
// 1. the statement's own changes;
// 2. what foreign keys do to the rows that refer to deleted or re-keyed rows (CASCADE deletes or
//    re-keys them, SET NULL and SET DEFAULT change them, NO ACTION and RESTRICT refuse), repeated
//    until nothing more changes;
// 3. every changed table's constraints, checked on its final rows: CHECK conditions on the new
//    rows (NULL passes), keys that must be unique (NULLs never collide), and the references of
//    new and changed rows;
// 4. then the changes are written.
// So a statement that breaks a constraint changes nothing, and a statement may pass through
// states that break one (say, swapping two keys) as long as it ends in one that doesn't.
//
// Only the rows a statement changes are read; the rest are found through indexes: a key through
// its constraint's index, a reference through the referenced key's index, and the rows that
// refer to a key through an index on the foreign key's columns when the table has one. Without
// that last index, a deleted or re-keyed parent row still means reading the referencing table.

#include "catalog/database.h"
#include "common/status.h"
#include "planner/logical_plan.h"

#include <span>
#include <vector>

namespace mapsql
{

class ChangeApplier
{
public:
    explicit ChangeApplier(Database &database) noexcept : database_(database) {}

    // `kind` is the plan kind (kInsert, kUpdate or kDelete); `ids` are the rows an UPDATE
    // replaces or a DELETE removes, and `rows` the new rows of an INSERT or UPDATE. For an
    // UPDATE, `written` may list the columns it assigns: every other column of `rows` holds the
    // stored value, and constraints and indexes on those columns alone need no work. Empty
    // means any column may have changed.
    Status Apply(PlanKind kind, Table &table, std::span<const RowId> ids,
                 std::span<const std::vector<Value>> rows,
                 std::span<const std::uint32_t> written = {});

private:
    Database &database_;
};

} // namespace mapsql
