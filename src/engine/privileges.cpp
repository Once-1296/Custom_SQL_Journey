#include "engine/privileges.h"

#include "common/casting.h"
#include "planner/logical_plan.h"

#include <map>
#include <vector>

namespace mapsql
{
namespace
{

// What a plan reads, and as whom: each read is checked with the privileges of the user it is
// made for (a view's owner inside the view).
class ReadCollector
{
public:
    using As = std::optional<std::string>; // none: no checks (no user, or a superuser)

    ReadCollector(const Database &database, std::optional<std::uint32_t> target_scan)
        : database_(database), target_scan_(target_scan)
    {
    }

    void Plan(const LogicalPlan &plan, const As &as)
    {
        As inner = as;
        switch (plan.Kind())
        {
        case PlanKind::kScan:
        {
            const auto &scan = cast<ScanPlan>(plan);
            tables_[scan.TableIndex()] = {&scan.GetTable(), as};
            if (scan.TableIndex() != target_scan_)
            {
                scanned_.push_back({&scan.GetTable(), as});
            }
            break;
        }
        case PlanKind::kInsert:
        case PlanKind::kUpdate:
        case PlanKind::kDelete:
            Target(plan, as);
            return;
        case PlanKind::kProject:
            if (const std::optional<std::string> &view = cast<ProjectPlan>(plan).View())
            {
                // Reading the view needs SELECT on it; what its query reads, its owner's.
                views_.push_back({*view, as});
                inner = Checked(database_.Owner(OwnedKind::kTable, *view));
            }
            break;
        default:
            break;
        }
        // Expressions() needs a mutable plan, though nothing changes here.
        for (ExprPtr *slot : const_cast<LogicalPlan &>(plan).Expressions())
        {
            Expression(**slot, plan.Kind() == PlanKind::kProject ? inner : as);
        }
        for (const PlanPtr &child : plan.Children())
        {
            Plan(*child, inner);
        }
    }

    void Expression(const BoundExpr &expr, const As &as)
    {
        if (const auto *ref = dyn_cast<BoundColumnRef>(&expr))
        {
            if (ref->Binding().column != kRowIdColumn)
            {
                refs_.push_back({ref->Binding(), as});
            }
            return;
        }
        if (const auto *subquery = dyn_cast<BoundSubquery>(&expr))
        {
            Plan(subquery->Plan(), as);
        }
        for (const ExprPtr &child : expr.Children())
        {
            Expression(*child, as);
        }
    }

    // The first read the users it is made for may not make: a table it may read nothing of,
    // then a column.
    Status Check() const
    {
        for (const auto &[view, as] : views_)
        {
            if (as && !database_.AllowedSomewhere(as, view, Privilege::kSelect))
            {
                return PermissionDenied(as, "SELECT from " + view);
            }
        }
        for (const auto &[table, as] : scanned_)
        {
            if (as && !database_.AllowedSomewhere(as, table->Name(), Privilege::kSelect))
            {
                return PermissionDenied(as, "SELECT from " + table->Name());
            }
        }
        for (const auto &[binding, as] : refs_)
        {
            const auto it = tables_.find(binding.table);
            if (it == tables_.end() || !as)
            {
                continue; // a column of a subquery or view's result: checked where it was read
            }
            const Table &table = *it->second.first;
            const std::string &column = table.Columns()[binding.column].name;
            if (!database_.Allowed(as, table.Name(), Privilege::kSelect, column))
            {
                return PermissionDenied(as, "SELECT the column " + column + " of " + table.Name());
            }
        }
        return Status::Ok();
    }

private:
    // A DML node: its output (RETURNING) reads the target table; the projection under it copies
    // the target's columns, which isn't reading them.
    void Target(const LogicalPlan &plan, const As &as)
    {
        const Table *table = nullptr;
        std::uint32_t index = 0;
        switch (plan.Kind())
        {
        case PlanKind::kInsert:
            table = &cast<InsertPlan>(plan).GetTable();
            index = cast<InsertPlan>(plan).TableIndex();
            break;
        case PlanKind::kUpdate:
            table = &cast<UpdatePlan>(plan).GetTable();
            index = cast<UpdatePlan>(plan).TableIndex();
            break;
        default:
            table = &cast<DeletePlan>(plan).GetTable();
            index = cast<DeletePlan>(plan).TableIndex();
            break;
        }
        tables_[index] = {table, as};
        const LogicalPlan &child = *plan.Children()[0];
        if (const auto *project = dyn_cast<ProjectPlan>(&child))
        {
            for (std::size_t i = 0; i < project->Exprs().size(); ++i)
            {
                const BoundExpr &value = project->Exprs()[i];
                const auto *ref = dyn_cast<BoundColumnRef>(&value);
                const bool copied = ref != nullptr && target_scan_ &&
                                    ref->Binding().table == *target_scan_ && i > 0 &&
                                    ref->Binding().column == i - 1;
                if (!copied)
                {
                    Expression(value, as);
                }
            }
            for (const PlanPtr &grandchild : project->Children())
            {
                Plan(*grandchild, as);
            }
            return;
        }
        Plan(child, as);
    }

