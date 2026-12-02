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

#ifndef RDS_STRINGS_H_
#define RDS_STRINGS_H_

#include "windows_headers.h"

#ifdef WIN32
    #include <tchar.h>
#else // Unix Platforms
    #define TEXT(x) x
#endif // WIN32

#include <sql.h>

#include <algorithm>
#include <regex>
#include <sstream>
#include <string.h>
#include <vector>

#include "logger_wrapper.h"
#include "utf_conversion.h"

static constexpr uint32_t SQLTCHAR_HALF_BITS = 16;
static constexpr uint32_t SQLTCHAR_HALF_MASK = 0xFFFFU;

// A 4-byte character occupies two consecutive SQLTCHARs, low half first.
inline char32_t ReadUtf32Char(const SQLTCHAR *in, const size_t index) {
    const size_t offset = index * 2;
    return static_cast<char32_t>(static_cast<uint32_t>(in[offset])
         | (static_cast<uint32_t>(in[offset + 1]) << SQLTCHAR_HALF_BITS));
}

inline void WriteUtf32Char(SQLTCHAR *out, const size_t index, const char32_t cp) {
    const size_t offset = index * 2;
    out[offset] = static_cast<SQLTCHAR>(static_cast<uint32_t>(cp) & SQLTCHAR_HALF_MASK);
    out[offset + 1] = static_cast<SQLTCHAR>(static_cast<uint32_t>(cp) >> SQLTCHAR_HALF_BITS);
}

inline size_t GetLenOfSqltcharArray(SQLTCHAR *in, SQLLEN buffer_len, bool use_4_bytes) {
    if (buffer_len > 0) {
        if (!use_4_bytes || in == nullptr) {
            return static_cast<size_t>(buffer_len) + 1;
        }

        size_t utf16_len = 0;
        for (size_t i = 0; i < static_cast<size_t>(buffer_len); i++) {
            utf16_len += Utf::Utf16UnitsFor(ReadUtf32Char(in, i));
        }
        return utf16_len + 1;
    }

    if (buffer_len == SQL_NTS) {
        if (in == nullptr) {
            return 0;
        }
        if (!use_4_bytes) {
            size_t len = 0;
            while (in[len] != 0) {
                len++;
            }
            return len + 1;
        }

        size_t utf16_len = 0;
        for (size_t i = 0;; i++) {
            const char32_t cp = ReadUtf32Char(in, i);
            if (cp == 0) {
                break;
            }
            utf16_len += Utf::Utf16UnitsFor(cp);
        }
        return utf16_len + 1;
    }

    return 0;
}

#ifdef UNICODE
inline size_t UShortStrlen(const uint16_t* str, const bool use_4_byte = false) {
    size_t length = 0;
    if (!str) {
        return length;
    }

    if (use_4_byte) {
        while (str[length * 2] != 0 || str[(length * 2) + 1] != 0) {
            length++;
        }
    } else {
        while (str[length] != 0) {
            length++;
        }
    }
    return length;
}

inline std::wstring ConvertUTF8ToWString(std::string input) {
    std::wstring wstr;
    if constexpr (sizeof(wchar_t) == sizeof(char16_t)) {
        const std::u16string utf16 = Utf::Utf8ToUtf16(input);
        wstr.assign(utf16.begin(), utf16.end());
    } else {
        const std::u32string utf32 = Utf::Utf8ToUtf32(input);
        wstr.assign(utf32.begin(), utf32.end());
    }
    return wstr;
}

inline std::vector<uint16_t> ConvertUTF8ToUTF16(std::string input) {
    const std::u16string utf16 = Utf::Utf8ToUtf16(input);
    std::vector<uint16_t> ushort_vec(utf16.begin(), utf16.end());
    // Insert null terminator because vector.data() returns NULL when empty
    ushort_vec.push_back(0);
    return ushort_vec;
}

