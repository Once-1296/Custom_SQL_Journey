//! Raw bindings to MapSQL's C API, declared by hand from `include/mapsql.h` (which is the
//! reference for what each function does). Use the `mapsql` crate for a safe API.
#![allow(non_camel_case_types)]

use std::os::raw::{c_char, c_double, c_int, c_void};

/// A connection.
#[repr(C)]
pub struct mapsql_db {
    _private: [u8; 0],
}

/// A prepared statement.
#[repr(C)]
pub struct mapsql_stmt {
    _private: [u8; 0],
}

/// A server running in the process.
#[repr(C)]
pub struct mapsql_server {
    _private: [u8; 0],
}

pub const MAPSQL_OK: c_int = 0;
pub const MAPSQL_SYNTAX_ERROR: c_int = 1;
pub const MAPSQL_NOT_FOUND: c_int = 2;
pub const MAPSQL_ALREADY_EXISTS: c_int = 3;
pub const MAPSQL_TYPE_ERROR: c_int = 4;
pub const MAPSQL_DATA_ERROR: c_int = 5;
pub const MAPSQL_CONSTRAINT_VIOLATION: c_int = 6;
pub const MAPSQL_IO_ERROR: c_int = 7;
pub const MAPSQL_CORRUPTION: c_int = 8;
pub const MAPSQL_BUSY: c_int = 9;
pub const MAPSQL_PERMISSION_DENIED: c_int = 10;
pub const MAPSQL_INVALID_ARGUMENT: c_int = 11;
pub const MAPSQL_NOT_SUPPORTED: c_int = 12;
pub const MAPSQL_INTERNAL: c_int = 13;
pub const MAPSQL_RESOURCE_EXHAUSTED: c_int = 14;
pub const MAPSQL_RAISED: c_int = 15;
pub const MAPSQL_INTERRUPTED: c_int = 16;
pub const MAPSQL_ROW: c_int = 100;
pub const MAPSQL_DONE: c_int = 101;

pub const MAPSQL_TYPE_NULL: c_int = 0;
pub const MAPSQL_TYPE_BOOLEAN: c_int = 1;
pub const MAPSQL_TYPE_SMALLINT: c_int = 2;
pub const MAPSQL_TYPE_INTEGER: c_int = 3;
pub const MAPSQL_TYPE_BIGINT: c_int = 4;
pub const MAPSQL_TYPE_REAL: c_int = 5;
pub const MAPSQL_TYPE_DOUBLE: c_int = 6;
pub const MAPSQL_TYPE_DECIMAL: c_int = 7;
pub const MAPSQL_TYPE_TEXT: c_int = 8;
pub const MAPSQL_TYPE_VARCHAR: c_int = 9;
pub const MAPSQL_TYPE_BLOB: c_int = 10;
pub const MAPSQL_TYPE_DATE: c_int = 11;
pub const MAPSQL_TYPE_TIME: c_int = 12;
pub const MAPSQL_TYPE_TIMESTAMP: c_int = 13;

extern "C" {
    pub fn mapsql_version() -> *const c_char;
    pub fn mapsql_errstr(code: c_int) -> *const c_char;
    pub fn mapsql_open(
        uri: *const c_char,
        password: *const c_char,
        db: *mut *mut mapsql_db,
    ) -> c_int;
    pub fn mapsql_close(db: *mut mapsql_db) -> c_int;
    pub fn mapsql_exec(db: *mut mapsql_db, sql: *const c_char) -> c_int;
    pub fn mapsql_prepare(
        db: *mut mapsql_db,
        sql: *const c_char,
        stmt: *mut *mut mapsql_stmt,
    ) -> c_int;
    pub fn mapsql_finalize(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_bind_parameter_count(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_bind_parameter_index(stmt: *mut mapsql_stmt, name: *const c_char) -> c_int;
    pub fn mapsql_bind_parameter_name(stmt: *mut mapsql_stmt, index: c_int) -> *const c_char;
    pub fn mapsql_bind_null(stmt: *mut mapsql_stmt, index: c_int) -> c_int;
    pub fn mapsql_bind_bool(stmt: *mut mapsql_stmt, index: c_int, value: c_int) -> c_int;
    pub fn mapsql_bind_int64(stmt: *mut mapsql_stmt, index: c_int, value: i64) -> c_int;
    pub fn mapsql_bind_double(stmt: *mut mapsql_stmt, index: c_int, value: c_double) -> c_int;
    pub fn mapsql_bind_text(
        stmt: *mut mapsql_stmt,
        index: c_int,
        text: *const c_char,
        length: c_int,
    ) -> c_int;
    pub fn mapsql_bind_blob(
        stmt: *mut mapsql_stmt,
        index: c_int,
        bytes: *const c_void,
        length: c_int,
    ) -> c_int;
    pub fn mapsql_bind_typed(
        stmt: *mut mapsql_stmt,
        index: c_int,
        kind: c_int,
        text: *const c_char,
        length: c_int,
    ) -> c_int;
    pub fn mapsql_clear_bindings(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_step(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_stmt_changes(stmt: *mut mapsql_stmt) -> i64;
    pub fn mapsql_reset(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_add_batch(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_run_batch(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_column_count(stmt: *mut mapsql_stmt) -> c_int;
    pub fn mapsql_column_name(stmt: *mut mapsql_stmt, column: c_int) -> *const c_char;
    pub fn mapsql_column_type(stmt: *mut mapsql_stmt, column: c_int) -> c_int;
    pub fn mapsql_column_decltype(stmt: *mut mapsql_stmt, column: c_int) -> *const c_char;
    pub fn mapsql_column_is_null(stmt: *mut mapsql_stmt, column: c_int) -> c_int;
    pub fn mapsql_column_int64(stmt: *mut mapsql_stmt, column: c_int) -> i64;
    pub fn mapsql_column_double(stmt: *mut mapsql_stmt, column: c_int) -> c_double;
    pub fn mapsql_column_text(stmt: *mut mapsql_stmt, column: c_int) -> *const c_char;
    pub fn mapsql_column_blob(stmt: *mut mapsql_stmt, column: c_int) -> *const c_void;
    pub fn mapsql_column_bytes(stmt: *mut mapsql_stmt, column: c_int) -> c_int;
    pub fn mapsql_changes(db: *mut mapsql_db) -> i64;
    pub fn mapsql_in_transaction(db: *mut mapsql_db) -> c_int;
    pub fn mapsql_errcode(db: *mut mapsql_db) -> c_int;
    pub fn mapsql_errmsg(db: *mut mapsql_db) -> *const c_char;
    pub fn mapsql_error_offset(db: *mut mapsql_db) -> c_int;
    pub fn mapsql_server_start(
        uri: *const c_char,
        address: *const c_char,
        port: c_int,
        server: *mut *mut mapsql_server,
    ) -> c_int;
    pub fn mapsql_server_port(server: *mut mapsql_server) -> c_int;
    pub fn mapsql_server_errmsg(server: *mut mapsql_server) -> *const c_char;
    pub fn mapsql_server_stop(server: *mut mapsql_server) -> c_int;
}
