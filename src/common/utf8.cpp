#include "common/utf8.h"

#include <cassert>
#include <cstdio>

namespace mapsql
{

Utf8Char DecodeUtf8(std::string_view text, std::size_t offset) noexcept
{
    assert(offset < text.size() && "DecodeUtf8() needs an offset inside the text");
    constexpr Utf8Char kInvalid{0xFFFD, 1, false};
    const auto *bytes = reinterpret_cast<const unsigned char *>(text.data()) + offset;

    const unsigned char lead = bytes[0];
    if (lead < 0x80)
    {
        return {lead, 1, true};
    }

    // The lead byte gives the sequence length and the top bits of the code point. C0 and C1 can
    // only start overlong encodings, and F5 to FF would encode values above U+10FFFF.
    std::uint8_t length = 0;
    char32_t code_point = 0;
    char32_t smallest = 0; // anything below this would have fit in fewer bytes (overlong)
    if (lead >= 0xC2 && lead <= 0xDF)
    {
        length = 2;
        code_point = lead & 0x1Fu;
        smallest = 0x80;
    }
    else if (lead >= 0xE0 && lead <= 0xEF)
    {
        length = 3;
        code_point = lead & 0x0Fu;
        smallest = 0x800;
    }
    else if (lead >= 0xF0 && lead <= 0xF4)
    {
        length = 4;
        code_point = lead & 0x07u;
        smallest = 0x10000;
    }
    else
    {
        return kInvalid; // a continuation byte, C0, C1, or F5 to FF
    }

    if (text.size() - offset < length)
    {
        return kInvalid; // truncated
    }
    for (std::uint8_t i = 1; i < length; ++i)
    {
        const unsigned char next = bytes[i];
        if ((next & 0xC0u) != 0x80u)
        {
            return kInvalid; // not a continuation byte
        }
        code_point = (code_point << 6) | (next & 0x3Fu);
    }
    const bool surrogate = code_point >= 0xD800 && code_point <= 0xDFFF;
    if (code_point < smallest || code_point > 0x10FFFF || surrogate)
    {
        return kInvalid;
    }
    return {code_point, length, true};
}

void AppendUtf8(std::string &out, char32_t code_point)
{
    assert(code_point <= 0x10FFFF && !(code_point >= 0xD800 && code_point <= 0xDFFF) &&
           "AppendUtf8() needs a Unicode scalar value");
    if (code_point < 0x80)
    {
        out += static_cast<char>(code_point);
    }
    else if (code_point < 0x800)
    {
        out += static_cast<char>(0xC0u | (code_point >> 6));
        out += static_cast<char>(0x80u | (code_point & 0x3Fu));
    }
    else if (code_point < 0x10000)
    {
        out += static_cast<char>(0xE0u | (code_point >> 12));
        out += static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu));
        out += static_cast<char>(0x80u | (code_point & 0x3Fu));
    }
    else
    {
        out += static_cast<char>(0xF0u | (code_point >> 18));
        out += static_cast<char>(0x80u | ((code_point >> 12) & 0x3Fu));
        out += static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu));
        out += static_cast<char>(0x80u | (code_point & 0x3Fu));
    }
}

std::string FormatCodePoint(char32_t code_point)
{
    char buffer[16];
    std::snprintf(buffer, sizeof buffer, "U+%04X", static_cast<unsigned int>(code_point));
    return buffer;
}

bool IsNonAsciiSpace(char32_t code_point) noexcept
{
    switch (code_point)
    {
    case 0x0085: // next line
    case 0x00A0: // no-break space
    case 0x1680: // Ogham space mark
    case 0x2028: // line separator
    case 0x2029: // paragraph separator
    case 0x202F: // narrow no-break space
    case 0x205F: // medium mathematical space
    case 0x3000: // ideographic space
    case 0xFEFF: // zero-width no-break space (a byte-order mark)
        return true;
    default:
        return code_point >= 0x2000 && code_point <= 0x200B; // en quad … zero-width space
    }
}

} // namespace mapsql
