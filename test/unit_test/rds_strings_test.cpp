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

#include <gtest/gtest.h>
#include "../../driver/util/rds_strings.h"

class RdsStringsTest : public testing::Test {};

TEST_F(RdsStringsTest, AsciiLower_FoldsOnlyAsciiLetters) {
    EXPECT_EQ("abc-xyz_019.on.aws", AsciiLower("AbC-XyZ_019.ON.AWS"));
    EXPECT_EQ("", AsciiLower(""));
    // UTF-8 bytes stay as they are: U+0130 (capital I with dot) and U+00DC (capital U with diaeresis).
    EXPECT_EQ("\xC4\xB0\xC3\x9C", AsciiLower("\xC4\xB0\xC3\x9C"));
}

#ifdef UNICODE

TEST_F(RdsStringsTest, SimpleConversion) {
    SQLTCHAR in[] = {97, 0, 98, 0, 0, 0};
    SQLTCHAR out[3] = {0};

    Convert4To2ByteString(true, in, out, 3);

    EXPECT_EQ(out[0], 97);
    EXPECT_EQ(out[1], 98);
    EXPECT_EQ(out[2], 0);
}

TEST_F(RdsStringsTest, SurrogatePairConversion) {
    // Rocket emoji as utf-32: 0x0001F680
    // Each 32-bit code point occupies 2 SQLTCHAR elements (little-endian layout).
    // We need the output buffer large enough for the surrogate pair + null.
    SQLTCHAR in[] = {0xF680, 0x0001, 0x0000, 0x0000};
    SQLTCHAR out[4] = {0};

    Convert4To2ByteString(true, in, out, 4);

    // Surrogate pair: high=0xD83D, low=0xDE80
    EXPECT_EQ(out[0], 0xD83D);
    EXPECT_EQ(out[1], 0xDE80);
    EXPECT_EQ(out[2], 0x0000);
}

TEST_F(RdsStringsTest, ConvertInput) {
    SQLTCHAR in[] = {97, 0, 98, 0, 0, 0};

    Convert4To2ByteString(true, in, nullptr, 3);

    EXPECT_EQ(in[0], 97);
    EXPECT_EQ(in[1], 98);
    EXPECT_EQ(in[2], 0);
}

TEST_F(RdsStringsTest, SurrogatePairTruncatedWhenBufferTooSmall) {
    // Rocket emoji U+1F680 as UTF-32 in 2 SQLTCHAR elements (little-endian)
    // followed by 'a' (U+0061) as UTF-32 and null terminator.
    SQLTCHAR in[] = {0xF680, 0x0001, 0x0061, 0x0000, 0x0000, 0x0000};
    // Output buffer only has room for 2 code units + null.
    // The surrogate pair needs 2 code units, so it should fit, but 'a' won't.
    SQLTCHAR out[3] = {0};

    Convert4To2ByteString(true, in, out, 3);

    // Surrogate pair fits exactly in 2 slots
    EXPECT_EQ(out[0], 0xD83D);
    EXPECT_EQ(out[1], 0xDE80);
    EXPECT_EQ(out[2], 0x0000);
}