// Not null terminated: one element per character
inline std::vector<uint32_t> ConvertUTF8ToUTF32(const std::string& input) {
    const std::u32string utf32 = Utf::Utf8ToUtf32(input);
    return {utf32.begin(), utf32.end()};
}

// Assumes that the passed in vec is null terminated and was produced by ConvertUTF8ToUTF16
inline int CopyUTF16StringToBuffer(uint16_t* buf, size_t buf_len, std::vector<uint16_t> vec) {
    const size_t str_len = vec.empty() ? 0 : vec.size() - 1;
    if (buf_len == 0) {
        return static_cast<int>(str_len);
    }
    size_t copy_len = std::min(str_len, buf_len - 1);
    // Do not leave half a surrogate pair at the end of a truncated string
    if (copy_len < str_len && copy_len > 0 && Utf::IsLeadSurrogate(vec[copy_len - 1])) {
        copy_len--;
    }
    std::copy_n(vec.begin(), copy_len, buf);
    buf[copy_len] = 0;
    return static_cast<int>(str_len);
}

inline int CopyUTF8ToUTF16Buffer(uint16_t* buf, size_t buf_len, std::string str) {
    return CopyUTF16StringToBuffer(buf, buf_len, ConvertUTF8ToUTF16(str));
}

// The input string buffer is assumed to be null terminated
inline std::string ConvertUTF16ToUTF8(const uint16_t *buffer_utf16) {
    const auto *utf16 = reinterpret_cast<const char16_t *>(buffer_utf16);
    return Utf::Utf16ToUtf8(utf16, Utf::Utf16Strlen(utf16));
}

// Writes at most `capacity` code points followed by a 4-byte null into out. Returns the number of code points written.
inline size_t WriteUtf32ToSqltchar(const std::u32string &utf32, SQLTCHAR *out, const size_t capacity) {
    const size_t actual = std::min(utf32.size(), capacity);
    for (size_t i = 0; i < actual; i++) {
        WriteUtf32Char(out, i, Utf::IsValidCodePoint(utf32[i]) ? utf32[i] : Utf::REPLACEMENT_CHAR);
    }
    WriteUtf32Char(out, actual, 0);
    return actual;
}

// Writes UTF-8 text into an app's buffer of buffer_chars characters, in the app's characters: UTF-16 units, or code
// points for an app with a 4-byte SQLWCHAR. Returns the text's full length in those characters, which is what a W
// function reports. A text that doesn't fit is cut to a terminated prefix, which keeps a surrogate pair whole. Writes
// nothing when out is null or buffer_chars is 0.
inline size_t CopyUTF8ToAppChars(const std::string& utf8, void* out, size_t buffer_chars, bool user_4_byte) {
    const size_t room = out != nullptr ? buffer_chars : 0;
    if (!user_4_byte) {
        return static_cast<size_t>(CopyUTF8ToUTF16Buffer(static_cast<uint16_t*>(out), room, utf8));
    }
    const std::u32string text = Utf::Utf8ToUtf32(utf8);
    if (room > 0) {
        WriteUtf32ToSqltchar(text, static_cast<SQLTCHAR*>(out), room - 1);
    }
    return text.size();
}

// Expand UTF16 (2-byte) into UTF32 (4-byte)
inline size_t ConvertUTF16ToUTF32(const SQLTCHAR* src, SQLTCHAR* dst, const size_t src_len, const size_t dst_len) {
    if (src == nullptr || dst == nullptr || dst_len < 2) {
        return 0;
    }

    const size_t capacity = (dst_len - 2) / 2;
    const std::u32string utf32 = Utf::Utf16ToUtf32(reinterpret_cast<const char16_t*>(src), src_len);
    return WriteUtf32ToSqltchar(utf32, dst, capacity);
}

