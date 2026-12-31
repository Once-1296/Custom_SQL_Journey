"""MapSQL for Python: a DB-API 2.0 (PEP 249) driver.

    import mapsql

    with mapsql.connect("file:shop.db") as db:
        db.execute("CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))")
        db.execute("INSERT INTO items VALUES (?, ?)", (1, Decimal("19.90")))
        for item_id, price in db.execute("SELECT id, price FROM items"):
            print(item_id, price)

connect() takes the same URIs as the C API: file:PATH, PATH, :memory: or
mapsql://USER@HOST[:PORT] with a password. See docs/reference/bindings.md.
"""

import datetime as _datetime
import time as _time
from collections.abc import Mapping as _Mapping

from . import _mapsql

__all__ = [
    "apilevel", "threadsafety", "paramstyle", "connect", "Connection", "Cursor",
    "Warning", "Error", "InterfaceError", "DatabaseError", "DataError", "OperationalError",
    "IntegrityError", "InternalError", "ProgrammingError", "NotSupportedError",
    "Date", "Time", "Timestamp", "DateFromTicks", "TimeFromTicks", "TimestampFromTicks",
    "Binary", "STRING", "BINARY", "NUMBER", "DATETIME", "ROWID",
]

__version__ = _mapsql.version()

# PEP 249's module globals. Positional parameters are ?; :name works too, with a mapping.
apilevel = "2.0"
threadsafety = 1  # threads may share the module, not connections
paramstyle = "qmark"


# ----- Exceptions ---------------------------------------------------------------------------

class Warning(Exception):  # noqa: A001 (PEP 249 names it so)
    """Not raised by MapSQL; PEP 249 asks for it."""


class Error(Exception):
    """Every MapSQL error. `code` is the C API's result code, `code_name` its name
    ("ConstraintViolation"), and `offset` the byte offset in the statement it is about (-1 for
    none)."""

    code = 0
    code_name = ""
    offset = -1


class InterfaceError(Error):
    """The binding was used wrongly: a closed cursor, a value it can't bind."""


class DatabaseError(Error):
    """An error from the database."""


class DataError(DatabaseError):
    """A value is wrong: division by zero, overflow, a failed conversion."""


class OperationalError(DatabaseError):
    """The database couldn't do its job: a file or the network failed, a wrong password."""


class IntegrityError(DatabaseError):
    """A constraint said no: NOT NULL, UNIQUE, CHECK, FOREIGN KEY."""


class InternalError(DatabaseError):
    """A bug in MapSQL."""


class ProgrammingError(DatabaseError):
    """The SQL is wrong: a syntax error, a missing table, the wrong number of parameters."""


class NotSupportedError(DatabaseError):
    """Valid, but not something MapSQL does (yet)."""


class RaisedError(DatabaseError):
    """A script's RAISE; the message is the one raised."""


# The class for each C API result code (mapsql.h).
_mapsql.set_error_classes({
    1: ProgrammingError,  # SyntaxError
    2: ProgrammingError,  # NotFound
    3: ProgrammingError,  # AlreadyExists
    4: ProgrammingError,  # TypeError
    5: DataError,
    6: IntegrityError,  # ConstraintViolation
    7: OperationalError,  # IoError
    8: DatabaseError,  # Corruption
    9: OperationalError,  # Busy
    10: OperationalError,  # PermissionDenied
    11: InterfaceError,  # InvalidArgument
    12: NotSupportedError,
    13: InternalError,
    14: OperationalError,  # ResourceExhausted
    15: RaisedError,
    16: OperationalError,  # Interrupted: mapsql_interrupt, or the statement's time limit
})


def _error(cls, message):
    """An error the binding itself finds: the binding was misused (MAPSQL_INVALID_ARGUMENT)."""
    error = cls(message)
    error.code, error.code_name, error.offset = 11, "InvalidArgument", -1
    return error


# ----- Types (PEP 249) ----------------------------------------------------------------------

Date = _datetime.date
Time = _datetime.time
Timestamp = _datetime.datetime
Binary = bytes


def DateFromTicks(ticks):
    return Date(*_time.localtime(ticks)[:3])


def TimeFromTicks(ticks):
    return Time(*_time.localtime(ticks)[3:6])


def TimestampFromTicks(ticks):
    return Timestamp(*_time.localtime(ticks)[:6])


class _TypeGroup:
    """Compares equal to the type codes (a column's type as SQL writes it) of its types."""

    def __init__(self, *names):
        self.names = frozenset(names)

    def __eq__(self, type_code):
        return isinstance(type_code, str) and type_code.split("(")[0] in self.names

    def __hash__(self):
        return hash(self.names)


