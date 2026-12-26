/* mapsql._mapsql: the C half of MapSQL's Python binding. It wraps the C API (mapsql.h) in two
 * types, Connection and Statement, and converts values between Python and MapSQL; the DB-API 2.0
 * layer (mapsql/__init__.py) is Python on top of it.
 *
 * Values, both ways (docs/reference/bindings.md):
 *   None <-> NULL, bool <-> BOOLEAN, int <-> SMALLINT/INTEGER/BIGINT, float <-> REAL/DOUBLE,
 *   decimal.Decimal <-> DECIMAL, str <-> TEXT/VARCHAR, bytes (any buffer going in) <-> BLOB,
 *   datetime.date <-> DATE, datetime.time <-> TIME, datetime.datetime <-> TIMESTAMP.
 * Decimals and dates cross as text (mapsql_bind_typed, mapsql_column_text), so they stay exact.
 *
 * The GIL is released while MapSQL runs a statement. A connection, like the C API's, is for one
 * thread at a time (threadsafety 1). */
/* Python.h must come first, so clang-format leaves the order alone. */
/* clang-format off */
#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <limits.h>
#include <datetime.h>
/* clang-format on */

#include "mapsql.h"

/* Set up when the module loads. */
static PyObject *decimal_type;       /* decimal.Decimal */
static PyObject *date_from_text;     /* datetime.date.fromisoformat */
static PyObject *time_from_text;     /* datetime.time.fromisoformat */
static PyObject *datetime_from_text; /* datetime.datetime.fromisoformat */
static PyObject *error_classes;      /* {code: exception class}, from set_error_classes */

/* ----- Errors ------------------------------------------------------------------------------ */

/* Raises the exception for `code` with `message`, giving it the attributes code, code_name and
 * offset. Returns NULL, for `return Raise(...)`. */
static PyObject *Raise(int code, const char *message, int offset)
{
    PyObject *cls = NULL;
    PyObject *key = PyLong_FromLong(code);
    if (key != NULL && error_classes != NULL)
    {
        cls = PyDict_GetItemWithError(error_classes, key);
    }
    Py_XDECREF(key);
    if (cls == NULL)
    {
        if (!PyErr_Occurred())
        {
            PyErr_Format(PyExc_RuntimeError, "%s: %s", mapsql_errstr(code), message);
        }
        return NULL;
    }
    PyObject *error = PyObject_CallFunction(cls, "s", message);
    if (error == NULL)
    {
        return NULL;
    }
    PyObject *code_object = PyLong_FromLong(code);
    PyObject *name = PyUnicode_FromString(mapsql_errstr(code));
    PyObject *offset_object = PyLong_FromLong(offset);
    if (code_object != NULL && name != NULL && offset_object != NULL &&
        PyObject_SetAttrString(error, "code", code_object) == 0 &&
        PyObject_SetAttrString(error, "code_name", name) == 0 &&
        PyObject_SetAttrString(error, "offset", offset_object) == 0)
    {
        PyErr_SetObject(cls, error);
    }
    Py_XDECREF(code_object);
    Py_XDECREF(name);
    Py_XDECREF(offset_object);
    Py_DECREF(error);
    return NULL;
}

static PyObject *RaiseFromDb(mapsql_db *db, int code)
{
    return Raise(code, mapsql_errmsg(db), mapsql_error_offset(db));
}

/* ----- Connection -------------------------------------------------------------------------- */

typedef struct
{
    PyObject_HEAD
    mapsql_db *db; /* NULL once closed */
} Connection;

static PyTypeObject ConnectionType;

static int ConnectionIsOpen(Connection *self)
{
    if (self->db == NULL)
    {
        Raise(MAPSQL_INVALID_ARGUMENT, "the connection is closed", -1);
        return 0;
    }
    return 1;
}

static void ConnectionDealloc(Connection *self)
{
    mapsql_close(self->db);
    Py_TYPE(self)->tp_free((PyObject *)self);
}

static PyObject *ConnectionClose(Connection *self, PyObject *unused)
{
    (void)unused;
    mapsql_close(self->db);
    self->db = NULL;
    Py_RETURN_NONE;
}

