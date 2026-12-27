//! MapSQL for Rust: a safe API over the C API (the `mapsql-sys` crate).
//!
//! ```no_run
//! use mapsql::{params, Connection, Value};
//!
//! let db = Connection::open("file:shop.db")?;
//! db.exec("CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))")?;
//! db.prepare("INSERT INTO items VALUES (?, ?)")?
//!     .execute(params![1, Value::Decimal("19.90".into())])?;
//! let mut statement = db.prepare("SELECT id, price FROM items")?;
//! for row in statement.query(params![])? {
//!     let row = row?;
//!     println!("{} {}", row.get::<i64>(0)?, row.get::<String>(1)?);
//! }
//! # Ok::<(), mapsql::Error>(())
//! ```
//!
//! Rust has no standard decimal or date types, so DECIMAL, DATE, TIME and TIMESTAMP values are
//! their exact text, tagged by the [`Value`] variant. See docs/reference/bindings.md.

use std::ffi::{CStr, CString};
use std::fmt;
use std::os::raw::{c_char, c_int};
use std::ptr::{self, NonNull};
use std::rc::Rc;

use mapsql_sys as sys;

/// MapSQL's version.
pub fn version() -> &'static str {
    // SAFETY: mapsql_version returns a static NUL-terminated string.
    unsafe { CStr::from_ptr(sys::mapsql_version()) }
        .to_str()
        .unwrap_or("")
}

// ----- Errors --------------------------------------------------------------------------------

/// Every error MapSQL reports.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Error {
    /// The C API's result code.
    pub code: i32,
    /// Its name: "ConstraintViolation", "SyntaxError", ...
    pub code_name: String,
    pub message: String,
    /// The byte offset in the statement the error is about, or -1.
    pub offset: i32,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

fn code_name(code: c_int) -> String {
    // SAFETY: mapsql_errstr returns a static string for any code.
    unsafe { text(sys::mapsql_errstr(code)) }.unwrap_or_default()
}

impl Error {
    fn misuse(message: impl Into<String>) -> Error {
        Error {
            code: sys::MAPSQL_INVALID_ARGUMENT,
            code_name: code_name(sys::MAPSQL_INVALID_ARGUMENT),
            message: message.into(),
            offset: -1,
        }
    }

    /// A value too long for the C API, which takes lengths as `int`: refused rather than cut.
    fn too_long() -> Error {
        Error {
            code: sys::MAPSQL_DATA_ERROR,
            code_name: code_name(sys::MAPSQL_DATA_ERROR),
            message: "a value longer than 2147483647 bytes can't be bound".to_string(),
            offset: -1,
        }
    }

    /// The connection's last error, for `code`.
    unsafe fn from_db(db: *mut sys::mapsql_db, code: c_int) -> Error {
        Error {
            code,
            code_name: code_name(code),
            message: text(sys::mapsql_errmsg(db)).unwrap_or_default(),
            offset: sys::mapsql_error_offset(db),
        }
    }
}

/// A C string the C API returned, copied; None for NULL.
unsafe fn text(pointer: *const c_char) -> Option<String> {
    if pointer.is_null() {
        None
    } else {
        Some(CStr::from_ptr(pointer).to_string_lossy().into_owned())
    }
}

fn c_string(text: &str) -> Result<CString> {
    CString::new(text).map_err(|_| Error::misuse("the text holds a NUL byte"))
}

// ----- Values --------------------------------------------------------------------------------

/// A MapSQL value. Decimal, Date, Time and Timestamp hold their exact text: "19.90",
/// "2026-12-24", "07:05:00", "2026-12-24 18:30:00".
#[derive(Clone, Debug, PartialEq)]
pub enum Value {
    Null,
    Bool(bool),
    Int(i64),
    Double(f64),
    Decimal(String),
    Text(String),
    Blob(Vec<u8>),
    Date(String),
    Time(String),
    Timestamp(String),
}

impl From<bool> for Value {
    fn from(value: bool) -> Value {
        Value::Bool(value)
    }
}

