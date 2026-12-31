"""The Python binding: PEP 249's interface, and how values cross between Python and MapSQL."""

import datetime
import mmap
import os
import sys
import tempfile
import unittest
from decimal import Decimal

import mapsql


def shop():
    db = mapsql.connect(":memory:")
    db.executescript("CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT NOT NULL,"
                     " price DECIMAL(8, 2));"
                     "INSERT INTO items VALUES (1, 'lamp', 19.90), (2, 'desk', 120.00)")
    return db


class ModuleTest(unittest.TestCase):
    def test_the_pep_249_globals(self):
        self.assertEqual(mapsql.apilevel, "2.0")
        self.assertEqual(mapsql.threadsafety, 1)
        self.assertEqual(mapsql.paramstyle, "qmark")
        self.assertTrue(mapsql.__version__)

    def test_the_exception_hierarchy(self):
        self.assertTrue(issubclass(mapsql.IntegrityError, mapsql.DatabaseError))
        self.assertTrue(issubclass(mapsql.DatabaseError, mapsql.Error))
        self.assertTrue(issubclass(mapsql.InterfaceError, mapsql.Error))
        self.assertIs(mapsql.Connection.IntegrityError, mapsql.IntegrityError)


class ValuesTest(unittest.TestCase):
    """Each Python type goes in and comes back as itself."""

    def round_trip(self, sql_type, value):
        db = mapsql.connect(":memory:")
        db.execute(f"CREATE TABLE t (v {sql_type})")
        db.execute("INSERT INTO t VALUES (?)", (value,))
        (back,) = db.execute("SELECT v FROM t").fetchone()
        db.close()
        return back

    def test_every_type(self):
        cases = [
            ("BOOLEAN", True),
            ("SMALLINT", -32768),
            ("INTEGER", 2_000_000_000),
            ("BIGINT", 9007199254740993),
            ("DOUBLE", 0.1),
            ("DECIMAL(10, 2)", Decimal("12.30")),
            ("DECIMAL(18, 4)", Decimal("-0.0005")),
            ("TEXT", "Zoë 🐘"),
            ("VARCHAR(5)", "short"),
            ("BLOB", b"\x00\xff"),
            ("DATE", datetime.date(2026, 12, 24)),
            ("TIME", datetime.time(7, 5, 0, 500000)),
            ("TIMESTAMP", datetime.datetime(2026, 12, 24, 18, 30, 0, 250000)),
        ]
        for sql_type, value in cases:
            with self.subTest(sql_type):
                back = self.round_trip(sql_type, value)
                self.assertEqual(back, value)
                self.assertIs(type(back), type(value))

    def test_null_is_none(self):
        self.assertIsNone(self.round_trip("TEXT", None))

    def test_decimals_stay_exact(self):
        db = shop()
        (total,) = db.execute("SELECT sum(price) * 3 FROM items").fetchone()
        self.assertEqual(total, Decimal("419.70"))
        self.assertEqual(str(total), "419.70")

    def test_a_decimal_rounds_to_the_columns_scale(self):
        self.assertEqual(self.round_trip("DECIMAL(10, 2)", Decimal("1.005")), Decimal("1.01"))

    def test_other_buffers_bind_as_blobs(self):
        self.assertEqual(self.round_trip("BLOB", bytearray(b"ab")), b"ab")
        self.assertEqual(self.round_trip("BLOB", memoryview(b"cd")), b"cd")

    def test_values_mapsql_cant_hold(self):
        db = mapsql.connect(":memory:")
        with self.assertRaises(mapsql.DataError):
            db.execute("SELECT ?", (2**63,))
        with self.assertRaises(mapsql.NotSupportedError):
            db.execute("SELECT ?", (datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc),))
        with self.assertRaises(mapsql.InterfaceError) as raised:
            db.execute("SELECT ?", (object(),))
        self.assertEqual(str(raised.exception), "can't bind a value of type object to parameter 1")
        with self.assertRaises(mapsql.DataError):
            db.execute("SELECT ?", (Decimal("NaN"),))

    # The C API takes lengths as int, so a longer value is refused rather than cut. The mapping is
    # never touched, so it costs address space only (not on Windows, which commits it).
    @unittest.skipIf(sys.platform == "win32" or sys.maxsize < 2**32, "needs a 64-bit POSIX system")
    def test_a_value_over_2_gib_is_refused(self):
        db = mapsql.connect(":memory:")
        with mmap.mmap(-1, 2**31) as huge:
            with self.assertRaises(mapsql.DataError) as raised:
                db.execute("SELECT ?", (memoryview(huge),))
        self.assertEqual(str(raised.exception), "a value longer than 2147483647 bytes can't be bound")


