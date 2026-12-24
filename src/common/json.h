#pragma once

#include "common/status.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mapsql
{

// A JSON value. Objects keep their members in the order they were written.
class JsonValue
{
public:
    enum class Kind : std::uint8_t
    {
        kNull,
        kBoolean,
        kNumber,
        kString,
        kArray,
        kObject,
    };
    using Array = std::vector<JsonValue>;
    using Member = std::pair<std::string, JsonValue>;
    using Object = std::vector<Member>;

    // null
    JsonValue() noexcept = default;
    static JsonValue Boolean(bool value);
    static JsonValue Number(double value);
    static JsonValue Integer(std::int64_t value);
    static JsonValue String(std::string value);
    static JsonValue MakeArray(Array items = {});
    static JsonValue MakeObject(Object members = {});

    Kind GetKind() const noexcept { return kind_; }
    bool IsNull() const noexcept { return kind_ == Kind::kNull; }
    bool IsBoolean() const noexcept { return kind_ == Kind::kBoolean; }
    bool IsNumber() const noexcept { return kind_ == Kind::kNumber; }
    bool IsString() const noexcept { return kind_ == Kind::kString; }
    bool IsArray() const noexcept { return kind_ == Kind::kArray; }
    bool IsObject() const noexcept { return kind_ == Kind::kObject; }
    // A number written without a fraction or exponent that fits in 64 bits.
    bool IsInteger() const noexcept { return kind_ == Kind::kNumber && is_integer_; }

    // The payload; the kind must match.
    bool AsBoolean() const noexcept;
    double AsNumber() const noexcept;
    std::int64_t AsInteger() const noexcept;
    const std::string &AsString() const noexcept;
    const Array &AsArray() const noexcept;
    const Object &AsObject() const noexcept;
    Array &MutableArray() noexcept;
    Object &MutableObject() noexcept;

    // An object's member, or nullptr.
    const JsonValue *Find(std::string_view key) const noexcept;

    bool operator==(const JsonValue &other) const noexcept;

    // The kind's name for messages: "null", "a boolean", "a number", "a string", "an array" or
    // "an object".
    static std::string_view KindName(Kind kind) noexcept;

private:
    Kind kind_ = Kind::kNull;
    bool boolean_ = false;
    bool is_integer_ = false;
    std::int64_t integer_ = 0;
    double number_ = 0;
    std::string string_;
    Array array_;
    Object object_;
};

// Parses JSON as RFC 8259 defines it, strictly: no comments, trailing commas, NaN, leading zeros
// or duplicate keys, and strings must be valid UTF-8. A leading byte order mark is skipped.
// Errors are kSyntaxError with the position: "3:14: expected `,` or `}`".
Result<JsonValue> ParseJson(std::string_view text);

// Writes `value` as JSON. Pretty output indents by two spaces and keeps arrays of plain values on
// one line. A number that isn't an integer always has a `.` or an exponent, so it reads back as
// the same kind of value.
std::string WriteJson(const JsonValue &value, bool pretty = false);

} // namespace mapsql