macro_rules! integer_values {
    ($($t:ty),*) => {$(
        impl From<$t> for Value {
            fn from(value: $t) -> Value {
                Value::Int(i64::from(value))
            }
        }
    )*};
}
integer_values!(i8, i16, i32, i64, u8, u16, u32);

impl From<f64> for Value {
    fn from(value: f64) -> Value {
        Value::Double(value)
    }
}

impl From<f32> for Value {
    fn from(value: f32) -> Value {
        Value::Double(f64::from(value))
    }
}

impl From<&str> for Value {
    fn from(value: &str) -> Value {
        Value::Text(value.to_owned())
    }
}

impl From<String> for Value {
    fn from(value: String) -> Value {
        Value::Text(value)
    }
}

impl From<&[u8]> for Value {
    fn from(value: &[u8]) -> Value {
        Value::Blob(value.to_vec())
    }
}

impl From<Vec<u8>> for Value {
    fn from(value: Vec<u8>) -> Value {
        Value::Blob(value)
    }
}

impl<T: Into<Value>> From<Option<T>> for Value {
    fn from(value: Option<T>) -> Value {
        value.map_or(Value::Null, Into::into)
    }
}

/// Parameter values, in order: `params![1, "Ada", Value::Decimal("19.99".into())]`.
#[macro_export]
macro_rules! params {
    () => { &[] as &[$crate::Value] };
    ($($value:expr),+ $(,)?) => { &[$($crate::Value::from($value)),+] as &[$crate::Value] };
}

/// Reading a column as a Rust type: [`Row::get`].
pub trait FromValue: Sized {
    fn from_value(value: &Value) -> Result<Self>;
}

fn wrong_type(value: &Value, wanted: &str) -> Error {
    Error::misuse(format!("can't read {value:?} as {wanted}"))
}

impl FromValue for Value {
    fn from_value(value: &Value) -> Result<Value> {
        Ok(value.clone())
    }
}

impl FromValue for i64 {
    fn from_value(value: &Value) -> Result<i64> {
        match value {
            Value::Int(n) => Ok(*n),
            Value::Bool(b) => Ok(i64::from(*b)),
            _ => Err(wrong_type(value, "an i64")),
        }
    }
}

impl FromValue for f64 {
    fn from_value(value: &Value) -> Result<f64> {
        match value {
            Value::Double(x) => Ok(*x),
            Value::Int(n) => Ok(*n as f64),
            _ => Err(wrong_type(value, "an f64")),
        }
    }
}

impl FromValue for bool {
    fn from_value(value: &Value) -> Result<bool> {
        match value {
            Value::Bool(b) => Ok(*b),
            _ => Err(wrong_type(value, "a bool")),
        }
    }
}

/// Text, and the exact text of decimals and dates.
impl FromValue for String {
    fn from_value(value: &Value) -> Result<String> {
        match value {
            Value::Text(s)
            | Value::Decimal(s)
            | Value::Date(s)
            | Value::Time(s)
            | Value::Timestamp(s) => Ok(s.clone()),
            _ => Err(wrong_type(value, "a String")),
        }
    }
}

impl FromValue for Vec<u8> {
    fn from_value(value: &Value) -> Result<Vec<u8>> {
        match value {
            Value::Blob(bytes) => Ok(bytes.clone()),
            _ => Err(wrong_type(value, "bytes")),
        }
    }
}

/// None for NULL.
impl<T: FromValue> FromValue for Option<T> {
    fn from_value(value: &Value) -> Result<Option<T>> {
        match value {
            Value::Null => Ok(None),
            other => T::from_value(other).map(Some),
        }
    }
}

// ----- Connections ---------------------------------------------------------------------------

/// A connection. It may move between threads, but is used by one at a time (it isn't Sync).
pub struct Connection {
    db: NonNull<sys::mapsql_db>,
}

// SAFETY: the C API lets a connection be used from any thread, one thread at a time. It isn't
// Sync (its NonNull field sees to that), so Rust allows no more.
unsafe impl Send for Connection {}

impl Connection {
    /// Opens file:PATH, PATH or :memory:.
    pub fn open(uri: &str) -> Result<Connection> {
        Connection::open_with_password(uri, None)
    }

