#include "index/key.h"

#include <bit>
#include <cassert>

namespace mapsql
{
namespace
{

void AppendBigEndian(std::string &key, std::uint64_t value)
{
    for (int shift = 56; shift >= 0; shift -= 8)
    {
        key += static_cast<char>(static_cast<std::uint8_t>(value >> shift));
    }
}

} // namespace

void AppendKeyPart(std::string &key, const Value &value, bool descending)
{
    const std::size_t start = key.size();
    if (value.IsNull())
    {
        key += '\x00';
    }
    else
    {
        key += '\x01';
        switch (value.Type().Id())
        {
        case TypeId::kBoolean:
            key += value.GetBoolean() ? '\x01' : '\x00';
            break;
        case TypeId::kReal:
        case TypeId::kDouble:
        {
            const double number = value.GetDouble() == 0.0 ? 0.0 : value.GetDouble();
            const std::uint64_t bits = std::bit_cast<std::uint64_t>(number);
            AppendBigEndian(key, (bits >> 63) != 0 ? ~bits : bits | (std::uint64_t{1} << 63));
            break;
        }
        case TypeId::kText:
        case TypeId::kVarchar:
        case TypeId::kBlob:
            for (const char c : value.GetBytes())
            {
                key += c;
                if (c == '\x00')
                {
                    key += '\xff';
                }
            }
            key += std::string_view("\x00\x00", 2);
            break;
        default:
            AppendBigEndian(key, static_cast<std::uint64_t>(value.GetInteger()) ^
                                     (std::uint64_t{1} << 63));
            break;
        }
    }
    if (descending)
    {
        for (std::size_t i = start; i < key.size(); ++i)
        {
            key[i] = static_cast<char>(~static_cast<unsigned char>(key[i]));
        }
    }
}

std::string EncodeKey(std::span<const Value> values, std::span<const bool> descending)
{
    assert(descending.empty() || descending.size() == values.size());
    std::string key;
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        AppendKeyPart(key, values[i], !descending.empty() && descending[i]);
    }
    return key;
}

void AppendKeyRowId(std::string &key, std::uint64_t row_id)
{
    AppendBigEndian(key, row_id);
}

std::uint64_t KeyRowId(std::string_view entry) noexcept
{
    assert(entry.size() >= 8);
    std::uint64_t id = 0;
    for (const char c : entry.substr(entry.size() - 8))
    {
        id = (id << 8) | static_cast<unsigned char>(c);
    }
    return id;
}

std::optional<std::string> PrefixEnd(std::string_view prefix)
{
    std::string end(prefix);
    while (!end.empty() && static_cast<unsigned char>(end.back()) == 0xFF)
    {
        end.pop_back();
    }
    if (end.empty())
    {
        return std::nullopt;
    }
    end.back() = static_cast<char>(static_cast<unsigned char>(end.back()) + 1);
    return end;
}

} // namespace mapsql