class CursorTest(unittest.TestCase):
    def test_fetching(self):
        cursor = shop().execute("SELECT id, name FROM items ORDER BY id")
        self.assertEqual(cursor.fetchone(), (1, "lamp"))
        self.assertEqual(cursor.fetchall(), [(2, "desk")])
        self.assertIsNone(cursor.fetchone())

    def test_fetchmany_and_iteration(self):
        db = shop()
        cursor = db.execute("SELECT id FROM items ORDER BY id")
        self.assertEqual(cursor.fetchmany(5), [(1,), (2,)])
        self.assertEqual([row for row in db.execute("SELECT name FROM items ORDER BY id")],
                         [("lamp",), ("desk",)])
        cursor = db.cursor()
        cursor.arraysize = 1
        cursor.execute("SELECT id FROM items ORDER BY id")
        self.assertEqual(cursor.fetchmany(), [(1,)])

    def test_description(self):
        cursor = shop().execute("SELECT name, price FROM items")
        self.assertEqual(cursor.description, [
            ("name", "TEXT", None, None, None, None, None),
            ("price", "DECIMAL(8, 2)", None, None, 8, 2, None),
        ])
        self.assertEqual(cursor.description[0][1], mapsql.STRING)
        self.assertEqual(cursor.description[1][1], mapsql.NUMBER)
        self.assertNotEqual(cursor.description[1][1], mapsql.DATETIME)
        self.assertIsNone(shop().execute("UPDATE items SET price = 1").description)

    def test_rowcount(self):
        db = shop()
        self.assertEqual(db.execute("UPDATE items SET price = price + 1").rowcount, 2)
        self.assertEqual(db.execute("DELETE FROM items WHERE id = 99").rowcount, 0)
        self.assertEqual(db.execute("SELECT * FROM items").rowcount, -1)
        self.assertEqual(db.execute("CREATE TABLE other (a BIGINT)").rowcount, -1)
        cursor = db.cursor()
        cursor.executemany("INSERT INTO other VALUES (?)", [(1,), (2,), (3,)])
        self.assertEqual(cursor.rowcount, 3)
        self.assertEqual(db.changes, 3)  # the batch is one statement

    def test_executemany_runs_in_batches(self):
        db = shop()
        db.execute("CREATE TABLE readings (id BIGINT PRIMARY KEY, value DOUBLE)")
        cursor = db.cursor()
        cursor.executemany("INSERT INTO readings VALUES (?, ?)",
                           ((i, i / 2) for i in range(2500)))
        self.assertEqual(cursor.rowcount, 2500)
        self.assertEqual(db.execute("SELECT count(*), sum(value) FROM readings").fetchone(),
                         (2500, 1561875.0))
        db.commit()
        # A failing batch changes nothing; the batches before it stay, until a rollback.
        rows = [(i, 0.0) for i in range(2500, 4000)] + [(7, 0.0)]
        with self.assertRaises(mapsql.IntegrityError):
            cursor.executemany("INSERT INTO readings VALUES (?, ?)", rows)
        self.assertEqual(db.execute("SELECT count(*) FROM readings").fetchone(), (3500,))
        db.rollback()
        self.assertEqual(db.execute("SELECT count(*) FROM readings").fetchone(), (2500,))

    def test_a_row_that_cant_be_bound_leaves_nothing_for_the_next_executemany(self):
        db = shop()
        cursor = db.cursor()
        insert = "INSERT INTO items VALUES (?, ?, 1)"
        with self.assertRaises(mapsql.ProgrammingError):
            cursor.executemany(insert, [(3, "chair"), (4, "shelf", "one too many")])
        with self.assertRaises(mapsql.InterfaceError):
            cursor.executemany(insert, [(5, "rug"), (6, object())])
        cursor.executemany(insert, [(7, "stool")])  # the same statement, run again
        self.assertEqual(db.execute("SELECT name FROM items ORDER BY id").fetchall(),
                         [("lamp",), ("desk",), ("stool",)])

    def test_a_cursor_runs_the_same_statement_again(self):
        db = shop()
        cursor = db.cursor()
        for item_id, expected in [(1, "lamp"), (2, "desk"), (1, "lamp")]:
            cursor.execute("SELECT name FROM items WHERE id = ?", (item_id,))
            self.assertEqual(cursor.fetchone(), (expected,))

    def test_a_statement_run_again_describes_its_columns_as_they_are_now(self):
        db = shop()
        cursor = db.cursor()
        cursor.execute("SELECT * FROM items WHERE id = ?", (1,))
        self.assertEqual([column[0] for column in cursor.description], ["id", "name", "price"])
        db.execute("ALTER TABLE items ADD COLUMN stock BIGINT")
        cursor.execute("SELECT * FROM items WHERE id = ?", (1,))
        self.assertEqual([column[0] for column in cursor.description],
                         ["id", "name", "price", "stock"])
        self.assertEqual(cursor.fetchall(), [(1, "lamp", Decimal("19.90"), None)])

    def test_a_query_after_executemany_is_described_again(self):
        db = shop()
        cursor = db.cursor()
        select = "SELECT name FROM items WHERE id = ?"
        cursor.execute(select, (1,))
        cursor.executemany(select, [(1,), (2,)])
        self.assertIsNone(cursor.description)
        cursor.execute(select, (2,))
        self.assertEqual(cursor.description, [("name", "TEXT", None, None, None, None, None)])
        self.assertEqual(cursor.fetchall(), [("desk",)])

    def test_fetchall_after_fetchone_and_after_a_change(self):
        db = shop()
        cursor = db.execute("SELECT id FROM items ORDER BY id")
        self.assertEqual(cursor.fetchone(), (1,))
        self.assertEqual(cursor.fetchall(), [(2,)])
        self.assertEqual(cursor.fetchall(), [])
        self.assertEqual(db.execute("UPDATE items SET price = 1").fetchall(), [])

    def test_named_parameters(self):
        db = shop()
        cursor = db.execute("SELECT name FROM items WHERE id = :id OR name = :name ORDER BY id",
                            {"id": 1, "name": "desk"})
        self.assertEqual(cursor.fetchall(), [("lamp",), ("desk",)])
        with self.assertRaises(mapsql.ProgrammingError) as raised:
            db.execute("SELECT :id", {})
        self.assertEqual(str(raised.exception), "no value for the parameter :id")
        with self.assertRaises(mapsql.ProgrammingError):
            db.execute("SELECT ?", {"id": 1})

    def test_the_number_of_values_must_match(self):
        with self.assertRaises(mapsql.ProgrammingError) as raised:
            shop().execute("SELECT ?, ?", (1,))
        self.assertEqual(str(raised.exception),
                         "the statement has 2 parameters, but 1 values were given")
        with self.assertRaises(mapsql.ProgrammingError):
            shop().execute("SELECT ?", "x")

    def test_closed_cursors_and_connections(self):
        db = shop()
        cursor = db.cursor()
        cursor.close()
        with self.assertRaises(mapsql.InterfaceError):
            cursor.execute("SELECT 1")
        db.close()
        db.close()
        with self.assertRaises(mapsql.InterfaceError):
            db.execute("SELECT 1")


