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

#include "../../driver/util/utf_conversion.h"

class UtfConversionTest : public testing::Test {};

TEST_F(UtfConversionTest, Utf8ToUtf16Ascii) {
    EXPECT_EQ(Utf::Utf8ToUtf16("abc"), u"abc");
    EXPECT_EQ(Utf::Utf8ToUtf16(""), u"");
}

TEST_F(UtfConversionTest, Utf8ToUtf16MultiByte) {
    // U+00E9 (2 bytes), U+20AC (3 bytes), U+1F680 (4 bytes)
    EXPECT_EQ(Utf::Utf8ToUtf16("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x9A\x80"), u"\u00E9\u20AC\U0001F680");
}

TEST_F(UtfConversionTest, Utf8RoundTrip) {
    const std::string input = "h\xC3\xA9llo \xE2\x82\xAC \xF0\x9F\x9A\x80 end";
    const std::u16string utf16 = Utf::Utf8ToUtf16(input);
    EXPECT_EQ(Utf::Utf16ToUtf8(utf16.data(), utf16.size()), input);
    const std::u32string utf32 = Utf::Utf8ToUtf32(input);
    EXPECT_EQ(Utf::Utf32ToUtf8(utf32.data(), utf32.size()), input);
}

TEST_F(UtfConversionTest, Utf8InvalidSequencesBecomeReplacement) {
    EXPECT_EQ(Utf::Utf8ToUtf32("a\x80z"), U"a\uFFFDz");                // stray continuation
    EXPECT_EQ(Utf::Utf8ToUtf32("\xC0\xAF"), U"\uFFFD\uFFFD");          // overlong lead
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE2\x82"), U"\uFFFD");                // truncated at end
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE2\x82z"), U"\uFFFDz");              // truncated mid string
    EXPECT_EQ(Utf::Utf8ToUtf32("\xED\xA0\x80"), U"\uFFFD");            // encoded surrogate
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF4\x90\x80\x80"), U"\uFFFD");        // above U+10FFFF
    EXPECT_EQ(Utf::Utf8ToUtf32("\xFF"), U"\uFFFD");
}

TEST_F(UtfConversionTest, Utf16SurrogatePair) {
    const char16_t in[] = {0xD83D, 0xDE80};
    EXPECT_EQ(Utf::Utf16ToUtf32(in, 2), U"\U0001F680");
}

TEST_F(UtfConversionTest, Utf16UnpairedSurrogatesBecomeReplacement) {
    const char16_t lone_lead[] = {u'a', 0xD83D};
    EXPECT_EQ(Utf::Utf16ToUtf32(lone_lead, 2), U"a\uFFFD");
    const char16_t lone_trail[] = {0xDE80, u'a'};
    EXPECT_EQ(Utf::Utf16ToUtf32(lone_trail, 2), U"\uFFFD" U"a");
    const char16_t lead_then_bmp[] = {0xD83D, u'a'};
    EXPECT_EQ(Utf::Utf16ToUtf32(lead_then_bmp, 2), U"\uFFFD" U"a");
}

TEST_F(UtfConversionTest, Utf32ToUtf16InvalidCodePoints) {
    const char32_t in[] = {0x110000, 0xD800, U'a'};
    EXPECT_EQ(Utf::Utf32ToUtf16(in, 3), u"\uFFFD\uFFFD" u"a");
}

TEST_F(UtfConversionTest, NullInputs) {
    EXPECT_TRUE(Utf::Utf16ToUtf32(nullptr, 5).empty());
    EXPECT_TRUE(Utf::Utf32ToUtf16(nullptr, 5).empty());
    EXPECT_TRUE(Utf::Utf32ToUtf8(nullptr, 5).empty());
    EXPECT_EQ(Utf::Utf16Strlen(nullptr), 0u);
}

TEST_F(UtfConversionTest, Utf16UnitsFor) {
    EXPECT_EQ(Utf::Utf16UnitsFor(U'a'), 1u);
    EXPECT_EQ(Utf::Utf16UnitsFor(0xFFFF), 1u);
    EXPECT_EQ(Utf::Utf16UnitsFor(0x10000), 2u);
    EXPECT_EQ(Utf::Utf16UnitsFor(0x110000), 1u);
    EXPECT_EQ(Utf::Utf16UnitsFor(0xD800), 1u);
}

TEST_F(UtfConversionTest, AsciiToUpper) {
    EXPECT_EQ(Utf::AsciiToUpper("Aurora-mysql_1"), "AURORA-MYSQL_1");
    EXPECT_EQ(Utf::AsciiToUpper(""), "");
    // Non-ASCII bytes are left alone
    EXPECT_EQ(Utf::AsciiToUpper("caf\xC3\xA9"), "CAF\xC3\xA9");
}
