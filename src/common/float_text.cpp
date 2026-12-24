#include "common/float_text.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace mapsql
{
namespace
{

// strtod reads the decimal point of the current C locale, which a program embedding MapSQL may
// have changed (to ',' in a German locale, say). Digits, a sign and an exponent read the same in
// every locale, so the text is rewritten without its point: -12.5e3 becomes -125e2.
std::string WithoutPoint(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 24);
    std::size_t i = 0;
    if (i < text.size() && text[i] == '-')
    {
        out += '-';
        ++i;
    }
    std::int64_t fraction_digits = 0;
    bool after_point = false;
    for (; i < text.size() && text[i] != 'e' && text[i] != 'E'; ++i)
    {
        if (text[i] == '.')
        {
            after_point = true;
            continue;
        }
        out += text[i];
        fraction_digits += after_point ? 1 : 0;
    }
    // The exponent saturates: beyond a billion, every double is already zero or infinite.
    constexpr std::int64_t kLimit = 1'000'000'000;
    std::int64_t exponent = 0;
    if (i < text.size())
    {
        ++i; // the e
        bool negative = false;
        if (i < text.size() && (text[i] == '+' || text[i] == '-'))
        {
            negative = text[i] == '-';
            ++i;
        }
        for (; i < text.size(); ++i)
        {
            assert(text[i] >= '0' && text[i] <= '9');
            exponent = std::min(exponent * 10 + (text[i] - '0'), kLimit);
        }
        exponent = negative ? -exponent : exponent;
    }
    out += 'e';
    out += std::to_string(exponent - fraction_digits);
    return out;
}

} // namespace

double ParseFloatText(std::string_view text)
{
    const std::string digits = WithoutPoint(text);
    char *end = nullptr;
    const double value = std::strtod(digits.c_str(), &end);
    assert(end == digits.c_str() + digits.size());
    return value;
}

float ParseFloatTextAsFloat(std::string_view text)
{
    const std::string digits = WithoutPoint(text);
    char *end = nullptr;
    const float value = std::strtof(digits.c_str(), &end);
    assert(end == digits.c_str() + digits.size());
    return value;
}

} // namespace mapsql
