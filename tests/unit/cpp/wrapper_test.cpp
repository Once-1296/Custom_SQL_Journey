#include "mapsql.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace
{

using mapsql::cpp::Database;
using mapsql::cpp::Error;
using mapsql::cpp::Statement;
using mapsql::cpp::Typed;

Database Shop()
{
    Database db = Database::Open(":memory:");
    db.Exec("CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT, price DECIMAL(8, 2))");
    return db;
}

TEST(CppWrapperTest, BindsRunsAndReadsRows)
{
    Database db = Shop();
    Statement insert = db.Prepare("INSERT INTO items VALUES (?, ?, ?)");
    insert.BindAll(1, "lamp", Typed{MAPSQL_TYPE_DECIMAL, "19.90"}).Run();
    insert.BindAll(2, std::string("desk"), std::optional<Typed>{}).Run();
    EXPECT_EQ(db.Changes(), 1);

    Statement rows = db.Prepare("SELECT id, name, price FROM items ORDER BY id");
    std::vector<std::string> seen;
    while (rows.Step())
    {
        seen.push_back(std::to_string(rows.Int64(0)) + " " + rows.Text(1).value_or("NULL") + " " +
                       rows.Text(2).value_or("NULL"));
    }
    EXPECT_EQ(seen, (std::vector<std::string>{"1 lamp 19.90", "2 desk NULL"}));
    EXPECT_EQ(rows.ColumnName(2), "price");
    EXPECT_EQ(rows.ColumnDeclType(2), "DECIMAL(8, 2)");
}

TEST(CppWrapperTest, ABatchRunsAsOneStatement)
{
    Database db = Shop();
    Statement insert = db.Prepare("INSERT INTO items VALUES (?, ?, ?)");
    for (int id = 1; id <= 100; ++id)
    {
        insert.BindAll(id, "item", Typed{MAPSQL_TYPE_DECIMAL, "1.50"}).AddBatch();
    }
    EXPECT_EQ(insert.RunBatch(), 100);
    insert.BindAll(101, "new", nullptr).AddBatch().BindAll(1, "again", nullptr).AddBatch();
    EXPECT_THROW(insert.RunBatch(), Error);
    Statement count = db.Prepare("SELECT count(*), sum(price) FROM items");
    ASSERT_TRUE(count.Step());
    EXPECT_EQ(count.Int64(0), 100);
    EXPECT_EQ(count.Text(1), "150.00");
}

TEST(CppWrapperTest, NamedParametersAndTextWithZeroBytes)
{
    Database db = Shop();
    Statement insert = db.Prepare("INSERT INTO items (id, name) VALUES (:id, :name)");
    insert.Bind(":id", 7).Bind(":name", std::string_view("a\0b", 3)).Run();
    Statement row = db.Prepare("SELECT name FROM items WHERE id = 7");
    ASSERT_TRUE(row.Step());
    EXPECT_EQ(row.Text(0), std::string("a\0b", 3));
    EXPECT_THROW(insert.ParameterIndex(":nope"), Error);
}

TEST(CppWrapperTest, ErrorsAreExceptionsWithCodeAndOffset)
{
    Database db = Shop();
    try
    {
        db.Prepare("SELECT nope FROM items").Step();
        FAIL() << "no exception";
    }
    catch (const Error &error)
    {
        EXPECT_EQ(error.Code(), MAPSQL_NOT_FOUND);
        EXPECT_STREQ(error.CodeName(), "NotFound");
        EXPECT_STREQ(error.what(), "there is no column nope");
        EXPECT_EQ(error.Offset(), 7);
    }
    db.Exec("INSERT INTO items VALUES (1, 'lamp', 1)");
    try
    {
        db.Exec("INSERT INTO items VALUES (1, 'again', 1)");
        FAIL() << "no exception";
    }
    catch (const Error &error)
    {
        EXPECT_EQ(error.Code(), MAPSQL_CONSTRAINT_VIOLATION);
    }
    EXPECT_THROW(Database::Open("mapsql://nobody"), Error);
}

TEST(CppWrapperTest, HandlesMoveAndCloseOnce)
{
    Database first = Shop();
    Database second = std::move(first);
    Statement statement = second.Prepare("SELECT 1");
    Statement moved = std::move(statement);
    ASSERT_TRUE(moved.Step());
    EXPECT_EQ(moved.Int64(0), 1);
    EXPECT_FALSE(moved.Step());
}

TEST(CppWrapperTest, ATransactionCommitsOrRollsBack)
{
    Database db = Shop();
    {
        mapsql::cpp::Transaction tx(db);
        db.Exec("INSERT INTO items VALUES (1, 'lamp', 1)");
        EXPECT_TRUE(db.InTransaction());
    } // not committed: rolled back
    EXPECT_FALSE(db.InTransaction());
    db.Transaction([&] { db.Exec("INSERT INTO items VALUES (2, 'desk', 2)"); });
    EXPECT_THROW(db.Transaction(
                     [&]
                     {
                         db.Exec("INSERT INTO items VALUES (3, 'chair', 3)");
                         db.Exec("INSERT INTO items VALUES (2, 'again', 4)"); // a duplicate key
                     }),
                 Error);
    Statement rows = db.Prepare("SELECT id FROM items ORDER BY id");
    std::vector<std::int64_t> ids;
    while (rows.Step())
    {
        ids.push_back(rows.Int64(0));
    }
    EXPECT_EQ(ids, (std::vector<std::int64_t>{2}));
    EXPECT_EQ(db.Transaction([&] { return 42; }), 42);
}

} // namespace