    /// Opens any URI, including mapsql://USER@HOST[:PORT] with its password.
    pub fn open_with_password(uri: &str, password: Option<&str>) -> Result<Connection> {
        let uri = c_string(uri)?;
        let password = password.map(c_string).transpose()?;
        let mut db = ptr::null_mut();
        // SAFETY: valid strings; the C API sets db even when it fails.
        unsafe {
            let code = sys::mapsql_open(
                uri.as_ptr(),
                password.as_ref().map_or(ptr::null(), |p| p.as_ptr()),
                &mut db,
            );
            if code != sys::MAPSQL_OK {
                let error = if db.is_null() {
                    Error {
                        code,
                        code_name: code_name(code),
                        message: "out of memory".into(),
                        offset: -1,
                    }
                } else {
                    Error::from_db(db, code)
                };
                sys::mapsql_close(db);
                return Err(error);
            }
        }
        NonNull::new(db)
            .map(|db| Connection { db })
            .ok_or_else(|| Error::misuse("mapsql_open returned no connection"))
    }

    fn check(&self, code: c_int) -> Result<c_int> {
        if code == sys::MAPSQL_OK || code == sys::MAPSQL_ROW || code == sys::MAPSQL_DONE {
            Ok(code)
        } else {
            // SAFETY: the connection is open for as long as self lives.
            Err(unsafe { Error::from_db(self.db.as_ptr(), code) })
        }
    }

    /// Runs every statement of a script.
    pub fn exec(&self, sql: &str) -> Result<()> {
        let sql = c_string(sql)?;
        // SAFETY: an open connection and a valid string.
        self.check(unsafe { sys::mapsql_exec(self.db.as_ptr(), sql.as_ptr()) })?;
        Ok(())
    }

    /// Prepares one statement, which can't outlive the connection.
    pub fn prepare(&self, sql: &str) -> Result<Statement<'_>> {
        let sql = c_string(sql)?;
        let mut stmt = ptr::null_mut();
        // SAFETY: as above; stmt is set on success.
        self.check(unsafe { sys::mapsql_prepare(self.db.as_ptr(), sql.as_ptr(), &mut stmt) })?;
        let stmt = NonNull::new(stmt).ok_or_else(|| Error::misuse("no statement"))?;
        Ok(Statement {
            connection: self,
            stmt,
            columns: Rc::new(Vec::new()),
        })
    }

    /// Rows changed by the last INSERT, UPDATE or DELETE.
    pub fn changes(&self) -> i64 {
        // SAFETY: an open connection.
        unsafe { sys::mapsql_changes(self.db.as_ptr()) }
    }

    /// Whether a BEGIN waits for its COMMIT or ROLLBACK.
    pub fn in_transaction(&self) -> bool {
        // SAFETY: an open connection.
        unsafe { sys::mapsql_in_transaction(self.db.as_ptr()) != 0 }
    }

    /// Starts a transaction, which rolls back when the guard is dropped unless committed:
    ///
    /// ```no_run
    /// # let db = mapsql::Connection::open(":memory:")?;
    /// let tx = db.transaction()?;
    /// db.exec("UPDATE accounts SET balance = balance - 10 WHERE id = 1")?;
    /// tx.commit()?;
    /// # Ok::<(), mapsql::Error>(())
    /// ```
    pub fn transaction(&self) -> Result<Transaction<'_>> {
        self.exec("BEGIN")?;
        Ok(Transaction {
            connection: self,
            done: false,
        })
    }
}

/// A transaction in progress (Connection::transaction): COMMIT with commit(), ROLLBACK with
/// rollback() or by dropping it.
pub struct Transaction<'c> {
    connection: &'c Connection,
    done: bool,
}

impl Transaction<'_> {
    pub fn commit(mut self) -> Result<()> {
        self.done = true;
        self.connection.exec("COMMIT")
    }

    pub fn rollback(mut self) -> Result<()> {
        self.done = true;
        self.connection.exec("ROLLBACK")
    }
}

impl Drop for Transaction<'_> {
    fn drop(&mut self) {
        if !self.done && self.connection.in_transaction() {
            let _ = self.connection.exec("ROLLBACK"); // a drop can't fail
        }
    }
}

