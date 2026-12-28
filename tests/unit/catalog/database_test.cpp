#include "catalog/database.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <random>

namespace mapsql
{
namespace
{

class DatabaseTest : public testing::Test
{
protected:
    void SetUp() override
    {
        database_ = Database::Create(std::make_unique<MemoryFile>(bytes_)).Value();
    }

    void Reopen()
    {
        ASSERT_TRUE(database_->Flush().IsOk());
        database_.reset();
        Result<std::unique_ptr<Database>> database =
            Database::Open(std::make_unique<MemoryFile>(bytes_));
        ASSERT_TRUE(database.IsOk()) << database.GetStatus();
        database_ = std::move(database).Value();
    }

    static TableSchema Orders()
    {
        return {"orders",
                {{"id", LogicalType::BigInt(), true, std::nullopt},
                 {"status", LogicalType::Varchar(8), false, "'new'"},
                 {"amount", LogicalType::Decimal(6, 2), false, std::nullopt}}};
    }

    static std::vector<Value> Order(std::int64_t id, std::string status, std::int64_t cents)
    {
        return {Value::BigInt(id), Value::Text(std::move(status), LogicalType::Varchar(8)),
                Value::Decimal(cents, LogicalType::Decimal(6, 2))};
    }

    Table &MustCreate(TableSchema schema, Layout layout)
    {
        Result<Table *> table = database_->CreateTable(std::move(schema), std::move(layout));
        EXPECT_TRUE(table.IsOk()) << table.GetStatus();
        return **table;
    }

    std::vector<std::vector<Value>> Rows(Table &table)
    {
        std::vector<std::vector<Value>> rows;
        EXPECT_TRUE(table
                        .Scan(
                            [&](RowId, std::span<const Value> row)
                            {
                                rows.emplace_back(row.begin(), row.end());
                                return Status::Ok();
                            })
                        .IsOk());
        return rows;
    }

