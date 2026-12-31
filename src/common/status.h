#pragma once

#include "common/source_text.h"

#include <cassert>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace mapsql
{

// What kind of failure a Status reports. The numeric values become part of the C API in Part 6;
// until then they may change.
enum class ErrorCode : std::uint8_t
{
    kOk = 0,

    // The statement is wrong: changing the SQL fixes it.
    kSyntaxError = 1,   // the text does not match the grammar
    kNotFound = 2,      // no table, column, function, database or user has that name
    kAlreadyExists = 3, // something with that name already exists
    kTypeError = 4,     // a value or expression has the wrong type

    // The data does not allow the operation.
    kDataError = 5,           // e.g. division by zero, numeric overflow, a failed cast
    kConstraintViolation = 6, // NOT NULL, UNIQUE, CHECK or FOREIGN KEY

    // The environment failed or refused.
    kIoError = 7,           // reading or writing a file or socket failed
    kCorruption = 8,        // stored data is damaged, e.g. a checksum mismatch
    kBusy = 9,              // another connection holds a conflicting lock
    kPermissionDenied = 10, // the user lacks a required privilege

    // The caller or MapSQL itself is at fault.
    kInvalidArgument = 11, // an API was called with bad arguments
    kNotSupported = 12,    // valid, but not implemented
    kInternal = 13,        // a bug in MapSQL

    // A limit was reached, e.g. every buffer frame is pinned or the file has the most pages it
    // can address.
    kResourceExhausted = 14,

    // A script said so: RAISE.
    kRaised = 15,

    // The statement was stopped before it finished: mapsql_interrupt, or its time limit.
    kInterrupted = 16,
};

// The code's name, e.g. "SyntaxError": "OK" for kOk and "Unknown" for values outside the enum.
std::string_view ErrorCodeName(ErrorCode code) noexcept;

std::ostream &operator<<(std::ostream &out, ErrorCode code);

// kCorruption, "the database file is damaged: " + what.
class Status;
Status DamagedFile(const std::string &what);

// The outcome of an operation that can fail: OK, or an error code with a message.
// [[nodiscard]] makes the compiler flag every Status that is ignored.
//
// It is one pointer: null when OK, otherwise to the error's code, message and place. Nearly every
// function returns one, nearly always OK, so an OK status is as cheap to make, move and test as a
// pointer (an error, rare by comparison, costs an allocation). Result<T> holds one beside its T.
// The pointer is a plain one, freed out of line: with a std::unique_ptr, GCC 14 calls its
// destructor (and Result's) out of line too, for every OK status on the hottest paths.
class [[nodiscard]] Status
{
public:
    // An OK status.
    Status() noexcept = default;

    // A failed status. `code` must not be ErrorCode::kOk.
    Status(ErrorCode code, std::string message);

    Status(const Status &other) : error_(other.error_ ? Copy(*other.error_) : nullptr) {}
    Status &operator=(const Status &other)
    {
        if (this != &other)
        {
            *this = Status(other);
        }
        return *this;
    }
    Status(Status &&other) noexcept : error_(std::exchange(other.error_, nullptr)) {}
    Status &operator=(Status &&other) noexcept
    {
        Error *old = std::exchange(error_, std::exchange(other.error_, nullptr));
        if (old != nullptr) [[unlikely]]
        {
            Free(old);
        }
        return *this;
    }
    ~Status()
    {
        if (error_ != nullptr) [[unlikely]]
        {
            Free(error_);
        }
    }

    static Status Ok() noexcept { return Status(); }

    bool IsOk() const noexcept { return error_ == nullptr; }
    ErrorCode Code() const noexcept { return error_ ? error_->code : ErrorCode::kOk; }
    // Empty for an OK status.
    const std::string &Message() const noexcept { return error_ ? error_->message : NoMessage(); }

    // "OK", or the code's name and the message, e.g. "SyntaxError: unexpected ')'".
    std::string ToString() const;

    // The place in the statement's text that the error is about, when it is about one place: a
    // name that doesn't exist, an operand of the wrong type. The shell underlines it.
    const std::optional<SourceSpan> &Span() const noexcept
    {
        return error_ ? error_->span : NoSpan();
    }
    // This status pointing at `span`, unless it already points somewhere (the innermost place
    // is the most precise). An OK status stays as it is.
    Status WithSpan(SourceSpan span) const &;
    Status WithSpan(SourceSpan span) &&;

    bool operator==(const Status &other) const noexcept
    {
        return error_ == nullptr || other.error_ == nullptr ? error_ == other.error_
                                                            : *error_ == *other.error_;
    }

private:
    struct Error
    {
        ErrorCode code;
        std::string message;
        std::optional<SourceSpan> span;
        bool operator==(const Error &) const = default;
    };
    static const std::string &NoMessage() noexcept;
    static const std::optional<SourceSpan> &NoSpan() noexcept;
    static Error *Copy(const Error &error);
    static void Free(Error *error) noexcept;

    Error *error_ = nullptr; // owned
};

std::ostream &operator<<(std::ostream &out, const Status &status);

namespace internal
{
// A shared OK status, so Result<T>::GetStatus() can return a reference.
const Status &OkStatus() noexcept;
} // namespace internal

// Either a value of type T or an error Status. Operations that produce no value return Status.
template <typename T>
class [[nodiscard]] Result
{
    static_assert(!std::is_same_v<std::remove_cv_t<T>, Status>, "use Status, not Result<Status>");
    static_assert(!std::is_reference_v<T>, "a Result cannot hold a reference; use a pointer");

public:
    // A successful result. Implicit, so a function returning Result<T> can `return value;`.
    template <typename U = T>
        requires(std::is_convertible_v<U &&, T> &&
                 !std::is_same_v<std::remove_cvref_t<U>, Result> &&
                 !std::is_same_v<std::remove_cvref_t<U>, Status>)
    Result(U &&value) : storage_(std::in_place_index<0>, std::forward<U>(value))
    {
    }

    // A failed result. Implicit, so a function returning Result<T> can `return status;`.
    // `status` must not be OK.
    Result(Status status) : storage_(std::in_place_index<1>, std::move(status))
    {
        assert(!std::get<1>(storage_).IsOk() && "a Result cannot hold an OK Status");
    }

    bool IsOk() const noexcept { return storage_.index() == 0; }

    // The error, or an OK status if this holds a value.
    const Status &GetStatus() const & noexcept
    {
        const Status *error = std::get_if<1>(&storage_);
        return error != nullptr ? *error : internal::OkStatus();
    }
    Status GetStatus() && noexcept
    {
        Status *error = std::get_if<1>(&storage_);
        return error != nullptr ? std::move(*error) : Status();
    }

    // The value. Only call these when IsOk(): debug builds assert, release builds throw
    // std::bad_variant_access.
    T &Value() &
    {
        assert(IsOk() && "Value() called on a Result that holds an error");
        return std::get<0>(storage_);
    }
    const T &Value() const &
    {
        assert(IsOk() && "Value() called on a Result that holds an error");
        return std::get<0>(storage_);
    }
    T &&Value() &&
    {
        assert(IsOk() && "Value() called on a Result that holds an error");
        return std::get<0>(std::move(storage_));
    }

    T &operator*() & { return Value(); }
    const T &operator*() const & { return Value(); }
    T &&operator*() && { return std::move(*this).Value(); }
    T *operator->() { return std::addressof(Value()); }
    const T *operator->() const { return std::addressof(Value()); }

    // The value, or `fallback` if this holds an error.
    template <typename U>
    T ValueOr(U &&fallback) const &
    {
        return IsOk() ? std::get<0>(storage_) : static_cast<T>(std::forward<U>(fallback));
    }
    template <typename U>
    T ValueOr(U &&fallback) &&
    {
        return IsOk() ? std::get<0>(std::move(storage_))
                      : static_cast<T>(std::forward<U>(fallback));
    }

private:
    std::variant<T, Status> storage_;
};

} // namespace mapsql