impl Drop for Connection {
    fn drop(&mut self) {
        // SAFETY: statements borrow the connection, so none is left.
        unsafe { sys::mapsql_close(self.db.as_ptr()) };
    }
}

// ----- Statements ----------------------------------------------------------------------------

/// A prepared statement, borrowing its connection.
pub struct Statement<'c> {
    connection: &'c Connection,
    stmt: NonNull<sys::mapsql_stmt>,
    columns: Rc<Vec<String>>,
}

impl<'c> Statement<'c> {
    fn raw(&self) -> *mut sys::mapsql_stmt {
        self.stmt.as_ptr()
    }

    /// The largest parameter number.
    pub fn parameter_count(&self) -> usize {
        // SAFETY: a live statement.
        unsafe { sys::mapsql_bind_parameter_count(self.raw()) as usize }
    }

    /// The number of ":name", if the statement has it.
    pub fn parameter_index(&self, name: &str) -> Option<usize> {
        let name = c_string(name).ok()?;
        // SAFETY: a live statement and a valid string.
        match unsafe { sys::mapsql_bind_parameter_index(self.raw(), name.as_ptr()) } {
            0 => None,
            index => Some(index as usize),
        }
    }

    /// Binds parameter `index` (from 1).
    pub fn bind(&mut self, index: usize, value: impl Into<Value>) -> Result<&mut Self> {
        let index = c_int::try_from(index).map_err(|_| Error::misuse("no such parameter"))?;
        let stmt = self.raw();
        let value = value.into();
        // The C API takes lengths as int; a longer one would wrap around and be misread.
        let length = match &value {
            Value::Text(s)
            | Value::Decimal(s)
            | Value::Date(s)
            | Value::Time(s)
            | Value::Timestamp(s) => s.len(),
            Value::Blob(b) => b.len(),
            _ => 0,
        };
        let length = c_int::try_from(length).map_err(|_| Error::too_long())?;
        let typed = |kind: c_int, text: &str| -> c_int {
            // SAFETY: the pointer and length describe `text`.
            unsafe { sys::mapsql_bind_typed(stmt, index, kind, text.as_ptr().cast(), length) }
        };
        // SAFETY: a live statement; each pointer and length describe the value.
        let code = unsafe {
            match value {
                Value::Null => sys::mapsql_bind_null(stmt, index),
                Value::Bool(b) => sys::mapsql_bind_bool(stmt, index, c_int::from(b)),
                Value::Int(n) => sys::mapsql_bind_int64(stmt, index, n),
                Value::Double(x) => sys::mapsql_bind_double(stmt, index, x),
                Value::Text(s) => sys::mapsql_bind_text(stmt, index, s.as_ptr().cast(), length),
                Value::Blob(b) => sys::mapsql_bind_blob(stmt, index, b.as_ptr().cast(), length),
                Value::Decimal(s) => typed(sys::MAPSQL_TYPE_DECIMAL, &s),
                Value::Date(s) => typed(sys::MAPSQL_TYPE_DATE, &s),
                Value::Time(s) => typed(sys::MAPSQL_TYPE_TIME, &s),
                Value::Timestamp(s) => typed(sys::MAPSQL_TYPE_TIMESTAMP, &s),
            }
        };
        self.connection.check(code)?;
        Ok(self)
    }

    /// Binds ":name".
    pub fn bind_name(&mut self, name: &str, value: impl Into<Value>) -> Result<&mut Self> {
        let index = self
            .parameter_index(name)
            .ok_or_else(|| Error::misuse(format!("the statement has no parameter {name}")))?;
        self.bind(index, value)
    }

    /// Binds every parameter in order; there must be as many values as parameters.
    pub fn bind_all(&mut self, values: &[Value]) -> Result<&mut Self> {
        let count = self.parameter_count();
        if values.len() != count {
            return Err(Error::misuse(format!(
                "the statement has {count} parameters, but {} values were given",
                values.len()
            )));
        }
        for (i, value) in values.iter().enumerate() {
            self.bind(i + 1, value.clone())?;
        }
        Ok(self)
    }