STRING = _TypeGroup("TEXT", "VARCHAR")
BINARY = _TypeGroup("BLOB")
NUMBER = _TypeGroup("BOOLEAN", "SMALLINT", "INTEGER", "BIGINT", "REAL", "DOUBLE", "DECIMAL")
DATETIME = _TypeGroup("DATE", "TIME", "TIMESTAMP")
ROWID = _TypeGroup()  # row IDs never appear in SQL


def _describe(name, type_code):
    """A PEP 249 description entry: (name, type_code, display_size, internal_size, precision,
    scale, null_ok); MapSQL gives the name, the type and a DECIMAL's precision and scale."""
    precision = scale = None
    if type_code.startswith("DECIMAL("):
        precision, scale = (int(part) for part in type_code[8:-1].split(","))
    return (name, type_code, None, None, precision, scale, None)


# ----- Connections and cursors --------------------------------------------------------------

def connect(uri, password=None, autocommit=False):
    """Opens a connection. `uri` is file:PATH, PATH, :memory: or mapsql://USER@HOST[:PORT]
    (then with `password`). See Connection for `autocommit`."""
    return Connection(_mapsql.open(uri, password), autocommit)


# Statements that control transactions themselves: no implicit BEGIN goes before them.
_TRANSACTION_WORDS = ("BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT", "RELEASE")


def _controls_transactions(sql):
    words = sql.lstrip().split(None, 1)
    return bool(words) and words[0].rstrip(";").upper() in _TRANSACTION_WORDS


class Connection:
    """A connection. As PEP 249 asks, autocommit is off unless `autocommit=True`: the first
    statement after connecting, commit() or rollback() starts a transaction, which commit() makes
    permanent and rollback() undoes; closing without committing rolls back. With autocommit on,
    each statement commits by itself, unless the program runs BEGIN. `with connect(...) as db:`
    commits when the block ends normally (rolls back if it raises) and then closes."""

    # PEP 249's optional extension: the exceptions, reachable from the connection.
    Warning, Error, InterfaceError, DatabaseError = Warning, Error, InterfaceError, DatabaseError
    DataError, OperationalError, IntegrityError = DataError, OperationalError, IntegrityError
    InternalError, ProgrammingError = InternalError, ProgrammingError
    NotSupportedError = NotSupportedError

    def __init__(self, raw, autocommit=False):
        self._raw = raw
        self.autocommit = autocommit

    def _open(self):
        if self._raw is None:
            raise _error(InterfaceError, "the connection is closed")
        return self._raw

    def cursor(self):
        return Cursor(self)

    @property
    def in_transaction(self):
        """Whether a transaction is waiting for commit() or rollback()."""
        return self._open().in_transaction

    def commit(self):
        """Commits the transaction in progress, if there is one."""
        if self._open().in_transaction:
            self._raw.execute_script("COMMIT")

    def rollback(self):
        """Undoes the transaction in progress, if there is one."""
        if self._open().in_transaction:
            self._raw.execute_script("ROLLBACK")

    def _begin_for(self, sql):
        # PEP 249's implicit transactions: BEGIN before a statement that isn't one of the
        # transaction statements, when autocommit is off and none is in progress.
        raw = self._open()
        if not self.autocommit and not raw.in_transaction and not _controls_transactions(sql):
            raw.execute_script("BEGIN")

    def close(self):
        """Closes the connection; its cursors stop working. Closing twice is fine."""
        if self._raw is not None:
            self._raw.close()
            self._raw = None

    def execute(self, sql, parameters=()):
        """A shortcut: a new cursor that has run `sql`."""
        cursor = self.cursor()
        cursor.execute(sql, parameters)
        return cursor

    def executescript(self, sql):
        """Runs every statement of a script, discarding rows. A transaction in progress is
        committed first, and the script's statements then commit by themselves (unless the
        script has its own BEGIN), as sqlite3's executescript does."""
        self.commit()
        self._open().execute_script(sql)

    @property
    def changes(self):
        """Rows changed by the last INSERT, UPDATE or DELETE on this connection."""
        return self._open().changes

    def __enter__(self):
        return self

    def __exit__(self, kind, value, traceback):
        if self._raw is not None:
            try:
                if kind is None:
                    self.commit()
                else:
                    self.rollback()
            finally:
                self.close()