class ErrorsTest(unittest.TestCase):
    def test_errors_carry_code_name_and_offset(self):
        with self.assertRaises(mapsql.ProgrammingError) as raised:
            shop().execute("SELECT nope FROM items")
        error = raised.exception
        self.assertEqual(str(error), "there is no column nope")
        self.assertEqual(error.code_name, "NotFound")
        self.assertEqual(error.code, 2)
        self.assertEqual(error.offset, 7)

    def test_each_code_has_its_class(self):
        db = shop()
        cases = [
            ("SELECT FROM", mapsql.ProgrammingError),
            ("SELECT 1 / 0", mapsql.DataError),
            ("INSERT INTO items VALUES (1, 'again', 1)", mapsql.IntegrityError),
            ("RAISE 'stop'", mapsql.RaisedError),
        ]
        for sql, cls in cases:
            with self.subTest(sql), self.assertRaises(cls):
                db.executescript(sql)

    def test_a_statement_past_its_time_limit_is_an_operational_error(self):
        db = mapsql.connect(":memory:?statement_timeout=20")
        with self.assertRaises(mapsql.OperationalError) as raised:
            db.executescript("WHILE TRUE DO END WHILE")
        self.assertEqual(raised.exception.code_name, "Interrupted")
        self.assertEqual(raised.exception.code, 16)

    def test_a_missing_file_directory(self):
        with self.assertRaises(mapsql.DatabaseError):
            mapsql.connect("file:/nonexistent-dir/x.db")