TEST_F(RdsStringsTest, UnpairedSurrogateDroppedWhenTruncated) {
    // Two supplementary characters: U+1F680 and U+1F4A9
    // Each needs a surrogate pair (2 UTF-16 code units).
    // With output_size=3, a full conversion yields 4 code units but we clamp to 3,
    // leaving an unpaired high surrogate. The fix should drop it back to 2.
    SQLTCHAR in[] = {0xF680, 0x0001, 0xF4A9, 0x0001, 0x0000, 0x0000};
    SQLTCHAR out[4] = {0};

    Convert4To2ByteString(true, in, out, 4);

    // Only the first complete surrogate pair should be in the output.
    // The second pair's high surrogate should be dropped to avoid corruption.
    EXPECT_EQ(out[0], 0xD83D);
    EXPECT_EQ(out[1], 0xDE80);
    EXPECT_EQ(out[2], 0x0000);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_NTS) {
    // "ab" as a 32-bit code point: each codepoint takes 2 SQLTCHAR elements
    SQLTCHAR in[] = {97, 0, 98, 0, 0, 0};
    size_t len = GetLenOfSqltcharArray(in, SQL_NTS, true);
    EXPECT_EQ(len, 3u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_NTS_WithSupplementary) {
    // U+1F680 (rocket) as a 32-bit code point in 2 SQLTCHAR elements then null
    SQLTCHAR in[] = {0xF680, 0x0001, 0x0000, 0x0000};
    size_t len = GetLenOfSqltcharArray(in, SQL_NTS, true);
    EXPECT_EQ(len, 3u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_NTS_MixedBmpAndSupplementary) {
    // 'a' (U+0061) as a 32-bit code point, then U+1F680 (rocket) as a 32-bit code point, then null
    SQLTCHAR in[] = {0x0061, 0x0000, 0xF680, 0x0001, 0x0000, 0x0000};
    size_t len = GetLenOfSqltcharArray(in, SQL_NTS, true);
    EXPECT_EQ(len, 4u);
}

TEST_F(RdsStringsTest, NullIn) {
    SQLTCHAR out[4] = {97, 97, 97, 97};
    Convert4To2ByteString(true, nullptr, out, 4);
    EXPECT_EQ(out[0], 97);
}

TEST_F(RdsStringsTest, Convert2ByteChars) {
    SQLTCHAR in[] = {97, 98, 99, 0};
    SQLTCHAR out[4] = {0};

    Convert4To2ByteString(false, in, out, 4);

    EXPECT_EQ(out[0], 97);
    EXPECT_EQ(out[1], 98);
    EXPECT_EQ(out[2], 99);
    EXPECT_EQ(out[3], 0);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_2Byte_NTS) {
    SQLTCHAR in[] = {97, 98, 99, 0};
    size_t len = GetLenOfSqltcharArray(in, SQL_NTS, false);
    // Should include null terminator: 3 chars + 1 null = 4
    EXPECT_EQ(len, 4u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_ExplicitLength) {
    SQLTCHAR in[] = {97, 98, 99, 0};
    size_t len = GetLenOfSqltcharArray(in, 10, false);
    EXPECT_EQ(len, 11u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_ZeroLength) {
    SQLTCHAR in[] = {97, 0};
    size_t len = GetLenOfSqltcharArray(in, 0, false);
    EXPECT_EQ(len, 0u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_ExplicitLength_BMP) {
    // "abc" as a 32-bit code point: 3 codepoints, each BMP, so UTF-16 length = 3 + 1 null = 4
    SQLTCHAR in[] = {0x0061, 0x0000, 0x0062, 0x0000, 0x0063, 0x0000};
    size_t len = GetLenOfSqltcharArray(in, 3, true);
    EXPECT_EQ(len, 4u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_ExplicitLength_Supplementary) {
    // U+1F680 (rocket) as a 32-bit code point: 1 codepoint, needs surrogate pair = 2 UTF-16 units + 1 null = 3
    SQLTCHAR in[] = {0xF680, 0x0001, 0x0000, 0x0000};
    size_t len = GetLenOfSqltcharArray(in, 1, true);
    EXPECT_EQ(len, 3u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_ExplicitLength_Mixed) {
    // 'a' (U+0061) then U+1F680: 2 codepoints, UTF-16 = 1 + 2 = 3 units + 1 null = 4
    SQLTCHAR in[] = {0x0061, 0x0000, 0xF680, 0x0001, 0x0000, 0x0000};
    size_t len = GetLenOfSqltcharArray(in, 2, true);
    EXPECT_EQ(len, 4u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_NTS_HighByteZero) {
    SQLTCHAR in[] = {0x00AB, 0x0000, 0x0000, 0x0000};
    size_t len = GetLenOfSqltcharArray(in, SQL_NTS, true);
    EXPECT_EQ(len, 2u);
}

TEST_F(RdsStringsTest, GetLenOfSqltcharArray_4Byte_NTS_MultipleHighByteZero) {
    SQLTCHAR in[] = {
        0x00AB, 0x0000,  // U+00AB as a 32-bit code point
        0x00FF, 0x0000,  // U+00FF as a 32-bit code point
        0x0041, 0x0000,  // U+0041 ('A') as a 32-bit code point
        0x0000, 0x0000   // null terminator as a 32-bit code point
    };
    size_t len = GetLenOfSqltcharArray(in, SQL_NTS, true);
    EXPECT_EQ(len, 4u);
}

// ODBC W functions take a length in characters, and the text needn't be NUL-terminated. pyodbc, for example, passes
// a UTF-16 buffer that ends in a single NUL byte, so reading to a 16-bit NUL picks up whatever follows.
TEST_F(RdsStringsTest, ConvertUserAppToUTF8_2Byte_ExplicitLength_StopsAtLength) {
    SQLTCHAR in[] = {'S', 'E', 'L', 'E', 'C', 'T', ' ', '1', 0x0400, 0};
    EXPECT_EQ("SELECT 1", ConvertUserAppToUTF8(false, in, 8));
}

TEST_F(RdsStringsTest, ConvertUserAppToUTF8_2Byte_ZeroLength_Empty) {
    SQLTCHAR in[] = {'a', 'b', 0};
    EXPECT_EQ("", ConvertUserAppToUTF8(false, in, 0));
}

TEST_F(RdsStringsTest, ConvertUserAppToUTF8_4Byte_ExplicitLength_StopsAtLength) {
    SQLTCHAR in[] = {'S', 0, 'E', 0, 'L', 0, 'E', 0, 'C', 0, 'T', 0, ' ', 0, '1', 0, 0x0400, 0, 0, 0};
    EXPECT_EQ("SELECT 1", ConvertUserAppToUTF8(true, in, 8));
}

TEST_F(RdsStringsTest, ConvertUserAppToUTF8_4Byte_ZeroLength_Empty) {
    SQLTCHAR in[] = {'a', 0, 'b', 0, 0, 0};
    EXPECT_EQ("", ConvertUserAppToUTF8(true, in, 0));
}

TEST_F(RdsStringsTest, CopyUTF8ToUTF16Buffer_Truncated_IsTerminatedAndReturnsFullLength) {
    uint16_t buf[4];
    std::fill(std::begin(buf), std::end(buf), 0xFFFF);

    const int len = CopyUTF8ToUTF16Buffer(buf, 4, "abcdef");

    EXPECT_EQ(len, 6);
    EXPECT_EQ(buf[0], 'a');
    EXPECT_EQ(buf[1], 'b');
    EXPECT_EQ(buf[2], 'c');
    EXPECT_EQ(buf[3], 0);
}

TEST_F(RdsStringsTest, CopyUTF8ToUTF16Buffer_ExactFit_IsTerminated) {
    uint16_t buf[4];
    std::fill(std::begin(buf), std::end(buf), 0xFFFF);

    const int len = CopyUTF8ToUTF16Buffer(buf, 4, "abc");

    EXPECT_EQ(len, 3);
    EXPECT_EQ(buf[0], 'a');
    EXPECT_EQ(buf[1], 'b');
    EXPECT_EQ(buf[2], 'c');
    EXPECT_EQ(buf[3], 0);
}

TEST_F(RdsStringsTest, CopyUTF8ToUTF16Buffer_SingleUnitBuffer_OnlyTerminator) {
    uint16_t buf[1] = {0xFFFF};

    const int len = CopyUTF8ToUTF16Buffer(buf, 1, "abc");

    EXPECT_EQ(len, 3);
    EXPECT_EQ(buf[0], 0);
}

TEST_F(RdsStringsTest, CopyUTF8ToUTF16Buffer_ZeroLengthBuffer_WritesNothing) {
    uint16_t buf[1] = {0xFFFF};

    const int len = CopyUTF8ToUTF16Buffer(buf, 0, "abc");

    EXPECT_EQ(len, 3);
    EXPECT_EQ(buf[0], 0xFFFF);
}

// A 4-byte base driver gets all the code points a 4-byte app's length counts, also outside the BMP.
TEST_F(RdsStringsTest, ConvertUserAppInputToBaseDriver_4ByteAppAndDriver_KeepsTextOutsideTheBmp) {
    char32_t in[] = {U'\U0001F600', U'\U0001F600', U'a', 0};
    std::vector<SQLTCHAR> out = ConvertUserAppInputToBaseDriver(true, true, reinterpret_cast<SQLTCHAR*>(in), 2);
    EXPECT_EQ("\xF0\x9F\x98\x80\xF0\x9F\x98\x80", Convert4ByteSqlWChar(out.data(), SQL_NTS));
}

#endif // UNICODE
