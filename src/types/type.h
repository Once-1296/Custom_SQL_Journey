#pragma once

#include "common/status.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace mapsql
{

// The types of docs/reference/types.md. The values are stable: they may be stored.
enum class TypeId : std::uint8_t
{
    kInvalid = 0, // a default-constructed LogicalType, and the type of an untyped NULL
                  // (shown as NULL); never stored
    kBoolean = 1,
    kSmallInt = 2,
    kInteger = 3,
    kBigInt = 4,
    kReal = 5,
    kDouble = 6,
    kDecimal = 7,
    kText = 8,
    kVarchar = 9,
    kBlob = 10,
    kDate = 11,
    kTime = 12,
    kTimestamp = 13,
};

// A DECIMAL column, and a DECIMAL computed from them, has at most 18 digits (a 64-bit unscaled
// number). Sums of DECIMALs, and arithmetic on such sums, have up to 38 (a 128-bit one): a wide
// DECIMAL, which a column can't hold.
inline constexpr int kMaxDecimalPrecision = 18;
inline constexpr int kMaxWideDecimalPrecision = 38;
inline constexpr std::uint32_t kMaxVarcharLength = 10'485'760;

// A type with its parameters, such as DECIMAL(10, 2) or VARCHAR(20).
class LogicalType
{
public:
    // A placeholder (TypeId::kInvalid), e.g. for a slot that is filled in later.
    constexpr LogicalType() noexcept = default;

    static constexpr LogicalType Boolean() noexcept { return LogicalType(TypeId::kBoolean); }
    static constexpr LogicalType SmallInt() noexcept { return LogicalType(TypeId::kSmallInt); }
    static constexpr LogicalType Integer() noexcept { return LogicalType(TypeId::kInteger); }
    static constexpr LogicalType BigInt() noexcept { return LogicalType(TypeId::kBigInt); }
    static constexpr LogicalType Real() noexcept { return LogicalType(TypeId::kReal); }
    static constexpr LogicalType Double() noexcept { return LogicalType(TypeId::kDouble); }
    static constexpr LogicalType Text() noexcept { return LogicalType(TypeId::kText); }
    static constexpr LogicalType Blob() noexcept { return LogicalType(TypeId::kBlob); }
    static constexpr LogicalType Date() noexcept { return LogicalType(TypeId::kDate); }
    static constexpr LogicalType Time() noexcept { return LogicalType(TypeId::kTime); }
    static constexpr LogicalType Timestamp() noexcept { return LogicalType(TypeId::kTimestamp); }
    // Needs 1 <= precision <= 38 and 0 <= scale <= precision.
    static LogicalType Decimal(int precision, int scale) noexcept;
    // Needs 1 <= max_length <= kMaxVarcharLength.
    static LogicalType Varchar(std::uint32_t max_length) noexcept;

    // The type a column declaration names: `name` is the type name as written (any letter case)
    // and `arguments` the numbers in its parentheses, e.g. ("decimal", {"10", "2"}).
    // kNotFound for an unknown name, kTypeError for wrong arguments.
    static Result<LogicalType> FromSql(std::string_view name,
                                       std::span<const std::string_view> arguments);
    // Reads the text ToString() writes, e.g. "DECIMAL(10, 2)".
    static Result<LogicalType> Parse(std::string_view text);

    constexpr TypeId Id() const noexcept { return id_; }
    constexpr bool IsValid() const noexcept { return id_ != TypeId::kInvalid; }
    // DECIMAL's parameters; 0 for other types.
    constexpr int Precision() const noexcept { return precision_; }
    constexpr int Scale() const noexcept { return scale_; }
    // VARCHAR's maximum length in characters; 0 for other types.
    constexpr std::uint32_t MaxLength() const noexcept { return max_length_; }

    // Bytes a value takes in storage, or 0 for the variable-size types TEXT, VARCHAR and BLOB.
    std::uint32_t FixedSize() const noexcept;
    bool IsVariableSize() const noexcept { return IsValid() && FixedSize() == 0; }
    // SMALLINT, INTEGER or BIGINT.
    bool IsInteger() const noexcept;
    // TEXT or VARCHAR.
    bool IsText() const noexcept { return id_ == TypeId::kText || id_ == TypeId::kVarchar; }
    // A DECIMAL of more than 18 digits.
    constexpr bool IsWideDecimal() const noexcept
    {
        return id_ == TypeId::kDecimal && precision_ > kMaxDecimalPrecision;
    }

    // The type as SQL writes it: "BIGINT", "DECIMAL(10, 2)", "VARCHAR(20)".
    std::string ToString() const;

    constexpr bool operator==(const LogicalType &) const noexcept = default;

private:
    constexpr explicit LogicalType(TypeId id, std::uint8_t precision = 0, std::uint8_t scale = 0,
                                   std::uint32_t max_length = 0) noexcept
        : id_(id), precision_(precision), scale_(scale), max_length_(max_length)
    {
    }

    TypeId id_ = TypeId::kInvalid;
    std::uint8_t precision_ = 0;
    std::uint8_t scale_ = 0;
    std::uint32_t max_length_ = 0;
};

} // namespace mapsql