static PyObject *ConnectionExecuteScript(Connection *self, PyObject *args)
{
    const char *sql;
    int code;
    if (!PyArg_ParseTuple(args, "s", &sql) || !ConnectionIsOpen(self))
    {
        return NULL;
    }
    Py_BEGIN_ALLOW_THREADS
    code = mapsql_exec(self->db, sql);
    Py_END_ALLOW_THREADS
    if (code != MAPSQL_OK)
    {
        return RaiseFromDb(self->db, code);
    }
    Py_RETURN_NONE;
}

static PyObject *ConnectionChanges(Connection *self, void *unused)
{
    (void)unused;
    if (!ConnectionIsOpen(self))
    {
        return NULL;
    }
    return PyLong_FromLongLong(mapsql_changes(self->db));
}

static PyObject *ConnectionInTransaction(Connection *self, void *unused)
{
    (void)unused;
    if (!ConnectionIsOpen(self))
    {
        return NULL;
    }
    return PyBool_FromLong(mapsql_in_transaction(self->db));
}

static PyObject *ConnectionPrepare(Connection *self, PyObject *args);

static PyMethodDef ConnectionMethods[] = {
    {"close", (PyCFunction)ConnectionClose, METH_NOARGS, "Closes the connection."},
    {"execute_script", (PyCFunction)ConnectionExecuteScript, METH_VARARGS,
     "Runs every statement of a script."},
    {"prepare", (PyCFunction)ConnectionPrepare, METH_VARARGS, "Prepares one statement."},
    {NULL, NULL, 0, NULL},
};

static PyGetSetDef ConnectionGetSet[] = {
    {"changes", (getter)ConnectionChanges, NULL,
     "Rows changed by the last INSERT, UPDATE or DELETE.", NULL},
    {"in_transaction", (getter)ConnectionInTransaction, NULL,
     "Whether a BEGIN waits for its COMMIT or ROLLBACK.", NULL},
    {NULL, NULL, NULL, NULL, NULL},
};

static PyTypeObject ConnectionType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "mapsql._mapsql.Connection",
    .tp_basicsize = sizeof(Connection),
    .tp_dealloc = (destructor)ConnectionDealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "A connection, from open().",
    .tp_methods = ConnectionMethods,
    .tp_getset = ConnectionGetSet,
};

/* ----- Statement --------------------------------------------------------------------------- */

typedef struct
{
    PyObject_HEAD
    Connection *connection; /* kept alive while the statement is */
    mapsql_stmt *stmt;      /* NULL once closed */
} Statement;

static PyTypeObject StatementType;

static int StatementIsOpen(Statement *self)
{
    if (self->stmt == NULL || self->connection->db == NULL)
    {
        Raise(MAPSQL_INVALID_ARGUMENT, "the statement is closed", -1);
        return 0;
    }
    return 1;
}

static void StatementDealloc(Statement *self)
{
    /* Safe after the connection has closed: finalizing only frees the statement. */
    mapsql_finalize(self->stmt);
    Py_DECREF(self->connection);
    Py_TYPE(self)->tp_free((PyObject *)self);
}

static PyObject *ConnectionPrepare(Connection *self, PyObject *args)
{
    const char *sql;
    mapsql_stmt *stmt = NULL;
    int code;
    if (!PyArg_ParseTuple(args, "s", &sql) || !ConnectionIsOpen(self))
    {
        return NULL;
    }
    Py_BEGIN_ALLOW_THREADS
    code = mapsql_prepare(self->db, sql, &stmt);
    Py_END_ALLOW_THREADS
    if (code != MAPSQL_OK)
    {
        return RaiseFromDb(self->db, code);
    }
    Statement *statement = PyObject_New(Statement, &StatementType);
    if (statement == NULL)
    {
        mapsql_finalize(stmt);
        return NULL;
    }
    Py_INCREF(self);
    statement->connection = self;
    statement->stmt = stmt;
    return (PyObject *)statement;
}

static PyObject *StatementClose(Statement *self, PyObject *unused)
{
    (void)unused;
    mapsql_finalize(self->stmt);
    self->stmt = NULL;
    Py_RETURN_NONE;
}

/* The result of a mapsql_bind_*: None, or the error raised. */
static PyObject *Bound(Statement *self, int code)
{
    if (code != MAPSQL_OK)
    {
        return RaiseFromDb(self->connection->db, code);
    }
    Py_RETURN_NONE;
}

