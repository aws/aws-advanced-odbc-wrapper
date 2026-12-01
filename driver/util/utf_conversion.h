// Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef UTF_CONVERSION_H_
#define UTF_CONVERSION_H_

// Dependency free UTF-8 / UTF-16 / UTF-32 transcoding.
// Malformed input (bad UTF-8 sequences, unpaired UTF-16 surrogates, out of range or surrogate
// UTF-32 code points) is replaced with U+FFFD rather than failing.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Utf {

constexpr char32_t REPLACEMENT_CHAR = 0xFFFD;
constexpr char32_t MAX_CODE_POINT = 0x10FFFF;
constexpr char32_t SUPPLEMENTARY_START = 0x10000;

// UTF-16 surrogates
constexpr char32_t LEAD_SURROGATE_START = 0xD800;
constexpr char32_t LEAD_SURROGATE_END = 0xDBFF;
constexpr char32_t TRAIL_SURROGATE_START = 0xDC00;
constexpr char32_t TRAIL_SURROGATE_END = 0xDFFF;
constexpr uint32_t SURROGATE_SHIFT = 10U;
constexpr uint32_t SURROGATE_MASK = 0x3FFU;

// UTF-8 layout: a lead byte starts with 0, 110, 1110 or 11110, every following byte with 10
constexpr uint32_t ASCII_END = 0x80U;
constexpr uint32_t TWO_BYTE_END = 0x800U;
constexpr uint32_t CONTINUATION_PREFIX = 0x80U;
constexpr uint32_t CONTINUATION_PREFIX_MASK = 0xC0U;
constexpr uint32_t CONTINUATION_PAYLOAD_MASK = 0x3FU;
constexpr uint32_t CONTINUATION_SHIFT_1 = 6U;
constexpr uint32_t CONTINUATION_SHIFT_2 = 12U;
constexpr uint32_t CONTINUATION_SHIFT_3 = 18U;
constexpr uint32_t TWO_BYTE_PREFIX = 0xC0U;
constexpr uint32_t THREE_BYTE_PREFIX = 0xE0U;
constexpr uint32_t FOUR_BYTE_PREFIX = 0xF0U;
constexpr uint32_t TWO_BYTE_PAYLOAD_MASK = 0x1FU;
constexpr uint32_t THREE_BYTE_PAYLOAD_MASK = 0x0FU;
constexpr uint32_t FOUR_BYTE_PAYLOAD_MASK = 0x07U;
// C0 and C1 would only encode overlong values, and F5 and above are past U+10FFFF
constexpr uint32_t TWO_BYTE_LEAD_MIN = 0xC2U;
constexpr uint32_t TWO_BYTE_LEAD_MAX = 0xDFU;
constexpr uint32_t THREE_BYTE_LEAD_MIN = 0xE0U;
constexpr uint32_t THREE_BYTE_LEAD_MAX = 0xEFU;
constexpr uint32_t FOUR_BYTE_LEAD_MIN = 0xF0U;
constexpr uint32_t FOUR_BYTE_LEAD_MAX = 0xF4U;

constexpr bool IsLeadSurrogate(const char32_t c) { return c >= LEAD_SURROGATE_START && c <= LEAD_SURROGATE_END; }
constexpr bool IsTrailSurrogate(const char32_t c) { return c >= TRAIL_SURROGATE_START && c <= TRAIL_SURROGATE_END; }
constexpr bool IsSurrogate(const char32_t c) { return c >= LEAD_SURROGATE_START && c <= TRAIL_SURROGATE_END; }
constexpr bool IsValidCodePoint(const char32_t c) { return c <= MAX_CODE_POINT && !IsSurrogate(c); }

// Number of UTF-16 code units needed for the code point. Invalid code points become U+FFFD (1 unit).
constexpr size_t Utf16UnitsFor(const char32_t c) {
    return (IsValidCodePoint(c) && c >= SUPPLEMENTARY_START) ? 2 : 1;
}

inline void AppendUtf16(std::u16string &out, char32_t c) {
    if (!IsValidCodePoint(c)) {
        c = REPLACEMENT_CHAR;
    }
    if (c >= SUPPLEMENTARY_START) {
        c -= SUPPLEMENTARY_START;
        out.push_back(static_cast<char16_t>(LEAD_SURROGATE_START + (c >> SURROGATE_SHIFT)));
        out.push_back(static_cast<char16_t>(TRAIL_SURROGATE_START + (c & SURROGATE_MASK)));
    } else {
        out.push_back(static_cast<char16_t>(c));
    }
}

// The continuation byte holding the 6 payload bits of c found shift bits up
inline char ContinuationByte(const char32_t c, const uint32_t shift) {
    return static_cast<char>(CONTINUATION_PREFIX | ((c >> shift) & CONTINUATION_PAYLOAD_MASK));
}