class TransactionTest(unittest.TestCase):
    """PEP 249's transactions: autocommit is off, so statements wait for commit()."""

    def count(self, db):
        return db.execute("SELECT count(*) FROM items").fetchone()[0]

    def test_rollback_undoes_and_commit_keeps(self):
        db = shop()
        self.assertFalse(db.in_transaction)
        db.execute("DELETE FROM items")
        self.assertTrue(db.in_transaction)  # the DELETE began one
        db.rollback()
        self.assertFalse(db.in_transaction)
        self.assertEqual(self.count(db), 2)
        db.execute("DELETE FROM items WHERE id = 1")
        db.commit()
        db.rollback()  # nothing left to undo
        self.assertEqual(self.count(db), 1)

    def test_closing_without_commit_rolls_back(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "t.db")
            db = mapsql.connect(path)
            db.executescript("CREATE TABLE t (a BIGINT)")
            db.execute("INSERT INTO t VALUES (1)")
            db.close()
            db = mapsql.connect(path)
            self.assertEqual(db.execute("SELECT count(*) FROM t").fetchone()[0], 0)
            db.close()

    def test_with_commits_unless_it_raises(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "t.db")
            with mapsql.connect(path) as db:
                db.executescript("CREATE TABLE t (a BIGINT)")
                db.execute("INSERT INTO t VALUES (1)")
            with self.assertRaises(ZeroDivisionError), mapsql.connect(path) as db:
                db.execute("INSERT INTO t VALUES (2)")
                1 / 0
            with mapsql.connect(path) as db:
                self.assertEqual(db.execute("SELECT a FROM t").fetchall(), [(1,)])

    def test_autocommit_commits_each_statement(self):
        db = shop()
        db.autocommit = True
        db.execute("DELETE FROM items WHERE id = 1")
        self.assertFalse(db.in_transaction)
        db.rollback()  # nothing to undo
        self.assertEqual(self.count(db), 1)

    def test_explicit_transaction_statements_work_too(self):
        db = shop()
        db.autocommit = True
        db.execute("BEGIN")
        db.execute("DELETE FROM items")
        db.execute("SAVEPOINT s")
        db.execute("ROLLBACK")
        self.assertEqual(self.count(db), 2)

    def test_a_failed_statement_keeps_the_transaction(self):
        db = shop()
        db.execute("INSERT INTO items VALUES (3, 'chair', 5)")
        with self.assertRaises(mapsql.IntegrityError):
            db.execute("INSERT INTO items VALUES (3, 'again', 6)")
        self.assertTrue(db.in_transaction)
        db.commit()
        self.assertEqual(self.count(db), 3)


class FileTest(unittest.TestCase):
    def test_data_survives_reconnecting(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "shop.db")
            with mapsql.connect(path) as db:
                db.execute("CREATE TABLE kept (a BIGINT)")
                db.execute("INSERT INTO kept VALUES (7)")
            with mapsql.connect(path) as db:
                self.assertEqual(db.execute("SELECT a FROM kept").fetchall(), [(7,)])


if __name__ == "__main__":
    unittest.main()