/* The C API takes lengths as int: refuse a longer value rather than cut it. 0 after raising. */
static int FitsLength(Py_ssize_t length)
{
    if (length > INT_MAX)
    {
        Raise(MAPSQL_DATA_ERROR, "a value longer than 2147483647 bytes can't be bound", -1);
        return 0;
    }
    return 1;
}

/* Binds `value` as text produced by calling text_of(value), typed `type`. */
static PyObject *BindAsText(Statement *self, int index, int type, PyObject *text_object)
{
    if (text_object == NULL)
    {
        return NULL;
    }
    Py_ssize_t length;
    const char *text = PyUnicode_AsUTF8AndSize(text_object, &length);
    PyObject *result =
        text == NULL || !FitsLength(length)
            ? NULL
            : Bound(self, mapsql_bind_typed(self->stmt, index, type, text, (int)length));
    Py_DECREF(text_object);
    return result;
}

/* A datetime or time with a time zone can't be bound: MapSQL's types have none. */
static int RefuseTimeZone(PyObject *value)
{
    PyObject *zone = PyObject_GetAttrString(value, "tzinfo");
    if (zone == NULL)
    {
        return 0;
    }
    const int none = zone == Py_None;
    Py_DECREF(zone);
    if (!none)
    {
        Raise(MAPSQL_NOT_SUPPORTED,
              "MapSQL's TIMESTAMP and TIME have no time zone: convert the value to a naive one "
              "(for example in UTC) first",
              -1);
        return 0;
    }
    return 1;
}

static PyObject *StatementBind(Statement *self, PyObject *args)
{
    int index;
    PyObject *value;
    if (!PyArg_ParseTuple(args, "iO", &index, &value) || !StatementIsOpen(self))
    {
        return NULL;
    }
    mapsql_stmt *stmt = self->stmt;
    if (value == Py_None)
    {
        return Bound(self, mapsql_bind_null(stmt, index));
    }
    if (PyBool_Check(value))
    {
        return Bound(self, mapsql_bind_bool(stmt, index, value == Py_True));
    }
    if (PyLong_Check(value))
    {
        int overflow = 0;
        const long long number = PyLong_AsLongLongAndOverflow(value, &overflow);
        if (overflow != 0)
        {
            return Raise(MAPSQL_DATA_ERROR, "the integer doesn't fit a BIGINT", -1);
        }
        if (number == -1 && PyErr_Occurred())
        {
            return NULL;
        }
        return Bound(self, mapsql_bind_int64(stmt, index, number));
    }
    if (PyFloat_Check(value))
    {
        return Bound(self, mapsql_bind_double(stmt, index, PyFloat_AsDouble(value)));
    }
    if (PyUnicode_Check(value))
    {
        Py_ssize_t length;
        const char *text = PyUnicode_AsUTF8AndSize(value, &length);
        return text == NULL || !FitsLength(length)
                   ? NULL
                   : Bound(self, mapsql_bind_text(stmt, index, text, (int)length));
    }
    if (PyObject_IsInstance(value, decimal_type) == 1)
    {
        /* format(value, "f"): plain digits, never an exponent. */
        PyObject *spec = PyUnicode_FromString("f");
        PyObject *text = spec == NULL ? NULL : PyObject_Format(value, spec);
        Py_XDECREF(spec);
        return BindAsText(self, index, MAPSQL_TYPE_DECIMAL, text);
    }
    /* datetime is a kind of date, so it comes first. */
    if (PyDateTime_Check(value))
    {
        if (!RefuseTimeZone(value))
        {
            return NULL;
        }
        return BindAsText(self, index, MAPSQL_TYPE_TIMESTAMP,
                          PyObject_CallMethod(value, "isoformat", "s", " "));
    }
    if (PyDate_Check(value))
    {
        return BindAsText(self, index, MAPSQL_TYPE_DATE,
                          PyObject_CallMethod(value, "isoformat", NULL));
    }
    if (PyTime_Check(value))
    {
        if (!RefuseTimeZone(value))
        {
            return NULL;
        }
        return BindAsText(self, index, MAPSQL_TYPE_TIME,
                          PyObject_CallMethod(value, "isoformat", NULL));
    }
    if (PyObject_CheckBuffer(value))
    {
        Py_buffer buffer;
        if (PyObject_GetBuffer(value, &buffer, PyBUF_CONTIG_RO) != 0)
        {
            return NULL;
        }
        PyObject *result =
            FitsLength(buffer.len)
                ? Bound(self, mapsql_bind_blob(stmt, index, buffer.buf, (int)buffer.len))
                : NULL;
        PyBuffer_Release(&buffer);
        return result;
    }
    PyObject *type_name = PyType_GetName(Py_TYPE(value));
    PyObject *message = type_name == NULL
                            ? NULL
                            : PyUnicode_FromFormat("can't bind a value of type %U to parameter %d",
                                                   type_name, index);
    Py_XDECREF(type_name);
    if (message == NULL)
    {
        return NULL;
    }
    Raise(MAPSQL_INVALID_ARGUMENT, PyUnicode_AsUTF8(message), -1);
    Py_DECREF(message);
    return NULL;
}