inline void AppendUtf8(std::string &out, char32_t c) {
    if (!IsValidCodePoint(c)) {
        c = REPLACEMENT_CHAR;
    }
    if (c < ASCII_END) {
        out.push_back(static_cast<char>(c));
    } else if (c < TWO_BYTE_END) {
        out.push_back(static_cast<char>(TWO_BYTE_PREFIX | (c >> CONTINUATION_SHIFT_1)));
        out.push_back(ContinuationByte(c, 0U));
    } else if (c < SUPPLEMENTARY_START) {
        out.push_back(static_cast<char>(THREE_BYTE_PREFIX | (c >> CONTINUATION_SHIFT_2)));
        out.push_back(ContinuationByte(c, CONTINUATION_SHIFT_1));
        out.push_back(ContinuationByte(c, 0U));
    } else {
        out.push_back(static_cast<char>(FOUR_BYTE_PREFIX | (c >> CONTINUATION_SHIFT_3)));
        out.push_back(ContinuationByte(c, CONTINUATION_SHIFT_2));
        out.push_back(ContinuationByte(c, CONTINUATION_SHIFT_1));
        out.push_back(ContinuationByte(c, 0U));
    }
}

inline std::u32string Utf8ToUtf32(const std::string_view in) {
    std::u32string out;
    out.reserve(in.size());
    const size_t n = in.size();
    size_t i = 0;
    while (i < n) {
        const uint32_t b0 = static_cast<uint8_t>(in[i]);
        if (b0 < ASCII_END) {
            out.push_back(b0);
            i++;
            continue;
        }

        size_t need = 0;
        char32_t cp = 0;
        char32_t min_cp = 0;
        if (b0 >= TWO_BYTE_LEAD_MIN && b0 <= TWO_BYTE_LEAD_MAX) {
            need = 1;
            cp = b0 & TWO_BYTE_PAYLOAD_MASK;
            min_cp = ASCII_END;
        } else if (b0 >= THREE_BYTE_LEAD_MIN && b0 <= THREE_BYTE_LEAD_MAX) {
            need = 2;
            cp = b0 & THREE_BYTE_PAYLOAD_MASK;
            min_cp = TWO_BYTE_END;
        } else if (b0 >= FOUR_BYTE_LEAD_MIN && b0 <= FOUR_BYTE_LEAD_MAX) {
            need = 3;
            cp = b0 & FOUR_BYTE_PAYLOAD_MASK;
            min_cp = SUPPLEMENTARY_START;
        } else {
            // Stray continuation byte, overlong lead (C0, C1) or out of range lead (F5+)
            out.push_back(REPLACEMENT_CHAR);
            i++;
            continue;
        }

        size_t consumed = 1;
        bool ok = true;
        while (consumed <= need) {
            if (i + consumed >= n) {
                ok = false;
                break;
            }
            const uint32_t b = static_cast<uint8_t>(in[i + consumed]);
            if ((b & CONTINUATION_PREFIX_MASK) != CONTINUATION_PREFIX) {
                ok = false;
                break;
            }
            cp = (cp << CONTINUATION_SHIFT_1) | (b & CONTINUATION_PAYLOAD_MASK);
            consumed++;
        }

        // A truncated or malformed sequence collapses to one replacement for the bytes that belonged to it
        if (!ok || cp < min_cp || !IsValidCodePoint(cp)) {
            out.push_back(REPLACEMENT_CHAR);
            i += consumed;
            continue;
        }
        out.push_back(cp);
        i += consumed;
    }
    return out;
}

inline std::u16string Utf8ToUtf16(const std::string_view in) {
    std::u16string out;
    out.reserve(in.size());
    for (const char32_t cp : Utf8ToUtf32(in)) {
        AppendUtf16(out, cp);
    }
    return out;
}

inline std::u32string Utf16ToUtf32(const char16_t *in, const size_t len) {
    std::u32string out;
    if (in == nullptr) {
        return out;
    }
    out.reserve(len);
    for (size_t i = 0; i < len; i++) {
        const char32_t c = in[i];
        if (IsLeadSurrogate(c)) {
            if (i + 1 < len && IsTrailSurrogate(in[i + 1])) {
                const char32_t trail = in[i + 1];
                out.push_back(SUPPLEMENTARY_START + ((c - LEAD_SURROGATE_START) << SURROGATE_SHIFT)
                              + (trail - TRAIL_SURROGATE_START));
                i++;
            } else {
                out.push_back(REPLACEMENT_CHAR);
            }
        } else if (IsTrailSurrogate(c)) {
            out.push_back(REPLACEMENT_CHAR);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline std::string Utf32ToUtf8(const char32_t *in, const size_t len) {
    std::string out;
    if (in == nullptr) {
        return out;
    }
    out.reserve(len);
    for (size_t i = 0; i < len; i++) {
        AppendUtf8(out, in[i]);
    }
    return out;
}

inline std::string Utf16ToUtf8(const char16_t *in, const size_t len) {
    const std::u32string utf32 = Utf16ToUtf32(in, len);
    return Utf32ToUtf8(utf32.data(), utf32.size());
}

inline std::u16string Utf32ToUtf16(const char32_t *in, const size_t len) {
    std::u16string out;
    if (in == nullptr) {
        return out;
    }
    out.reserve(len);
    for (size_t i = 0; i < len; i++) {
        AppendUtf16(out, in[i]);
    }
    return out;
}

// Length of a null terminated UTF-16 string, in code units
inline size_t Utf16Strlen(const char16_t *in) {
    size_t len = 0;
    while (in != nullptr && in[len] != 0) {
        len++;
    }
    return len;
}

// ASCII only upper casing. Bytes >= 0x80 (all multi-byte UTF-8 sequences) pass through untouched,
// and the result does not depend on the process locale.
inline std::string AsciiToUpper(std::string str) {
    for (char &c : str) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return str;
}

}  // namespace Utf

#endif  // UTF_CONVERSION_H_
