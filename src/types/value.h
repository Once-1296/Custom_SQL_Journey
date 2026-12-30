#pragma once

#include "common/int128.h"
#include "types/type.h"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <string_view>

namespace mapsql
{

// One value of a LogicalType, or NULL. Values are for single rows and constants; bulk data moves
// through storage pages (and, from Part 4, column vectors).
class Value
{
public:
    // A NULL of the placeholder type.
    Value() noexcept = default;

    static Value Null(LogicalType type) noexcept;
    static Value Boolean(bool value) noexcept;
    static Value SmallInt(std::int16_t value) noexcept;
    static Value Integer(std::int32_t value) noexcept;
    static Value BigInt(std::int64_t value) noexcept;
    static Value Real(float value) noexcept;
    static Value Double(double value) noexcept;
    // `unscaled` is the number times 10^scale: 12.34 as DECIMAL(10, 2) is Decimal(1234, ...).
    // A wide DECIMAL (more than 18 digits) keeps its number as Int128::Encode's bytes.
    static Value Decimal(std::int64_t unscaled, LogicalType type);
    static Value WideDecimal(Int128 unscaled, LogicalType type);
    // `type` is TEXT or VARCHAR(n). The text is UTF-8.
    static Value Text(std::string value, LogicalType type = LogicalType::Text());
    static Value Blob(std::string bytes);
    static Value Date(std::int32_t days) noexcept;
    static Value Time(std::int64_t micros) noexcept;
    static Value Timestamp(std::int64_t micros) noexcept;

    const LogicalType &Type() const noexcept { return type_; }
    bool IsNull() const noexcept { return null_; }

    // The payload, which must exist (not NULL) and match the accessor:
    // BOOLEAN
    bool GetBoolean() const noexcept;
    // SMALLINT, INTEGER, BIGINT, DATE, TIME, TIMESTAMP, and DECIMAL's unscaled number
    std::int64_t GetInteger() const noexcept;
    // REAL and DOUBLE
    double GetDouble() const noexcept;
    // TEXT, VARCHAR and BLOB (and a wide DECIMAL's encoded number)
    std::string_view GetBytes() const noexcept;
    // A DECIMAL's unscaled number, wide or not.
    Int128 GetWideDecimal() const noexcept;

    // The value as the shell shows it: NULL, TRUE, 42, 12.30, 2026-12-24, X'CAFE'. Text is shown
    // as it is, without quotes.
    std::string ToString() const;

    // Whether the two are the same value of the same type. Two NULLs of a type are the same, so
    // this is identity, not SQL's `=`.
    bool operator==(const Value &other) const noexcept;

private:
    Value(LogicalType type, std::int64_t bits) noexcept : type_(type), null_(false), bits_(bits) {}

    LogicalType type_;
    bool null_ = true;
    std::int64_t bits_ = 0; // integers, or a REAL/DOUBLE's bits as a double
    std::string bytes_;
};

// For test failure messages: the type and ToString(), e.g. "BIGINT 42".
std::ostream &operator<<(std::ostream &out, const Value &value);

} // namespace mapsql