static PyObject *StatementClearBindings(Statement *self, PyObject *unused)
{
    (void)unused;
    return StatementIsOpen(self) ? Bound(self, mapsql_clear_bindings(self->stmt)) : NULL;
}

static PyObject *StatementReset(Statement *self, PyObject *unused)
{
    (void)unused;
    return StatementIsOpen(self) ? Bound(self, mapsql_reset(self->stmt)) : NULL;
}

/* Calls `parse` on the column's text. */
static PyObject *ParseColumn(PyObject *parse, mapsql_stmt *stmt, int column)
{
    return PyObject_CallFunction(parse, "s", mapsql_column_text(stmt, column));
}

static PyObject *ColumnValue(mapsql_stmt *stmt, int column)
{
    if (mapsql_column_is_null(stmt, column))
    {
        Py_RETURN_NONE;
    }
    switch (mapsql_column_type(stmt, column))
    {
    case MAPSQL_TYPE_BOOLEAN:
        return PyBool_FromLong(mapsql_column_int64(stmt, column) != 0);
    case MAPSQL_TYPE_SMALLINT:
    case MAPSQL_TYPE_INTEGER:
    case MAPSQL_TYPE_BIGINT:
        return PyLong_FromLongLong(mapsql_column_int64(stmt, column));
    case MAPSQL_TYPE_REAL:
    case MAPSQL_TYPE_DOUBLE:
        return PyFloat_FromDouble(mapsql_column_double(stmt, column));
    case MAPSQL_TYPE_DECIMAL:
        return ParseColumn(decimal_type, stmt, column);
    case MAPSQL_TYPE_TEXT:
    case MAPSQL_TYPE_VARCHAR:
        return PyUnicode_DecodeUTF8(mapsql_column_blob(stmt, column),
                                    mapsql_column_bytes(stmt, column), "strict");
    case MAPSQL_TYPE_BLOB:
        return PyBytes_FromStringAndSize(mapsql_column_blob(stmt, column),
                                         mapsql_column_bytes(stmt, column));
    case MAPSQL_TYPE_DATE:
        return ParseColumn(date_from_text, stmt, column);
    case MAPSQL_TYPE_TIME:
        return ParseColumn(time_from_text, stmt, column);
    case MAPSQL_TYPE_TIMESTAMP:
        return ParseColumn(datetime_from_text, stmt, column);
    default:
        return PyUnicode_FromString(mapsql_column_text(stmt, column));
    }
}

/* Runs the statement (on the first call) and returns its next row as a tuple, or None. */
static PyObject *StatementStep(Statement *self, PyObject *unused)
{
    (void)unused;
    int code;
    if (!StatementIsOpen(self))
    {
        return NULL;
    }
    Py_BEGIN_ALLOW_THREADS
    code = mapsql_step(self->stmt);
    Py_END_ALLOW_THREADS
    if (code == MAPSQL_DONE)
    {
        Py_RETURN_NONE;
    }
    if (code != MAPSQL_ROW)
    {
        return RaiseFromDb(self->connection->db, code);
    }
    const int count = mapsql_column_count(self->stmt);
    PyObject *row = PyTuple_New(count);
    for (int i = 0; row != NULL && i < count; ++i)
    {
        PyObject *value = ColumnValue(self->stmt, i);
        if (value == NULL)
        {
            Py_CLEAR(row);
            break;
        }
        PyTuple_SET_ITEM(row, i, value);
    }
    return row;
}