    std::shared_ptr<MemoryFile::Bytes> bytes_ = std::make_shared<MemoryFile::Bytes>();
    std::unique_ptr<Database> database_;
};

TEST_F(DatabaseTest, TablesAndRowsSurviveReopening)
{
    Table &orders = MustCreate(Orders(), BuiltInLayout("column", 3).Value());
    ASSERT_TRUE(orders.Insert(Order(1, "new", 999)).IsOk());
    ASSERT_TRUE(orders.Insert(Order(2, "shipped", -5)).IsOk());
    MustCreate({"notes", {{"text", LogicalType::Text(), false, std::nullopt}}}, RowLayout(1));
    Reopen();
    ASSERT_EQ(database_->Tables().size(), 2u);
    Table *reopened = database_->FindTable("orders");
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(reopened->Columns(), Orders().columns);
    EXPECT_EQ(reopened->GetLayout(), BuiltInLayout("column", 3).Value());
    EXPECT_EQ(Rows(*reopened),
              (std::vector<std::vector<Value>>{Order(1, "new", 999), Order(2, "shipped", -5)}));
    EXPECT_NE(database_->FindTable("notes"), nullptr);
    EXPECT_EQ(database_->FindTable("mapsql_tables"),
              nullptr); // the catalog's own tables are hidden
}

TEST_F(DatabaseTest, ConstraintsSurviveReopening)
{
    TableSchema parent{"parent", {{"id", LogicalType::BigInt(), false, std::nullopt}}};
    parent.constraints.push_back({ConstraintKind::kPrimaryKey, "parent_pkey", {0}});
    MustCreate(parent, RowLayout(1));
    TableSchema child{"child",
                      {{"id", LogicalType::BigInt(), false, std::nullopt},
                       {"parent", LogicalType::BigInt(), false, std::nullopt}}};
    child.constraints.push_back({ConstraintKind::kUnique, "child_id_key", {0}});
    child.constraints.push_back({ConstraintKind::kCheck, "child_check", {}, "id > 0"});
    ConstraintSchema reference{ConstraintKind::kForeignKey, "child_parent_fkey", {1}};
    reference.references = "parent";
    reference.referenced_columns = {0};
    reference.on_delete = ReferentialAction::kCascade;
    reference.on_update = ReferentialAction::kSetNull;
    child.constraints.push_back(reference);
    MustCreate(child, RowLayout(2));
    Reopen();
    ASSERT_NE(database_->FindTable("child"), nullptr);
    EXPECT_EQ(database_->FindTable("child")->Constraints(), child.constraints);
    // The primary key made its column NOT NULL.
    EXPECT_TRUE(database_->FindTable("parent")->Columns()[0].not_null);
    EXPECT_EQ(database_->ReferencingTables(*database_->FindTable("parent")),
              (std::vector<Table *>{database_->FindTable("child")}));
    EXPECT_EQ(database_->DropTable("parent").Code(), ErrorCode::kConstraintViolation);
    ASSERT_TRUE(database_->DropTable("child").IsOk());
    Reopen();
    EXPECT_TRUE(database_->DropTable("parent").IsOk());
}

TEST_F(DatabaseTest, RoutinesSurviveReopening)
{
    const RoutineSchema function{
        "tax",
        true,
        {{"amount", LogicalType::Decimal(10, 2)}, {"rate", LogicalType::Double()}},
        LogicalType::Decimal(10, 2),
        "RETURN amount * rate;"};
    const RoutineSchema procedure{"cleanup", false, {}, {}, "DELETE FROM t;"};
    ASSERT_TRUE(database_->CreateRoutine(function).IsOk());
    ASSERT_TRUE(database_->CreateRoutine(procedure).IsOk());
    EXPECT_EQ(database_->CreateRoutine(function).Code(), ErrorCode::kAlreadyExists);
    Reopen();
    ASSERT_NE(database_->FindRoutine("tax"), nullptr);
    EXPECT_EQ(*database_->FindRoutine("tax"), function);
    EXPECT_EQ(*database_->FindRoutine("cleanup"), procedure);
    ASSERT_TRUE(database_->DropRoutine("tax").IsOk());
    Reopen();
    EXPECT_EQ(database_->FindRoutine("tax"), nullptr);
    EXPECT_EQ(database_->Routines().size(), 1u);
}

TEST_F(DatabaseTest, UsersSurviveReopening)
{
    const UserSchema ada{"ada", MakeScramCredentials("secret", 1000).Value()};
    const UserSchema bob{"bob"};
    ASSERT_TRUE(database_->CreateUser(ada).IsOk());
    ASSERT_TRUE(database_->CreateUser(bob).IsOk());
    EXPECT_EQ(database_->CreateUser(bob).Message(), "the user bob already exists");
    Reopen();
    ASSERT_NE(database_->FindUser("ada"), nullptr);
    EXPECT_EQ(*database_->FindUser("ada"), ada);
    EXPECT_EQ(*database_->FindUser("bob"), bob);
    const UserSchema changed{"bob", MakeScramCredentials("new", 1000).Value()};
    ASSERT_TRUE(database_->ReplaceUser(changed).IsOk());
    ASSERT_TRUE(database_->DropUser("ada").IsOk());
    Reopen();
    EXPECT_EQ(database_->FindUser("ada"), nullptr);
    EXPECT_EQ(*database_->FindUser("bob"), changed);
}

TEST_F(DatabaseTest, AUsersSuperuserFlagSurvivesReopening)
{
    ASSERT_TRUE(database_->CreateUser({"root", std::nullopt, true}).IsOk());
    ASSERT_TRUE(database_->CreateUser({"ada"}).IsOk());
    Reopen();
    EXPECT_TRUE(database_->FindUser("root")->superuser);
    EXPECT_FALSE(database_->FindUser("ada")->superuser);
}

// A file from Part 7 (tests/data/README.md) has users without the superuser flag: opening it
// adds the flag, with nobody a superuser, and keeps everything else.
TEST(DatabaseUpgradeTest, APartSevenFileGetsTheSuperuserFlag)
{
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "mapsql_upgrade_test.db";
    std::filesystem::copy_file(std::filesystem::path(MAPSQL_SOURCE_DIR) /
                                   "tests/data/part7_users.db",
                               path, std::filesystem::copy_options::overwrite_existing);
    {
        std::unique_ptr<Database> database = Database::OpenPath(path.string()).Value();
        ASSERT_NE(database->FindUser("ada"), nullptr);
        EXPECT_FALSE(database->FindUser("ada")->superuser);
        ASSERT_TRUE(database->FindUser("ada")->credentials.has_value());
        EXPECT_EQ(database->FindUser("ada")->credentials->iterations, 1000u);
        EXPECT_FALSE(database->FindUser("bob")->credentials.has_value());
        EXPECT_EQ(database->FindTable("kept")->RowCount(), 2u);
        // The file had no index catalog; opening it made one (it has no keys to index).
        EXPECT_TRUE(database->FindTable("kept")->Indexes().empty());
        ASSERT_TRUE(
            database->ReplaceUser({"ada", database->FindUser("ada")->credentials, true}).IsOk());
        ASSERT_TRUE(database->Flush().IsOk());
    }
    std::unique_ptr<Database> reopened = Database::OpenPath(path.string()).Value();
    EXPECT_TRUE(reopened->FindUser("ada")->superuser);
    EXPECT_EQ(reopened->Users().size(), 2u);
    reopened.reset();
    std::filesystem::remove(path);
}

// ----- Indexes ------------------------------------------------------------------------------

// The rows an index finds for a key in its first column.
std::vector<std::uint64_t> Found(Table &table, std::string_view index, const Value &key)
{
    std::vector<std::uint64_t> ids;
    TableIndex *found = table.FindIndex(index);
    EXPECT_NE(found, nullptr) << index;
    const std::vector<Value> keys = {key};
    std::vector<RowId> rows;
    if (BTreeIndex *tree = dyn_cast<BTreeIndex>(found))
    {
        rows = tree->Find(keys).Value();
    }
    else if (HashTableIndex *hash = dyn_cast<HashTableIndex>(found))
    {
        rows = hash->Find(keys).Value();
    }
    for (const RowId id : rows)
    {
        ids.push_back(id.Value());
    }
    return ids;
}

TEST_F(DatabaseTest, IndexesSurviveReopeningAndFollowEveryChange)
{
    Table *orders = &MustCreate(Orders(), RowLayout(3));
    ASSERT_TRUE(
        database_->CreateIndex("orders", {"by_status", IndexKind::kBTree, false, {1}}).IsOk());
    ASSERT_TRUE(database_->CreateIndex("orders", {"by_id", IndexKind::kHash, false, {0}}).IsOk());
    const RowId first = orders->Insert(Order(1, "new", 100)).Value();
    ASSERT_TRUE(orders->Insert(Order(2, "paid", 200)).IsOk());
    const RowId third = orders->Insert(Order(3, "new", 300)).Value();
    EXPECT_EQ(Found(*orders, "by_status", Value::Text("new", LogicalType::Varchar(8))),
              (std::vector<std::uint64_t>{first.Value(), third.Value()}));
    Reopen();
    orders = database_->FindTable("orders");
    ASSERT_EQ(orders->Indexes().size(), 2u);
    const RowId moved = orders->Update(first, Order(1, "paid", 100)).Value();
    ASSERT_TRUE(orders->Delete(third).IsOk());
    EXPECT_TRUE(Found(*orders, "by_status", Value::Text("new", LogicalType::Varchar(8))).empty());
    EXPECT_EQ(Found(*orders, "by_id", Value::BigInt(1)),
              (std::vector<std::uint64_t>{moved.Value()}));
    ASSERT_TRUE(database_->DropIndex("by_status").IsOk());
    Reopen();
    EXPECT_EQ(database_->FindIndex("by_status").second, nullptr);
    EXPECT_NE(database_->FindIndex("by_id").second, nullptr);
}

TEST_F(DatabaseTest, KeysGetTheirIndexesAndDroppingATableDropsThem)
{
    TableSchema schema = Orders();
    schema.constraints = {{ConstraintKind::kPrimaryKey, "orders_pkey", {0}}};
    Table &orders = MustCreate(schema, RowLayout(3));
    for (int i = 0; i < 2000; ++i)
    {
        ASSERT_TRUE(orders.Insert(Order(i, "x", i)).IsOk());
    }
    ASSERT_NE(database_->FindIndex("orders_pkey").second, nullptr);
    EXPECT_EQ(database_->FindIndex("orders_pkey").second->Schema().constraint, "orders_pkey");
    ASSERT_TRUE(
        database_->CreateIndex("orders", {"by_amount", IndexKind::kZoneMap, false, {2}}).IsOk());
    const std::uint32_t free_before = database_->GetPager().FreePageCount();
    ASSERT_TRUE(database_->DropTable("orders").IsOk());
    EXPECT_EQ(database_->FindIndex("orders_pkey").second, nullptr);
    EXPECT_EQ(database_->FindIndex("by_amount").second, nullptr);
    // The table's pages and its indexes' are free again (less a few the catalog's own deletes
    // take for their bitmaps).
    EXPECT_GT(database_->GetPager().FreePageCount(), free_before + 20);
}

// SHOW LAYOUT lists the indexes, and SET LAYOUT with that JSON gives the same table back; a map
// without "indexes" leaves them alone, and one with an empty list drops them.
TEST_F(DatabaseTest, LayoutMapsCarryIndexes)
{
    const std::vector<std::string> names = {"id", "status", "amount"};
    const Layout with = ParseLayout(R"({"layout": "column", "indexes": [{"columns": ["status"]},
        {"name": "big", "columns": ["amount", "id"], "descending": ["id"]}]})",
                                    names)
                            .Value();
    MustCreate(Orders(), with);
    ASSERT_NE(database_->FindIndex("orders_status_idx").second, nullptr);
    const std::string shown = database_->LayoutJson("orders", false).Value();
    EXPECT_EQ(shown,
              R"({"layout":"column","row_group_size":2048,"indexes":[{"name":"orders_status_idx",)"
              R"("columns":["status"],"using":"btree","unique":false,"descending":[]},)"
              R"({"name":"big","columns":["amount","id"],"using":"btree","unique":false,)"
              R"("descending":["id"]}]})");
    ASSERT_TRUE(database_->ChangeLayout("orders", ParseLayout(shown, names).Value()).IsOk());
    EXPECT_EQ(database_->LayoutJson("orders", false).Value(), shown);
    ASSERT_TRUE(
        database_->ChangeLayout("orders", ParseLayout(R"({"layout": "row"})", names).Value())
            .IsOk());
    EXPECT_NE(database_->FindIndex("big").second, nullptr);
    ASSERT_TRUE(database_
                    ->ChangeLayout(
                        "orders", ParseLayout(R"({"layout": "row", "indexes": []})", names).Value())
                    .IsOk());
    EXPECT_EQ(database_->FindIndex("big").second, nullptr);
    EXPECT_EQ(database_->LayoutJson("orders", false).Value(),
              R"({"layout":"row","row_group_size":2048})");
}