// Returns from the enclosing function if `expr` (a Status) is not OK.
#define MAPSQL_RETURN_IF_ERROR(expr)                                                               \
    do                                                                                             \
    {                                                                                              \
        ::mapsql::Status mapsql_status_ = (expr);                                                  \
        if (!mapsql_status_.IsOk())                                                                \
        {                                                                                          \
            return mapsql_status_;                                                                 \
        }                                                                                          \
    } while (false)

// Evaluates `rexpr` (a Result<T>). On error, returns its Status from the enclosing function;
// otherwise moves the value into `lhs`, which may declare a variable (`auto value`).
// Use it at most once per line.
#define MAPSQL_ASSIGN_OR_RETURN(lhs, rexpr)                                                        \
    MAPSQL_ASSIGN_OR_RETURN_IMPL_(MAPSQL_CONCAT_(mapsql_result_, __LINE__), lhs, rexpr)

#define MAPSQL_ASSIGN_OR_RETURN_IMPL_(result, lhs, rexpr)                                          \
    auto result = (rexpr);                                                                         \
    if (!result.IsOk())                                                                            \
    {                                                                                              \
        return std::move(result).GetStatus();                                                      \
    }                                                                                              \
    lhs = std::move(result).Value()

#define MAPSQL_CONCAT_(a, b) MAPSQL_CONCAT_IMPL_(a, b)
#define MAPSQL_CONCAT_IMPL_(a, b) a##b