/* [(name, decltype), ...] for the statement's columns, once it has run. */
static PyObject *StatementColumns(Statement *self, PyObject *unused)
{
    (void)unused;
    if (!StatementIsOpen(self))
    {
        return NULL;
    }
    const int count = mapsql_column_count(self->stmt);
    PyObject *columns = PyList_New(count);
    for (int i = 0; columns != NULL && i < count; ++i)
    {
        PyObject *column = Py_BuildValue("(ss)", mapsql_column_name(self->stmt, i),
                                         mapsql_column_decltype(self->stmt, i));
        if (column == NULL)
        {
            Py_CLEAR(columns);
            break;
        }
        PyList_SET_ITEM(columns, i, column);
    }
    return columns;
}

static PyObject *StatementParameterCount(Statement *self, void *unused)
{
    (void)unused;
    return StatementIsOpen(self) ? PyLong_FromLong(mapsql_bind_parameter_count(self->stmt)) : NULL;
}

/* [":name" or None, ...]: the parameters' names, by number from 1. */
static PyObject *StatementParameterNames(Statement *self, void *unused)
{
    (void)unused;
    if (!StatementIsOpen(self))
    {
        return NULL;
    }
    const int count = mapsql_bind_parameter_count(self->stmt);
    PyObject *names = PyList_New(count);
    for (int i = 0; names != NULL && i < count; ++i)
    {
        const char *name = mapsql_bind_parameter_name(self->stmt, i + 1);
        PyObject *item = name != NULL ? PyUnicode_FromString(name) : Py_NewRef(Py_None);
        if (item == NULL)
        {
            Py_CLEAR(names);
            break;
        }
        PyList_SET_ITEM(names, i, item);
    }
    return names;
}

static PyObject *StatementAddBatch(Statement *self, PyObject *unused)
{
    (void)unused;
    return StatementIsOpen(self) ? Bound(self, mapsql_add_batch(self->stmt)) : NULL;
}

/* Runs the batch: the rows changed in all. */
static PyObject *StatementRunBatch(Statement *self, PyObject *unused)
{
    (void)unused;
    int code;
    if (!StatementIsOpen(self))
    {
        return NULL;
    }
    Py_BEGIN_ALLOW_THREADS
    code = mapsql_run_batch(self->stmt);
    Py_END_ALLOW_THREADS
    if (code != MAPSQL_DONE)
    {
        return RaiseFromDb(self->connection->db, code);
    }
    return PyLong_FromLongLong(mapsql_stmt_changes(self->stmt));
}

static PyObject *StatementChanges(Statement *self, void *unused)
{
    (void)unused;
    return StatementIsOpen(self) ? PyLong_FromLongLong(mapsql_stmt_changes(self->stmt)) : NULL;
}

static PyMethodDef StatementMethods[] = {
    {"bind", (PyCFunction)StatementBind, METH_VARARGS, "bind(index, value): binds a parameter."},
    {"clear_bindings", (PyCFunction)StatementClearBindings, METH_NOARGS,
     "Sets every parameter to NULL."},
    {"reset", (PyCFunction)StatementReset, METH_NOARGS, "Makes it ready to run again."},
    {"step", (PyCFunction)StatementStep, METH_NOARGS, "The next row as a tuple, or None."},
    {"add_batch", (PyCFunction)StatementAddBatch, METH_NOARGS,
     "Adds the values bound now to the batch, as one more row."},
    {"run_batch", (PyCFunction)StatementRunBatch, METH_NOARGS,
     "Runs the statement for every row of the batch, as one statement; the rows changed."},
    {"columns", (PyCFunction)StatementColumns, METH_NOARGS, "[(name, type), ...]."},
    {"close", (PyCFunction)StatementClose, METH_NOARGS, "Frees the statement."},
    {NULL, NULL, 0, NULL},
};

static PyGetSetDef StatementGetSet[] = {
    {"parameter_count", (getter)StatementParameterCount, NULL, "The largest parameter number.",
     NULL},
    {"parameter_names", (getter)StatementParameterNames, NULL,
     "Each parameter's name (\":name\"), or None for a positional one.", NULL},
    {"changes", (getter)StatementChanges, NULL,
     "Rows the statement changed, or -1 if it isn't an INSERT, UPDATE or DELETE.", NULL},
    {NULL, NULL, NULL, NULL, NULL},
};

