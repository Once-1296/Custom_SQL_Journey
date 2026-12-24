#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace mapsql
{

// One character decoded from UTF-8 text.
struct Utf8Char
{
    char32_t code_point; // U+FFFD (the replacement character) when the bytes are invalid
    std::uint8_t length; // bytes used: 1 to 4, and 1 for an invalid byte
    bool valid;
};

// Decodes the UTF-8 character that starts at text[offset], which must be inside `text`.
// Overlong encodings, surrogates (U+D800 to U+DFFF), values above U+10FFFF and truncated
// sequences are invalid. An invalid sequence uses one byte, so decoding always moves forward.
Utf8Char DecodeUtf8(std::string_view text, std::size_t offset) noexcept;

// Appends the UTF-8 encoding of `code_point`, which must be a Unicode scalar value (at most
// U+10FFFF and not a surrogate).
void AppendUtf8(std::string &out, char32_t code_point);

// "U+00E9": the code point in uppercase hexadecimal, with at least four digits.
std::string FormatCodePoint(char32_t code_point);

// True for non-ASCII characters that look like spaces or are invisible, such as U+00A0
// (no-break space), U+3000 (ideographic space) and U+FEFF (zero-width no-break space).
bool IsNonAsciiSpace(char32_t code_point) noexcept;

} // namespace mapsql