class Cursor:
    """Runs statements and fetches their rows."""

    def __init__(self, connection):
        self.connection = connection
        self.arraysize = 1
        self.description = None
        self.rowcount = -1
        self.lastrowid = None  # MapSQL's row IDs never appear in SQL
        self._statement = None
        self._sql = None
        self._pending = None  # the first row, read by execute()
        self._columns = None  # the statement's columns as description last described them
        self._closed = False

    def _check(self):
        if self._closed:
            raise _error(InterfaceError, "the cursor is closed")
        self.connection._open()

    def execute(self, sql, parameters=()):
        """Runs one statement. `parameters` is a sequence for ? parameters, or a mapping for
        :name ones (keys without the colon)."""
        self._check()
        self.connection._begin_for(sql)
        if sql != self._sql or self._statement is None:
            self._close_statement()
            self._statement = self.connection._open().prepare(sql)
            self._sql = sql
        else:
            self._statement.reset()
            self._statement.clear_bindings()
        self._bind(parameters)
        self._pending = self._statement.step()
        columns = self._statement.columns()
        if columns != self._columns:  # a statement run again has the same ones, described once
            self._columns = columns
            self.description = [_describe(name, type_code)
                                for name, type_code in columns] or None
        self.rowcount = self._statement.changes
        return self

    def _bind(self, parameters):
        statement = self._statement
        names = statement.parameter_names
        if type(parameters) is tuple or type(parameters) is list:  # most calls: no ABC checks
            if len(parameters) == len(names):
                for number, value in enumerate(parameters, start=1):
                    statement.bind(number, value)
                return
        elif isinstance(parameters, _Mapping):
            for number, name in enumerate(names, start=1):
                if name is None:
                    raise _error(ProgrammingError,
                                 f"parameter {number} is positional: pass a sequence")
                try:
                    statement.bind(number, parameters[name[1:]])
                except KeyError:
                    raise _error(ProgrammingError, f"no value for the parameter {name}") from None
            return
        if isinstance(parameters, (str, bytes)):
            raise _error(ProgrammingError, "parameters must be a sequence or a mapping")
        values = list(parameters)
        if len(values) != len(names):
            raise _error(ProgrammingError, f"the statement has {len(names)} parameters, but "
                                           f"{len(values)} values were given")
        for number, value in enumerate(values, start=1):
            statement.bind(number, value)

    _BATCH_ROWS = 1000

    def executemany(self, sql, seq_of_parameters):
        """Runs `sql` once for each set of parameters, in batches of a thousand
        (mapsql_run_batch): an INSERT ... VALUES (?, ...) takes each batch in one run. A batch
        that fails changes nothing; those before it stay, in the transaction. rowcount is the
        total changed."""
        self._check()
        self.connection._begin_for(sql)
        if sql != self._sql or self._statement is None:
            self._close_statement()
            self._statement = self.connection._open().prepare(sql)
            self._sql = sql
        else:
            self._statement.reset()
        self._pending = None
        self.description = None
        self._columns = None
        total = 0
        rows = 0
        for parameters in seq_of_parameters:
            self._statement.clear_bindings()
            self._bind(parameters)
            self._statement.add_batch()
            rows += 1
            if rows % self._BATCH_ROWS == 0:
                total += max(self._statement.run_batch(), 0)
        if rows % self._BATCH_ROWS != 0:
            total += max(self._statement.run_batch(), 0)
        self.rowcount = total if self._statement.changes >= 0 else -1
        return self

    def fetchone(self):
        self._check()
        if self._pending is not None:
            row, self._pending = self._pending, None
            return row
        if self._statement is None or self.description is None:
            return None
        return self._statement.step()

    def fetchmany(self, size=None):
        size = self.arraysize if size is None else size
        rows = []
        while len(rows) < size:
            row = self.fetchone()
            if row is None:
                break
            rows.append(row)
        return rows

    def fetchall(self):
        self._check()
        rows = []
        if self._pending is not None:
            rows.append(self._pending)
            self._pending = None
        if self._statement is None or self.description is None:
            return rows
        step = self._statement.step
        while (row := step()) is not None:
            rows.append(row)
        return rows

    def __iter__(self):
        while (row := self.fetchone()) is not None:
            yield row

    def setinputsizes(self, sizes):
        """Does nothing, as PEP 249 allows."""

    def setoutputsize(self, size, column=None):
        """Does nothing, as PEP 249 allows."""

    def _close_statement(self):
        if self._statement is not None:
            self._statement.close()
            self._statement = None
            self._sql = None
            self._pending = None
            self._columns = None

    def close(self):
        self._close_statement()
        self._closed = True

    def __enter__(self):
        return self

    def __exit__(self, *exception):
        self.close()