static PyTypeObject StatementType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "mapsql._mapsql.Statement",
    .tp_basicsize = sizeof(Statement),
    .tp_dealloc = (destructor)StatementDealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "A prepared statement, from Connection.prepare().",
    .tp_methods = StatementMethods,
    .tp_getset = StatementGetSet,
};

/* ----- The module -------------------------------------------------------------------------- */

static PyObject *ModuleOpen(PyObject *module, PyObject *args)
{
    (void)module;
    const char *uri;
    const char *password = NULL;
    mapsql_db *db = NULL;
    int code;
    if (!PyArg_ParseTuple(args, "s|z", &uri, &password))
    {
        return NULL;
    }
    Py_BEGIN_ALLOW_THREADS
    code = mapsql_open(uri, password, &db);
    Py_END_ALLOW_THREADS
    if (code != MAPSQL_OK)
    {
        PyObject *error = db != NULL ? RaiseFromDb(db, code) : Raise(code, "out of memory", -1);
        mapsql_close(db);
        return error;
    }
    Connection *connection = PyObject_New(Connection, &ConnectionType);
    if (connection == NULL)
    {
        mapsql_close(db);
        return NULL;
    }
    connection->db = db;
    return (PyObject *)connection;
}

static PyObject *ModuleSetErrorClasses(PyObject *module, PyObject *args)
{
    (void)module;
    PyObject *classes;
    if (!PyArg_ParseTuple(args, "O!", &PyDict_Type, &classes))
    {
        return NULL;
    }
    Py_XSETREF(error_classes, Py_NewRef(classes));
    Py_RETURN_NONE;
}

static PyObject *ModuleVersion(PyObject *module, PyObject *unused)
{
    (void)module;
    (void)unused;
    return PyUnicode_FromString(mapsql_version());
}

static PyMethodDef ModuleMethods[] = {
    {"open", ModuleOpen, METH_VARARGS, "open(uri, password=None): a Connection."},
    {"set_error_classes", ModuleSetErrorClasses, METH_VARARGS,
     "Sets the exception class raised for each result code."},
    {"version", ModuleVersion, METH_NOARGS, "MapSQL's version."},
    {NULL, NULL, 0, NULL},
};

static struct PyModuleDef Module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "mapsql._mapsql",
    .m_doc = "The C half of MapSQL's Python binding; use the mapsql package.",
    .m_size = -1,
    .m_methods = ModuleMethods,
};

static PyObject *Attribute(const char *module_name, const char *first, const char *second)
{
    PyObject *module = PyImport_ImportModule(module_name);
    PyObject *object = module == NULL ? NULL : PyObject_GetAttrString(module, first);
    Py_XDECREF(module);
    if (object != NULL && second != NULL)
    {
        PyObject *inner = PyObject_GetAttrString(object, second);
        Py_DECREF(object);
        object = inner;
    }
    return object;
}

PyMODINIT_FUNC PyInit__mapsql(void)
{
    PyDateTime_IMPORT;
    if (PyDateTimeAPI == NULL || PyType_Ready(&ConnectionType) < 0 ||
        PyType_Ready(&StatementType) < 0)
    {
        return NULL;
    }
    decimal_type = Attribute("decimal", "Decimal", NULL);
    date_from_text = Attribute("datetime", "date", "fromisoformat");
    time_from_text = Attribute("datetime", "time", "fromisoformat");
    datetime_from_text = Attribute("datetime", "datetime", "fromisoformat");
    if (decimal_type == NULL || date_from_text == NULL || time_from_text == NULL ||
        datetime_from_text == NULL)
    {
        return NULL;
    }
    PyObject *module = PyModule_Create(&Module);
    if (module == NULL)
    {
        return NULL;
    }
    if (PyModule_AddObjectRef(module, "Connection", (PyObject *)&ConnectionType) < 0 ||
        PyModule_AddObjectRef(module, "Statement", (PyObject *)&StatementType) < 0)
    {
        Py_DECREF(module);
        return NULL;
    }
    return module;
}
