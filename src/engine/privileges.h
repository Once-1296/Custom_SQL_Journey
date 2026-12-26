#pragma once

// Privilege checks for statements that read and change rows (docs/reference/statements.md,
// "Users, roles and privileges"). A bound statement's plan says what it reads: every column a
// query refers to needs SELECT on it, every table it scans needs SELECT on at least one column
// (so `count(*)` is checked too), and a view's own query is checked with its owner's
// privileges. INSERT, UPDATE and DELETE also need their privilege on their target. The
// connection's user (Database::User) is the one checked; none, or a superuser, may do anything.

#include "binder/binder.h"
#include "catalog/database.h"
#include "common/status.h"

namespace mapsql
{

// Checks a bound query, INSERT, UPDATE or DELETE before it runs: kPermissionDenied, naming the
// first privilege missing, or Ok.
Status CheckPrivileges(const Database &database, const BoundQuery &bound);
// The same for an expression a script evaluates (its subqueries read tables).
Status CheckPrivileges(const Database &database, const BoundExpr &expr);

// The error for a missing privilege: "ada may not DELETE from orders".
Status PermissionDenied(const std::optional<std::string> &user, std::string_view what);

} // namespace mapsql