    As Checked(const std::optional<std::string> &user) const
    {
        return user && !database_.IsSuperuser(user) ? user : std::nullopt;
    }

    const Database &database_;
    std::optional<std::uint32_t> target_scan_;
    std::map<std::uint32_t, std::pair<const Table *, As>> tables_;
    std::vector<std::pair<ColumnBinding, As>> refs_;
    std::vector<std::pair<const Table *, As>> scanned_;
    std::vector<std::pair<std::string, As>> views_;
};

std::optional<std::string> CheckedUser(const Database &database)
{
    const std::optional<std::string> &user = database.User();
    return user && !database.IsSuperuser(user) ? user : std::nullopt;
}

// The DML node at the top of a plan (under RETURNING's projection), if any.
const LogicalPlan *ChangeOf(const LogicalPlan &plan)
{
    switch (plan.Kind())
    {
    case PlanKind::kInsert:
    case PlanKind::kUpdate:
    case PlanKind::kDelete:
        return &plan;
    case PlanKind::kProject:
        return plan.Children().empty() ? nullptr : ChangeOf(*plan.Children()[0]);
    default:
        return nullptr;
    }
}

Status CheckChange(const Database &database, const LogicalPlan &change, const BoundQuery &bound,
                   const std::optional<std::string> &user)
{
    const auto check = [&](const Table &table, Privilege privilege, std::string_view verb,
                           std::string_view preposition) -> Status
    {
        if (!database.AllowedSomewhere(user, table.Name(), privilege))
        {
            return PermissionDenied(user,
                                    std::string(verb) + std::string(preposition) + table.Name());
        }
        for (const std::uint32_t column : bound.written)
        {
            const std::string &name = table.Columns()[column].name;
            if (!database.Allowed(user, table.Name(), privilege, name))
            {
                return PermissionDenied(user, std::string(verb) + " the column " + name + " of " +
                                                  table.Name());
            }
        }
        return Status::Ok();
    };
    switch (change.Kind())
    {
    case PlanKind::kInsert:
        return check(cast<InsertPlan>(change).GetTable(), Privilege::kInsert, "INSERT", " into ");
    case PlanKind::kUpdate:
        return check(cast<UpdatePlan>(change).GetTable(), Privilege::kUpdate, "UPDATE", " ");
    default:
    {
        const Table &table = cast<DeletePlan>(change).GetTable();
        if (!database.Allowed(user, table.Name(), Privilege::kDelete))
        {
            return PermissionDenied(user, "DELETE from " + table.Name());
        }
        return Status::Ok();
    }
    }
}

} // namespace

Status PermissionDenied(const std::optional<std::string> &user, std::string_view what)
{
    return Status(ErrorCode::kPermissionDenied,
                  user.value_or("this session") + " may not " + std::string(what));
}

Status CheckPrivileges(const Database &database, const BoundQuery &bound)
{
    const std::optional<std::string> user = CheckedUser(database);
    if (!user)
    {
        return Status::Ok();
    }
    if (const LogicalPlan *change = ChangeOf(*bound.plan))
    {
        MAPSQL_RETURN_IF_ERROR(CheckChange(database, *change, bound, user));
    }
    ReadCollector reads(database, bound.target_scan);
    reads.Plan(*bound.plan, user);
    return reads.Check();
}

Status CheckPrivileges(const Database &database, const BoundExpr &expr)
{
    const std::optional<std::string> user = CheckedUser(database);
    if (!user)
    {
        return Status::Ok();
    }
    ReadCollector reads(database, std::nullopt);
    reads.Expression(expr, user);
    return reads.Check();
}

} // namespace mapsql