    // Resets, binds `values` (or, when there are none, keeps what bind() set), and runs the
    // statement, returning the first step's code.
    fn start(&mut self, values: &[Value]) -> Result<c_int> {
        // SAFETY: a live statement.
        unsafe { sys::mapsql_reset(self.raw()) };
        if !values.is_empty() || self.parameter_count() == 0 {
            // SAFETY: as above.
            unsafe { sys::mapsql_clear_bindings(self.raw()) };
            self.bind_all(values)?;
        }
        // SAFETY: as above.
        let code = self
            .connection
            .check(unsafe { sys::mapsql_step(self.raw()) })?;
        // SAFETY: as above; the names are copied.
        let count = unsafe { sys::mapsql_column_count(self.raw()) };
        self.columns = Rc::new(
            (0..count)
                .map(|i| {
                    unsafe { text(sys::mapsql_column_name(self.raw(), i)) }.unwrap_or_default()
                })
                .collect(),
        );
        Ok(code)
    }

    /// Runs it with `values` (or, with no values, with what bind() set), returning the rows it
    /// changed, or -1 for a statement that changes none.
    pub fn execute(&mut self, values: &[Value]) -> Result<i64> {
        self.start(values)?;
        // SAFETY: a live statement.
        Ok(unsafe { sys::mapsql_stmt_changes(self.raw()) })
    }

    /// Adds a row to the batch: binds `values` (or, with no values, keeps what bind() set) and
    /// keeps them as one more row, for [`run_batch`](Self::run_batch).
    pub fn add_batch(&mut self, values: &[Value]) -> Result<&mut Self> {
        if !values.is_empty() || self.parameter_count() == 0 {
            // SAFETY: a live statement.
            unsafe { sys::mapsql_clear_bindings(self.raw()) };
            self.bind_all(values)?;
        }
        // SAFETY: as above.
        self.connection
            .check(unsafe { sys::mapsql_add_batch(self.raw()) })?;
        Ok(self)
    }

    /// Runs it once for each row [`add_batch`](Self::add_batch) added, in order, as one
    /// statement: every row, or if one fails none of them (the batch is emptied either way).
    /// Returns the rows changed in all. An `INSERT ... VALUES (?, ...)` takes the whole batch in
    /// one run, much faster than an `execute` per row. Running the statement any other way first
    /// drops the batch.
    pub fn run_batch(&mut self) -> Result<i64> {
        // SAFETY: a live statement.
        self.connection
            .check(unsafe { sys::mapsql_run_batch(self.raw()) })?;
        // SAFETY: as above.
        Ok(unsafe { sys::mapsql_stmt_changes(self.raw()) })
    }

    /// Runs it and returns its rows.
    pub fn query(&mut self, values: &[Value]) -> Result<Rows<'_, 'c>> {
        let first = self.start(values)?;
        Ok(Rows {
            statement: self,
            pending: first == sys::MAPSQL_ROW,
            done: first == sys::MAPSQL_DONE,
        })
    }

    /// The first row, or None.
    pub fn query_row(&mut self, values: &[Value]) -> Result<Option<Row>> {
        self.query(values)?.next().transpose()
    }

    /// The column names (after it has run).
    pub fn column_names(&self) -> &[String] {
        &self.columns
    }

    /// Column `column`'s type as SQL writes it: "DECIMAL(10, 2)".
    pub fn column_type(&self, column: usize) -> Option<String> {
        // SAFETY: a live statement; out of range gives NULL.
        unsafe { text(sys::mapsql_column_decltype(self.raw(), column as c_int)) }
    }

    fn row(&self) -> Row {
        let stmt = self.raw();
        let values = (0..self.columns.len() as c_int)
            // SAFETY: a live statement on a row; the values are copied out.
            .map(|i| unsafe { column_value(stmt, i) })
            .collect();
        Row {
            columns: Rc::clone(&self.columns),
            values,
        }
    }
}

impl Drop for Statement<'_> {
    fn drop(&mut self) {
        // SAFETY: the statement is ours, and the connection is still open (we borrow it).
        unsafe { sys::mapsql_finalize(self.raw()) };
    }
}