inline void ExpandUTF16ToUTF32InPlace(SQLTCHAR* buf, size_t src_chars, size_t buf_slots) {
    if (buf == nullptr || src_chars == 0 || buf_slots < 2) {
        return;
    }
    const size_t capacity = (buf_slots - 2) / 2;
    // The source is copied into utf32 before any write to buf, so converting in place is safe
    const std::u32string utf32 = Utf::Utf16ToUtf32(reinterpret_cast<const char16_t*>(buf), src_chars);
    WriteUtf32ToSqltchar(utf32, buf, capacity);
}

inline std::string Convert4ByteSqlWChar(
    const SQLTCHAR *   InputStr,
    SQLINTEGER         BufferLength
    )
{
    if (!InputStr) {
        return "";
    }
    std::u32string utf32;
    size_t i = 0;
    while (true) {
        if (BufferLength > 0 && static_cast<SQLINTEGER>(i) >= BufferLength) {
            break;
        }
        const char32_t cp = ReadUtf32Char(InputStr, i);
        if (cp == 0) {
            break;
        }
        utf32.push_back(cp);
        i++;
    }
    return Utf::Utf32ToUtf8(utf32.data(), utf32.size());
}

inline std::string ConvertUserAppToUTF8(bool user_4_byte, SQLTCHAR* in, SQLINTEGER in_length) {
    if (!in) {
        return "";
    }

    if (user_4_byte) {
        // An explicit length counts characters, as below, and 0 is an empty string.
        return in_length == 0 ? "" : Convert4ByteSqlWChar(in, in_length);
    }
    if (in_length >= 0) {
        // An explicit length (in characters) needn't be followed by a NUL, so never read past it.
        const uint16_t* in_utf16 = reinterpret_cast<const uint16_t*>(in);
        int32_t length = 0;
        while (length < in_length && in_utf16[length] != 0) {
            length++;
        }
        return Utf::Utf16ToUtf8(reinterpret_cast<const char16_t*>(in_utf16), static_cast<size_t>(length));
    }
    return ConvertUTF16ToUTF8(reinterpret_cast<uint16_t*>(in));
}

inline void ConvertUTF8ToDriver(bool driver_4_byte, std::string input, SQLTCHAR* out, SQLSMALLINT out_length) {
    if (out_length <= 0) {
        return;
    }
    if (driver_4_byte) {
        if (out_length < 2) {
            out[0] = 0;
            return;
        }
        const size_t capacity = (static_cast<size_t>(out_length) - 2) / 2;
        WriteUtf32ToSqltchar(Utf::Utf8ToUtf32(input), out, capacity);
    } else {
        CopyUTF8ToUTF16Buffer(reinterpret_cast<uint16_t*>(out), out_length, input);
    }
}

inline std::vector<SQLTCHAR> ConvertUserAppInputToBaseDriver(bool user_4_byte, bool driver_4_byte, SQLTCHAR* in, SQLINTEGER in_length) {
    // nullptr is valid ODBC input
    if (in == nullptr) {
        return {};
    }

    const std::string utf8 = ConvertUserAppToUTF8(user_4_byte, in, in_length);
    if (driver_4_byte) {
        const std::vector<uint16_t> utf16 = ConvertUTF8ToUTF16(utf8);
        const size_t utf16_len = utf16.empty() ? 0 : utf16.size() - 1;

        size_t size;
        if (in_length == SQL_NTS || in_length < 0) {
            size = utf16_len;
        } else {
            size = static_cast<size_t>(in_length) < utf16_len
                ? static_cast<size_t>(in_length)
                : utf16_len;
        }

        const size_t size_converted = (size * 2) + 2; // Each char expands to 2 SQLTCHAR + null pair
        std::vector<SQLTCHAR> result(size_converted, 0);
        ConvertUTF16ToUTF32(reinterpret_cast<const SQLTCHAR*>(utf16.data()), result.data(), size, size_converted);
        return result;
    }

    std::vector<uint16_t> utf16 = ConvertUTF8ToUTF16(utf8);
    return {
        reinterpret_cast<SQLTCHAR*>(utf16.data()),
        reinterpret_cast<SQLTCHAR*>(utf16.data() + utf16.size())};
}
#endif

