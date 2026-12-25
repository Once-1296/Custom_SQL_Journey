#pragma once

// The rule-based optimizer: rewrites a logical plan into one that computes the same rows with less
// work. In order:
//
// 1. Constant folding: an expression part that reads no columns is evaluated once, when it can
//    be. A part whose evaluation fails stays as it is, so CASE WHEN FALSE THEN 1 / 0 END is
//    still valid, and the error still happens if a row ever reaches it.
// 2. Predicate pushdown: conditions split at AND move as close to the scans as they can: through
//    projections (rewritten in terms of the projection's input), sorts and DISTINCT, below an
//    aggregate when they read only group columns, into the side of a join they read (as far as
//    the join kind allows: an outer join keeps its preserved side's rows), and into scans. A
//    condition on both sides of a cross join turns it into an inner join.
// 3. Projection pushdown: each scan reads only the columns something above it uses, which is
//    where column layouts pay off.
// 4. Index selection: a scan whose filters compare a column with a constant reads through an
//    index of the table that can find those rows (IndexAccess in planner/logical_plan.h). A
//    B+tree takes equalities on its first columns, then a range or IN on the next one; a hash
//    index takes equalities on all of its columns; a zone map takes ranges and equalities on any
//    of its columns. The best is the one that pins the most key columns, a whole unique key
//    first. The column may be widened by a cast that keeps order and equality (a SMALLINT to a
//    BIGINT, a REAL to a DOUBLE, VARCHAR to TEXT, a DECIMAL to a wider one); the constant is
//    converted to the column's type when the scan starts, and a value that doesn't convert
//    exactly matches nothing (an equality) or makes the scan read everything (a bound).
//
// Subquery plans are optimized too.

#include "planner/logical_plan.h"

namespace mapsql
{

struct OptimizeOptions
{
    // Off: scans never use indexes, so results can be compared with and without them.
    bool use_indexes = true;
};

PlanPtr Optimize(PlanPtr plan, const OptimizeOptions &options = {});

} // namespace mapsql