unsafe fn column_value(stmt: *mut sys::mapsql_stmt, column: c_int) -> Value {
    if sys::mapsql_column_is_null(stmt, column) != 0 {
        return Value::Null;
    }
    let text = || text(sys::mapsql_column_text(stmt, column)).unwrap_or_default();
    let bytes = || {
        let data = sys::mapsql_column_blob(stmt, column);
        let length = sys::mapsql_column_bytes(stmt, column) as usize;
        if data.is_null() || length == 0 {
            Vec::new()
        } else {
            std::slice::from_raw_parts(data.cast::<u8>(), length).to_vec()
        }
    };
    match sys::mapsql_column_type(stmt, column) {
        sys::MAPSQL_TYPE_BOOLEAN => Value::Bool(sys::mapsql_column_int64(stmt, column) != 0),
        sys::MAPSQL_TYPE_SMALLINT | sys::MAPSQL_TYPE_INTEGER | sys::MAPSQL_TYPE_BIGINT => {
            Value::Int(sys::mapsql_column_int64(stmt, column))
        }
        sys::MAPSQL_TYPE_REAL | sys::MAPSQL_TYPE_DOUBLE => {
            Value::Double(sys::mapsql_column_double(stmt, column))
        }
        sys::MAPSQL_TYPE_DECIMAL => Value::Decimal(text()),
        sys::MAPSQL_TYPE_TEXT | sys::MAPSQL_TYPE_VARCHAR => Value::Text(
            String::from_utf8(bytes())
                .unwrap_or_else(|e| String::from_utf8_lossy(e.as_bytes()).into_owned()),
        ),
        sys::MAPSQL_TYPE_BLOB => Value::Blob(bytes()),
        sys::MAPSQL_TYPE_DATE => Value::Date(text()),
        sys::MAPSQL_TYPE_TIME => Value::Time(text()),
        sys::MAPSQL_TYPE_TIMESTAMP => Value::Timestamp(text()),
        _ => Value::Text(text()),
    }
}

// ----- Rows ----------------------------------------------------------------------------------

/// A statement's rows, as an iterator of `Result<Row>`.
pub struct Rows<'s, 'c> {
    statement: &'s mut Statement<'c>,
    pending: bool, // the first step found a row
    done: bool,
}

impl Iterator for Rows<'_, '_> {
    type Item = Result<Row>;

    fn next(&mut self) -> Option<Result<Row>> {
        if self.done {
            return None;
        }
        if !self.pending {
            // SAFETY: a live statement.
            let code = unsafe { sys::mapsql_step(self.statement.raw()) };
            match self.statement.connection.check(code) {
                Ok(sys::MAPSQL_ROW) => {}
                Ok(_) => {
                    self.done = true;
                    return None;
                }
                Err(error) => {
                    self.done = true;
                    return Some(Err(error));
                }
            }
        }
        self.pending = false;
        Some(Ok(self.statement.row()))
    }
}

/// One row: its values, copied out, and the column names.
#[derive(Clone, Debug, PartialEq)]
pub struct Row {
    columns: Rc<Vec<String>>,
    values: Vec<Value>,
}

impl Row {
    /// Column `column` as T: i64, f64, bool, String (text, or a decimal's or date's exact text),
    /// `Vec<u8>`, `Option<T>` for NULLs, or `Value`.
    pub fn get<T: FromValue>(&self, column: usize) -> Result<T> {
        let value = self
            .values
            .get(column)
            .ok_or_else(|| Error::misuse(format!("the row has no column {column}")))?;
        T::from_value(value)
    }

    /// The column named `name`.
    pub fn get_named<T: FromValue>(&self, name: &str) -> Result<T> {
        let column = self
            .columns
            .iter()
            .position(|c| c == name)
            .ok_or_else(|| Error::misuse(format!("the row has no column {name}")))?;
        self.get(column)
    }

    pub fn values(&self) -> &[Value] {
        &self.values
    }

    pub fn len(&self) -> usize {
        self.values.len()
    }

    pub fn is_empty(&self) -> bool {
        self.values.is_empty()
    }
}
