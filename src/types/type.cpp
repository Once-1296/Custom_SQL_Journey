#include "types/type.h"

#include <array>
#include <cassert>
#include <charconv>
#include <vector>

namespace mapsql
{
namespace
{

struct NamedType
{
    std::string_view name;
    TypeId id;
};

// Every name a type can be written with, aliases included.
constexpr std::array<NamedType, 17> kTypeNames = {{
    {"boolean", TypeId::kBoolean},
    {"bool", TypeId::kBoolean},
    {"smallint", TypeId::kSmallInt},
    {"integer", TypeId::kInteger},
    {"int", TypeId::kInteger},
    {"bigint", TypeId::kBigInt},
    {"real", TypeId::kReal},
    {"double", TypeId::kDouble},
    {"float", TypeId::kDouble},
    {"decimal", TypeId::kDecimal},
    {"numeric", TypeId::kDecimal},
    {"text", TypeId::kText},
    {"varchar", TypeId::kVarchar},
    {"blob", TypeId::kBlob},
    {"date", TypeId::kDate},
    {"time", TypeId::kTime},
    {"timestamp", TypeId::kTimestamp},
}};

bool EqualsIgnoringCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        const char c = a[i] >= 'A' && a[i] <= 'Z' ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        if (c != b[i])
        {
            return false;
        }
    }
    return true;
}

Status TypeError(std::string message)
{
    return Status(ErrorCode::kTypeError, std::move(message));
}

// Reads a type argument: a whole number written in decimal digits.
Result<std::uint64_t> ReadArgument(std::string_view text)
{
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc() || end != text.data() + text.size())
    {
        return TypeError("type arguments must be whole numbers, not '" + std::string(text) + "'");
    }
    return value;
}

std::string Upper(std::string_view name)
{
    std::string out(name);
    for (char &c : out)
    {
        if (c >= 'a' && c <= 'z')
        {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return out;
}

} // namespace

LogicalType LogicalType::Decimal(int precision, int scale) noexcept
{
    assert(precision >= 1 && precision <= kMaxDecimalPrecision && scale >= 0 && scale <= precision);
    return LogicalType(TypeId::kDecimal, static_cast<std::uint8_t>(precision),
                       static_cast<std::uint8_t>(scale));
}

LogicalType LogicalType::Varchar(std::uint32_t max_length) noexcept
{
    assert(max_length >= 1 && max_length <= kMaxVarcharLength);
    return LogicalType(TypeId::kVarchar, 0, 0, max_length);
}

Result<LogicalType> LogicalType::FromSql(std::string_view name,
                                         std::span<const std::string_view> arguments)
{
    TypeId id = TypeId::kInvalid;
    for (const NamedType &named : kTypeNames)
    {
        if (EqualsIgnoringCase(name, named.name))
        {
            id = named.id;
            break;
        }
    }
    if (id == TypeId::kInvalid)
    {
        return Status(ErrorCode::kNotFound, "unknown type " + std::string(name));
    }
    std::vector<std::uint64_t> numbers;
    for (const std::string_view argument : arguments)
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t number, ReadArgument(argument));
        numbers.push_back(number);
    }
    switch (id)
    {
    case TypeId::kDecimal:
    {
        if (numbers.size() > 2)
        {
            return TypeError("DECIMAL takes at most two arguments: DECIMAL(precision, scale)");
        }
        const std::uint64_t precision = numbers.empty() ? kMaxDecimalPrecision : numbers[0];
        const std::uint64_t scale = numbers.size() < 2 ? 0 : numbers[1];
        if (precision < 1 || precision > kMaxDecimalPrecision)
        {
            return TypeError("DECIMAL precision must be from 1 to 18, not " +
                             std::to_string(precision));
        }
        if (scale > precision)
        {
            return TypeError("DECIMAL scale must be from 0 to its precision (" +
                             std::to_string(precision) + "), not " + std::to_string(scale));
        }
        return Decimal(static_cast<int>(precision), static_cast<int>(scale));
    }
    case TypeId::kVarchar:
        if (numbers.size() != 1)
        {
            return TypeError("VARCHAR needs one length, as in VARCHAR(20); TEXT has no limit");
        }
        if (numbers[0] < 1 || numbers[0] > kMaxVarcharLength)
        {
            return TypeError("VARCHAR length must be from 1 to 10485760, not " +
                             std::to_string(numbers[0]));
        }
        return Varchar(static_cast<std::uint32_t>(numbers[0]));
    default:
        if (!numbers.empty())
        {
            return TypeError(Upper(name) + " takes no arguments");
        }
        return LogicalType(id);
    }
}

Result<LogicalType> LogicalType::Parse(std::string_view text)
{
    const std::size_t open = text.find('(');
    const std::string_view name = text.substr(0, open);
    std::vector<std::string_view> arguments;
    if (open != std::string_view::npos)
    {
        if (!text.ends_with(')'))
        {
            return TypeError("can't read the type " + std::string(text));
        }
        std::string_view inside = text.substr(open + 1, text.size() - open - 2);
        while (true)
        {
            const std::size_t comma = inside.find(',');
            std::string_view argument = inside.substr(0, comma);
            while (argument.starts_with(' '))
            {
                argument.remove_prefix(1);
            }
            arguments.push_back(argument);
            if (comma == std::string_view::npos)
            {
                break;
            }
            inside.remove_prefix(comma + 1);
        }
    }
    return FromSql(name, arguments);
}

std::uint32_t LogicalType::FixedSize() const noexcept
{
    switch (id_)
    {
    case TypeId::kBoolean:
        return 1;
    case TypeId::kSmallInt:
        return 2;
    case TypeId::kInteger:
    case TypeId::kReal:
    case TypeId::kDate:
        return 4;
    case TypeId::kBigInt:
    case TypeId::kDouble:
    case TypeId::kDecimal:
    case TypeId::kTime:
    case TypeId::kTimestamp:
        return 8;
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
    case TypeId::kInvalid:
        return 0;
    }
    return 0;
}

bool LogicalType::IsInteger() const noexcept
{
    return id_ == TypeId::kSmallInt || id_ == TypeId::kInteger || id_ == TypeId::kBigInt;
}

std::string LogicalType::ToString() const
{
    switch (id_)
    {
    case TypeId::kInvalid:
        return "NULL"; // the type of an untyped NULL
    case TypeId::kBoolean:
        return "BOOLEAN";
    case TypeId::kSmallInt:
        return "SMALLINT";
    case TypeId::kInteger:
        return "INTEGER";
    case TypeId::kBigInt:
        return "BIGINT";
    case TypeId::kReal:
        return "REAL";
    case TypeId::kDouble:
        return "DOUBLE";
    case TypeId::kDecimal:
        return "DECIMAL(" + std::to_string(precision_) + ", " + std::to_string(scale_) + ")";
    case TypeId::kText:
        return "TEXT";
    case TypeId::kVarchar:
        return "VARCHAR(" + std::to_string(max_length_) + ")";
    case TypeId::kBlob:
        return "BLOB";
    case TypeId::kDate:
        return "DATE";
    case TypeId::kTime:
        return "TIME";
    case TypeId::kTimestamp:
        return "TIMESTAMP";
    }
    return "INVALID";
}

} // namespace mapsql