// A rewrite whose new rows break a UNIQUE index (two doubles that become one integer) changes
// nothing: the indexes are built before anything is replaced.
TEST_F(DatabaseTest, ARewriteThatBreaksAUniqueIndexLeavesTheTableAsItWas)
{
    MustCreate({"m", {{"x", LogicalType::Double(), false, std::nullopt}}}, RowLayout(1));
    Table &table = *database_->FindTable("m");
    ASSERT_TRUE(table.Insert(std::vector<Value>{Value::Double(1.2)}).IsOk());
    ASSERT_TRUE(table.Insert(std::vector<Value>{Value::Double(1.4)}).IsOk());
    ASSERT_TRUE(database_->CreateIndex("m", {"m_x", IndexKind::kBTree, true, {0}}).IsOk());
    const auto round = [](const Value &value, const LogicalType &) -> Result<Value>
    { return Value::Integer(static_cast<std::int32_t>(value.GetDouble())); };
    const Status status = database_->RewriteTable(
        "m", {{"x", LogicalType::Integer(), false, std::nullopt}}, {}, {ColumnSource{0}}, round);
    EXPECT_EQ(status.Message(), "the UNIQUE index m_x can't be made: two rows of m have (x) = (1)");
    EXPECT_EQ(table.Columns()[0].type, LogicalType::Double());
    EXPECT_EQ(Rows(table).size(), 2u);
    EXPECT_NE(database_->FindIndex("m_x").second, nullptr);
}

