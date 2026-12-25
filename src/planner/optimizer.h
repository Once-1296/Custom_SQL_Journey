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
//
// Subquery plans are optimized too.

#include "planner/logical_plan.h"

namespace mapsql
{

PlanPtr Optimize(PlanPtr plan);

} // namespace mapsql
