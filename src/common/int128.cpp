#include "common/int128.h"

#include "common/float_text.h"

#include <algorithm>

namespace mapsql
{

bool Int128::HasAtMostDigits(int digits) const noexcept
{
    const UInt128 magnitude = Magnitude();
    const Int128 limit = PowerOfTen(digits);
    return magnitude < UInt128{limit.high_, limit.low_};
}

std::string Int128::ToString(int scale) const
{
    UInt128 rest = Magnitude();
    std::string digits;
    while (!(rest.high == 0 && rest.low == 0))
    {
        std::uint64_t digit = 0;
        rest = rest.Divide(10, digit);
        digits += static_cast<char>('0' + digit);
    }
    while (digits.size() < static_cast<std::size_t>(scale) + 1)
    {
        digits += '0';
    }
    std::reverse(digits.begin(), digits.end());
    if (scale > 0)
    {
        digits.insert(digits.end() - scale, '.');
    }
    return IsNegative() ? "-" + digits : digits;
}

double Int128::ToDouble(int scale) const noexcept
{
    // Through the text, which gives the double nearest the exact number.
    return ParseFloatText(ToString(scale));
}

std::string Int128::Encode() const
{
    std::string bytes(16, '\0');
    const std::uint64_t words[2] = {high_ ^ (std::uint64_t{1} << 63), low_};
    for (int w = 0; w < 2; ++w)
    {
        for (int b = 0; b < 8; ++b)
        {
            bytes[static_cast<std::size_t>(w * 8 + b)] =
                static_cast<char>((words[w] >> (56 - 8 * b)) & 0xFF);
        }
    }
    return bytes;
}

Int128 Int128::Decode(std::string_view bytes) noexcept
{
    std::uint64_t words[2] = {0, 0};
    for (int w = 0; w < 2; ++w)
    {
        for (int b = 0; b < 8; ++b)
        {
            words[w] = (words[w] << 8) |
                       static_cast<unsigned char>(bytes[static_cast<std::size_t>(w * 8 + b)]);
        }
    }
    return FromWords(words[0] ^ (std::uint64_t{1} << 63), words[1]);
}

} // namespace mapsql