TEST_F(DatabaseTest, RowsAreCheckedAgainstTheColumns)
{
    Table &orders = MustCreate(Orders(), RowLayout(3));
    EXPECT_EQ(orders.Insert(std::vector<Value>{Value::BigInt(1)}).GetStatus().Message(),
              "the table orders has 3 columns, but the row has 1 values");
    std::vector<Value> row = Order(1, "new", 1);
    row[0] = Value::Null(LogicalType::BigInt());
    EXPECT_EQ(orders.Insert(row).GetStatus().Code(), ErrorCode::kConstraintViolation);
    EXPECT_EQ(orders.Insert(row).GetStatus().Message(), "the column orders.id can't be NULL");
    row = Order(1, "new", 1);
    row[0] = Value::Integer(1);
    EXPECT_EQ(orders.Insert(row).GetStatus().Message(),
              "the column orders.id is BIGINT, but the value is INTEGER");
    EXPECT_EQ(orders.Insert(Order(1, "cancelled", 1)).GetStatus().Message(),
              "the column orders.status is VARCHAR(8), but the value has 9 characters");
    EXPECT_TRUE(orders.Insert(Order(1, "\xC3\xA9t\xC3\xA9", 1)).IsOk()); // characters, not bytes
    EXPECT_EQ(orders.Insert(Order(1, "\xFF", 1)).GetStatus().Message(),
              "the column orders.status: text must be valid UTF-8");
    // After eight bytes of ASCII too, which are checked a word at a time.
    EXPECT_TRUE(orders.Insert(Order(1, "abcdefg\xC3\xA9", 1)).IsOk()); // 8 characters
    EXPECT_EQ(orders.Insert(Order(1, "abcdefgh\xC3\xA9", 1)).GetStatus().Message(),
              "the column orders.status is VARCHAR(8), but the value has 9 characters");
    EXPECT_EQ(orders.Insert(Order(1, "abcdefgh\xFF", 1)).GetStatus().Message(),
              "the column orders.status: text must be valid UTF-8");
    EXPECT_EQ(orders.Insert(Order(1, "new", 1'000'000)).GetStatus().Message(),
              "the column orders.amount is DECIMAL(6, 2), too small for 10000.00");
    EXPECT_TRUE(orders.Insert(Order(1, "new", -999'999)).IsOk());
    row = Order(1, "new", 1);
    row[2] = Value::Decimal(1, LogicalType::Decimal(6, 3));
    EXPECT_EQ(orders.Insert(row).GetStatus().Code(), ErrorCode::kTypeError); // a different scale
}

TEST_F(DatabaseTest, NamesAreChecked)
{
    MustCreate(Orders(), RowLayout(3));
    EXPECT_EQ(database_->CreateTable(Orders(), RowLayout(3)).GetStatus().Message(),
              "the table orders already exists");
    TableSchema system = Orders();
    system.name = "mapsql_tables";
    EXPECT_EQ(database_->CreateTable(system, RowLayout(3)).GetStatus().Code(),
              ErrorCode::kInvalidArgument);
    TableSchema twice = {
        "twice", {{"a", LogicalType::Integer(), false, {}}, {"a", LogicalType::Text(), false, {}}}};
    EXPECT_EQ(database_->CreateTable(twice, RowLayout(2)).GetStatus().Message(),
              "the column a appears twice in table twice");
    TableSchema wide = {"wide", {}};
    for (int i = 0; i <= 1000; ++i)
    {
        wide.columns.push_back({"c" + std::to_string(i), LogicalType::Boolean(), false, {}});
    }
    EXPECT_EQ(database_->CreateTable(wide, RowLayout(1001)).GetStatus().Message(),
              "a table has from 1 to 1000 columns");
    EXPECT_EQ(
        database_->CreateTable({"t", {{"a", LogicalType::Integer(), false, {}}}}, RowLayout(2))
            .GetStatus()
            .Message(),
        "the layout doesn't match the table's columns");
}

TEST_F(DatabaseTest, DroppingATableFreesItsPages)
{
    Table &orders = MustCreate(Orders(), BuiltInLayout("pax", 3).Value());
    for (int i = 0; i < 500; ++i)
    {
        ASSERT_TRUE(orders.Insert(Order(i, "x", i)).IsOk());
    }
    const std::uint32_t free_before = database_->GetPager().FreePageCount();
    ASSERT_TRUE(database_->DropTable("orders").IsOk());
    EXPECT_GT(database_->GetPager().FreePageCount(), free_before + 3);
    EXPECT_EQ(database_->DropTable("orders").Message(), "there is no table orders");
    Reopen();
    EXPECT_TRUE(database_->Tables().empty());
    MustCreate(Orders(), RowLayout(3)); // the name is free again
}

TEST_F(DatabaseTest, ChangingTheLayoutKeepsTheRows)
{
    Table &orders = MustCreate(Orders(), RowLayout(3));
    for (int i = 0; i < 300; ++i)
    {
        ASSERT_TRUE(orders.Insert(Order(i, i % 2 == 0 ? "even" : "odd", i)).IsOk());
    }
    ASSERT_TRUE(orders.Delete(RowId(7)).IsOk());
    const std::vector<std::vector<Value>> before = Rows(orders);
    Layout layout =
        ParseLayout(
            R"({"layout": "hybrid", "row_group_size": 64, "groups": [{"columns": ["id"]}, {"columns": ["status", "amount"], "format": "column"}], "encodings": {"status": "dict"}})",
            orders.ColumnNames())
            .Value();
    ASSERT_TRUE(database_->ChangeLayout("orders", layout).IsOk());
    EXPECT_EQ(Rows(orders), before);
    EXPECT_EQ(orders.GetLayout(), layout);
    Reopen();
    Table *reopened = database_->FindTable("orders");
    EXPECT_EQ(reopened->GetLayout(), layout);
    EXPECT_EQ(Rows(*reopened), before);
    EXPECT_EQ(reopened->RowCount(), 299u);
}

TEST_F(DatabaseTest, LayoutJsonRoundTrips)
{
    const Layout layout = BuiltInLayout("column", 3).Value();
    MustCreate(Orders(), layout);
    const std::string json = database_->LayoutJson("orders").Value();
    EXPECT_EQ(json, "{\n  \"layout\": \"column\",\n  \"row_group_size\": 2048\n}");
    EXPECT_EQ(ParseLayout(json, database_->FindTable("orders")->ColumnNames()).Value(), layout);
    EXPECT_EQ(database_->LayoutJson("missing").GetStatus().Code(), ErrorCode::kNotFound);
}

// An update that changes no column of a B+tree or hash index changes the row where it is, and the
// row keeps its ID; one that changes such a column moves the row, which gets a new ID.
TEST_F(DatabaseTest, UpdatingARowKeepsItsIdUnlessAnIndexedColumnChanges)
{
    Table &orders = MustCreate(Orders(), RowLayout(3));
    ASSERT_TRUE(
        database_->CreateIndex("orders", {"by_cents", IndexKind::kBTree, false, {2}}).IsOk());
    const RowId first = orders.Insert(Order(1, "new", 100)).Value();
    EXPECT_EQ(orders.Update(first, Order(1, "paid", 100)).Value(), first);
    EXPECT_EQ(orders.Get(first).Value(), Order(1, "paid", 100));
    EXPECT_EQ(orders.Update(first, Order(1, "paid", 100)).Value(), first); // nothing changes

    const RowId moved = orders.Update(first, Order(1, "paid", 250)).Value();
    EXPECT_NE(moved, first);
    EXPECT_EQ(orders.Get(moved).Value(), Order(1, "paid", 250));
    EXPECT_EQ(orders.Get(first).GetStatus().Code(), ErrorCode::kNotFound);
    EXPECT_EQ(orders.Update(first, Order(1, "x", 1)).GetStatus().Code(), ErrorCode::kNotFound);
    EXPECT_EQ(orders.RowCount(), 1u);
}

TEST_F(DatabaseTest, ALayoutMustFitThePageSize)
{
    database_.reset();
    database_ = Database::Create(std::make_unique<MemoryFile>(), {.page_size = 512}).Value();
    TableSchema wide = {"wide", {}};
    for (int i = 0; i < 61; ++i)
    {
        wide.columns.push_back({"c" + std::to_string(i), LogicalType::Integer(), false, {}});
    }
    EXPECT_EQ(database_->CreateTable(wide, BuiltInLayout("column", 61).Value()).GetStatus().Code(),
              ErrorCode::kInvalidArgument);
    EXPECT_TRUE(database_->CreateTable(wide, RowLayout(61)).IsOk());
}

TEST(DatabaseFileTest, OpeningAFileTwiceInAProcessGivesTwoConnectionsToIt)
{
    // A relative path to a file that doesn't exist yet: the first open makes it.
    const std::filesystem::path previous = std::filesystem::current_path();
    std::filesystem::current_path(std::filesystem::temp_directory_path());
    const std::string path = "mapsql_twice_test_" + std::to_string(std::random_device{}());
    {
        std::unique_ptr<Database> first = Database::OpenPath(path).Value();
        Result<std::unique_ptr<Database>> second = Database::OpenPath(path);
        ASSERT_TRUE(second.IsOk()) << second.GetStatus();
        ASSERT_TRUE(first
                        ->CreateTable({"t", {{"a", LogicalType::BigInt(), false, std::nullopt}}},
                                      RowLayout(1))
                        .IsOk());
        ASSERT_TRUE(first->Commit().IsOk());
        ASSERT_TRUE((*second)->Begin().IsOk());
        EXPECT_NE((*second)->FindTable("t"), nullptr); // the other connection's commit
        ASSERT_TRUE((*second)->Commit().IsOk());
    }
    // Closed, and opened again, by its absolute path this time.
    EXPECT_NE(Database::OpenPath(std::filesystem::absolute(path).string()).Value()->FindTable("t"),
              nullptr);
    std::filesystem::remove(path);
    std::filesystem::current_path(previous);
}

TEST(DatabaseFileTest, ThePasswordIterationsStayWithTheFile)
{
    const std::string path = (std::filesystem::temp_directory_path() /
                              ("mapsql_iterations_test_" + std::to_string(std::random_device{}())))
                                 .string();
    DatabaseOptions created;
    created.password_iterations = 1000;
    ASSERT_TRUE(Database::OpenPath(path, created).IsOk());
    // Opened without a count, or with the same one: the file's count.
    EXPECT_EQ(Database::OpenPath(path).Value()->PasswordIterations(), 1000u);
    EXPECT_EQ(Database::OpenPath(path, created).Value()->PasswordIterations(), 1000u);
    // A different one is refused rather than quietly mixing counts.
    DatabaseOptions other;
    other.password_iterations = 5000;
    EXPECT_EQ(Database::OpenPath(path, other).GetStatus().Message(),
              "the database hashes passwords with 1000 rounds, not 5000; change that with "
              "mapsqld FILE --password-iterations N");
    {
        std::unique_ptr<Database> database = Database::OpenPath(path).Value();
        EXPECT_EQ(database->SetPasswordIterations(0).Message(),
                  "password iterations must be from 1 to 10000000, not 0");
        ASSERT_TRUE(database->SetPasswordIterations(5000).IsOk());
        ASSERT_TRUE(database->Flush().IsOk());
    }
    EXPECT_EQ(Database::OpenPath(path, other).Value()->PasswordIterations(), 5000u);
    std::filesystem::remove(path);
}

TEST(DatabaseFileTest, OpenPathCreatesTheFileAndOpensItLater)
{
    const std::string path = (std::filesystem::temp_directory_path() /
                              ("mapsql_database_test_" + std::to_string(std::random_device{}())))
                                 .string();
    {
        Result<std::unique_ptr<Database>> database = Database::OpenPath(path);
        ASSERT_TRUE(database.IsOk()) << database.GetStatus();
        ASSERT_TRUE(
            (*database)
                ->CreateTable({"t", {{"a", LogicalType::Integer(), false, {}}}}, RowLayout(1))
                .IsOk());
    }
    bool found = false;
    {
        Result<std::unique_ptr<Database>> database = Database::OpenPath(path);
        EXPECT_TRUE(database.IsOk()) << database.GetStatus();
        found = database.IsOk() && (*database)->FindTable("t") != nullptr;
    }
    // Only now: Windows can't delete a file that is still open.
    std::filesystem::remove(path);
    EXPECT_TRUE(found);
}

} // namespace
} // namespace mapsql