#ifdef UNICODE
    #define AS_SQLTCHAR(str) const_cast<SQLTCHAR *>(reinterpret_cast<const SQLTCHAR *>(ConvertUTF8ToUTF16(str).data()))
    #define AS_UTF8_CSTR(str) ConvertUTF16ToUTF8(reinterpret_cast<uint16_t *>(str)).data()
    #define RDS_TSTR(str) ConvertUTF8ToWString(str)
#else
    #define AS_SQLTCHAR(str) const_cast<SQLTCHAR *>(reinterpret_cast<const SQLTCHAR *>((str).data()))
    #define AS_UTF8_CSTR(str) reinterpret_cast<const char *>(str)
    #define RDS_TSTR(str) str
#endif

#define AS_CHAR(str) (reinterpret_cast<char *>(str))
#define AS_CONST_CHAR(str) (reinterpret_cast<const char *>(str))
#define AS_WCHAR(str) (reinterpret_cast<wchar_t *>(str))
#define AS_CONST_WCHAR(str) (reinterpret_cast<const wchar_t*>(str))

#ifdef WIN32
    #define STR_ICMP(str1, str2) strcmpi(str1, str2)
#else
    #define STR_ICMP(str1, str2) strcasecmp(str1, str2)
#endif

#include <cstring>

inline std::string RDS_STR_UPPER(std::string str) {
    return Utf::AsciiToUpper(std::move(str));
}

// Lowercases A-Z and nothing else, whatever the locale: for host names, AWS Region names and other ASCII protocol
// text. std::tolower follows the C locale: under tr_TR.UTF-8 glibc leaves I as I, and under tr_TR.ISO-8859-9 it maps
// I to 0xFD (dotless i).
inline std::string AsciiLower(std::string str) {
    for (char& c : str) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return str;
}

#define EMPTY_RDS_STR ""

inline std::string TrimStr(std::string &str) {
    str = str.erase(str.find_last_not_of(TEXT(' ')) + 1);
    str = str.erase(0, str.find_first_not_of(TEXT(' ')));
    return str;
}

inline std::vector<std::string> SplitStr(std::string &str, std::string &delimiter) {
    const std::regex pattern(delimiter);
    std::smatch match;
    std::string str_itr = str;
    std::vector<std::string> matches;
    while (std::regex_search(str_itr, match, pattern)) {
        matches.push_back(match.prefix().str());
        str_itr = match.suffix().str();
    }

    if (matches.empty()) {
        matches.push_back(str);
    }

    return matches;
}

inline void Convert4To2ByteString(bool use_4_bytes, SQLTCHAR *in, SQLTCHAR *out, size_t len) {
    if (in == nullptr || len == 0) {
        return;
    }

    if (!use_4_bytes) {
        if (out != nullptr) {
            std::copy(in, in + len, out);
            out[len - 1] = 0;
        }
        return;
    }

    SQLTCHAR *output = out == nullptr ? in : out;
    const size_t output_size = len - 1;

    // Read up to the null code point, at most len of them
    std::u32string utf32;
    for (size_t i = 0; i < len; i++) {
        const char32_t cp = ReadUtf32Char(in, i);
        if (cp == 0) {
            break;
        }
        utf32.push_back(cp);
    }

    const std::u16string utf16 = Utf::Utf32ToUtf16(utf32.data(), utf32.size());
    size_t end_index = std::min(utf16.size(), output_size);

    // Do not leave an unpaired lead surrogate at the end of a truncated string
    if (end_index > 0 && end_index < utf16.size() && Utf::IsLeadSurrogate(utf16[end_index - 1])) {
        end_index--;
    }

    std::copy_n(utf16.begin(), end_index, output);
    output[end_index] = 0;
}

#endif // RDS_STRINGS_H_
