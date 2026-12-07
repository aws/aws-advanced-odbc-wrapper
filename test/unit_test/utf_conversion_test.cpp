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

TEST_F(UtfConversionTest, CharacterClassPredicatesAtBoundaries) {
    EXPECT_FALSE(Utf::IsSurrogate(0xD7FF));
    EXPECT_TRUE(Utf::IsSurrogate(0xD800));
    EXPECT_TRUE(Utf::IsSurrogate(0xDFFF));
    EXPECT_FALSE(Utf::IsSurrogate(0xE000));

    EXPECT_FALSE(Utf::IsLeadSurrogate(0xD7FF));
    EXPECT_TRUE(Utf::IsLeadSurrogate(0xD800));
    EXPECT_TRUE(Utf::IsLeadSurrogate(0xDBFF));
    EXPECT_FALSE(Utf::IsLeadSurrogate(0xDC00));

    EXPECT_FALSE(Utf::IsTrailSurrogate(0xDBFF));
    EXPECT_TRUE(Utf::IsTrailSurrogate(0xDC00));
    EXPECT_TRUE(Utf::IsTrailSurrogate(0xDFFF));
    EXPECT_FALSE(Utf::IsTrailSurrogate(0xE000));

    EXPECT_TRUE(Utf::IsValidCodePoint(0));
    EXPECT_TRUE(Utf::IsValidCodePoint(0xD7FF));
    EXPECT_FALSE(Utf::IsValidCodePoint(0xD800));
    EXPECT_FALSE(Utf::IsValidCodePoint(0xDFFF));
    EXPECT_TRUE(Utf::IsValidCodePoint(0xE000));
    EXPECT_TRUE(Utf::IsValidCodePoint(0x10FFFF));
    EXPECT_FALSE(Utf::IsValidCodePoint(0x110000));
    EXPECT_FALSE(Utf::IsValidCodePoint(0xFFFFFFFF));
}

TEST_F(UtfConversionTest, Utf16UnitsForUpperBounds) {
    EXPECT_EQ(Utf::Utf16UnitsFor(0x10FFFF), 2u);
    EXPECT_EQ(Utf::Utf16UnitsFor(0xFFFFFFFF), 1u);
    EXPECT_EQ(Utf::Utf16UnitsFor(0xDFFF), 1u);
    EXPECT_EQ(Utf::Utf16UnitsFor(0xE000), 1u);
}

// Every width boundary decodes to the right code point.
TEST_F(UtfConversionTest, Utf8DecodesRangeBoundaries) {
    EXPECT_EQ(Utf::Utf8ToUtf32("\x7F"), std::u32string(1, 0x7F));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xC2\x80"), std::u32string(1, 0x80));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xDF\xBF"), std::u32string(1, 0x7FF));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE0\xA0\x80"), std::u32string(1, 0x800));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xED\x9F\xBF"), std::u32string(1, 0xD7FF));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xEE\x80\x80"), std::u32string(1, 0xE000));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xEF\xBF\xBD"), std::u32string(1, 0xFFFD));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xEF\xBF\xBF"), std::u32string(1, 0xFFFF));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0\x90\x80\x80"), std::u32string(1, 0x10000));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF4\x8F\xBF\xBF"), std::u32string(1, 0x10FFFF));
}

// Noncharacters such as U+FFFE are valid scalar values and pass through unchanged.
TEST_F(UtfConversionTest, Utf8NoncharactersPassThrough) {
    EXPECT_EQ(Utf::Utf8ToUtf32("\xEF\xBF\xBE"), std::u32string(1, 0xFFFE));
}

TEST_F(UtfConversionTest, Utf8OverlongEncodingsRejected) {
    const std::u32string replacement(1, Utf::REPLACEMENT_CHAR);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE0\x80\x80"), replacement);          // 3 byte encoding of U+0000
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE0\x9F\xBF"), replacement);          // 3 byte encoding of U+07FF
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0\x80\x80\x80"), replacement);      // 4 byte encoding of U+0000
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0\x8F\xBF\xBF"), replacement);      // 4 byte encoding of U+FFFF
    // C0 and C1 are never valid lead bytes, and the byte after each is a stray continuation byte
    EXPECT_EQ(Utf::Utf8ToUtf32("\xC0\x80"), std::u32string(2, Utf::REPLACEMENT_CHAR));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xC1\xBF"), std::u32string(2, Utf::REPLACEMENT_CHAR));
}

TEST_F(UtfConversionTest, Utf8EncodedSurrogatesRejected) {
    const std::u32string replacement(1, Utf::REPLACEMENT_CHAR);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xED\xA0\x80"), replacement);          // U+D800
    EXPECT_EQ(Utf::Utf8ToUtf32("\xED\xBF\xBF"), replacement);          // U+DFFF
}

TEST_F(UtfConversionTest, Utf8OutOfRangeLeadBytes) {
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF4\x90\x80\x80"), std::u32string(1, Utf::REPLACEMENT_CHAR));   // U+110000
    // F5 and above are never valid, and each continuation byte after one is stray
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF5\x80\x80\x80"), std::u32string(4, Utf::REPLACEMENT_CHAR));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF8\x88\x80\x80\x80"), std::u32string(5, Utf::REPLACEMENT_CHAR));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xFE"), std::u32string(1, Utf::REPLACEMENT_CHAR));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xFF"), std::u32string(1, Utf::REPLACEMENT_CHAR));
}

// A truncated sequence collapses to one replacement for the bytes that belonged to it, and decoding
// resumes at the byte that broke it.
TEST_F(UtfConversionTest, Utf8TruncatedSequences) {
    const std::u32string replacement(1, Utf::REPLACEMENT_CHAR);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xC3"), replacement);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE2"), replacement);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE2\x82"), replacement);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0"), replacement);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0\x9F"), replacement);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0\x9F\x9A"), replacement);
    EXPECT_EQ(Utf::Utf8ToUtf32("\xC3z"), U"\uFFFD" U"z");
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE2\x82z"), U"\uFFFD" U"z");
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0\x9F\x9Az"), U"\uFFFD" U"z");
    // The byte that broke the sequence can itself start a new one
    EXPECT_EQ(Utf::Utf8ToUtf32("\xE2\xC3\xA9"), U"\uFFFD\u00E9");
    EXPECT_EQ(Utf::Utf8ToUtf32("\xF0\xF0\x9F\x9A\x80"), U"\uFFFD\U0001F680");
}

TEST_F(UtfConversionTest, Utf8ConsecutiveInvalidBytes) {
    EXPECT_EQ(Utf::Utf8ToUtf32("\x80\x80\x80"), std::u32string(3, Utf::REPLACEMENT_CHAR));
    EXPECT_EQ(Utf::Utf8ToUtf32("\xFF\xFE"), std::u32string(2, Utf::REPLACEMENT_CHAR));
    EXPECT_EQ(Utf::Utf8ToUtf32("a\xFF" "b\xFF" "c"), U"a\uFFFD" U"b\uFFFD" U"c");
}

// Every byte >= 0x80 on its own is malformed (a lone continuation, or a lead with nothing after it).
TEST_F(UtfConversionTest, Utf8EverySingleHighByteIsOneReplacement) {
    for (unsigned int b = 0x80; b <= 0xFF; b++) {
        const std::string in(1, static_cast<char>(b));
        EXPECT_EQ(Utf::Utf8ToUtf32(in), std::u32string(1, Utf::REPLACEMENT_CHAR)) << "byte " << b;
    }
}

TEST_F(UtfConversionTest, Utf8EmbeddedNulIsPreserved) {
    const std::string in("a\0b", 3);
    EXPECT_EQ(Utf::Utf8ToUtf32(in), std::u32string(U"a\0b", 3));
    EXPECT_EQ(Utf::Utf8ToUtf16(in), std::u16string(u"a\0b", 3));
}

TEST_F(UtfConversionTest, Utf8ToUtf16SupplementaryBoundaries) {
    EXPECT_EQ(Utf::Utf8ToUtf16("\xF0\x90\x80\x80"), std::u16string({0xD800, 0xDC00}));    // U+10000
    EXPECT_EQ(Utf::Utf8ToUtf16("\xF4\x8F\xBF\xBF"), std::u16string({0xDBFF, 0xDFFF}));    // U+10FFFF
    EXPECT_EQ(Utf::Utf8ToUtf16("\xEF\xBF\xBF"), std::u16string({0xFFFF}));                 // last BMP
}

TEST_F(UtfConversionTest, Utf16EmptyInput) {
    const char16_t in[] = {u'a'};
    EXPECT_TRUE(Utf::Utf16ToUtf32(in, 0).empty());
    EXPECT_TRUE(Utf::Utf16ToUtf8(in, 0).empty());
}

TEST_F(UtfConversionTest, Utf16SurrogatePairBoundaries) {
    const char16_t first[] = {0xD800, 0xDC00};
    EXPECT_EQ(Utf::Utf16ToUtf32(first, 2), std::u32string(1, 0x10000));
    const char16_t last[] = {0xDBFF, 0xDFFF};
    EXPECT_EQ(Utf::Utf16ToUtf32(last, 2), std::u32string(1, 0x10FFFF));
    // Neighbours of the surrogate range are plain BMP characters
    const char16_t neighbours[] = {0xD7FF, 0xE000};
    EXPECT_EQ(Utf::Utf16ToUtf32(neighbours, 2), (std::u32string{0xD7FF, 0xE000}));
}

TEST_F(UtfConversionTest, Utf16AdjacentPairs) {
    const char16_t in[] = {0xD83D, 0xDE80, 0xD83D, 0xDCA9};
    EXPECT_EQ(Utf::Utf16ToUtf32(in, 4), (std::u32string{0x1F680, 0x1F4A9}));
}

TEST_F(UtfConversionTest, Utf16MalformedSurrogateOrdering) {
    const std::u32string two_replacements(2, Utf::REPLACEMENT_CHAR);
    const char16_t trail_then_lead[] = {0xDE80, 0xD83D};          // pair in the wrong order
    EXPECT_EQ(Utf::Utf16ToUtf32(trail_then_lead, 2), two_replacements);
    const char16_t two_leads[] = {0xD83D, 0xD83D};
    EXPECT_EQ(Utf::Utf16ToUtf32(two_leads, 2), two_replacements);
    const char16_t two_trails[] = {0xDE80, 0xDE80};
    EXPECT_EQ(Utf::Utf16ToUtf32(two_trails, 2), two_replacements);
    // A lead that is followed by a complete pair does not swallow it
    const char16_t lead_then_pair[] = {0xD83D, 0xD83D, 0xDE80};
    EXPECT_EQ(Utf::Utf16ToUtf32(lead_then_pair, 3), (std::u32string{Utf::REPLACEMENT_CHAR, 0x1F680}));
    // A trail after a complete pair is lone
    const char16_t pair_then_trail[] = {0xD83D, 0xDE80, 0xDE80};
    EXPECT_EQ(Utf::Utf16ToUtf32(pair_then_trail, 3), (std::u32string{0x1F680, Utf::REPLACEMENT_CHAR}));
}

// The length is authoritative: a trail unit past the end is never read to complete a pair.
TEST_F(UtfConversionTest, Utf16LengthLimitsPairing) {
    const char16_t in[] = {0xD83D, 0xDE80};
    EXPECT_EQ(Utf::Utf16ToUtf32(in, 1), std::u32string(1, Utf::REPLACEMENT_CHAR));
    EXPECT_EQ(Utf::Utf16ToUtf8(in, 1), "\xEF\xBF\xBD");
}

TEST_F(UtfConversionTest, Utf16ToUtf8EmbeddedNulAndLength) {
    const char16_t in[] = {u'a', 0, u'b', 0};
    EXPECT_EQ(Utf::Utf16ToUtf8(in, 3), std::string("a\0b", 3));
    EXPECT_EQ(Utf::Utf16ToUtf8(in, 1), "a");
}

TEST_F(UtfConversionTest, Utf32ToUtf8EncodesExactBytes) {
    auto encode = [](const char32_t cp) { return Utf::Utf32ToUtf8(&cp, 1); };
    EXPECT_EQ(encode(0x00), std::string(1, '\0'));
    EXPECT_EQ(encode(0x7F), "\x7F");
    EXPECT_EQ(encode(0x80), "\xC2\x80");
    EXPECT_EQ(encode(0x7FF), "\xDF\xBF");
    EXPECT_EQ(encode(0x800), "\xE0\xA0\x80");
    EXPECT_EQ(encode(0xD7FF), "\xED\x9F\xBF");
    EXPECT_EQ(encode(0xE000), "\xEE\x80\x80");
    EXPECT_EQ(encode(0xFFFF), "\xEF\xBF\xBF");
    EXPECT_EQ(encode(0x10000), "\xF0\x90\x80\x80");
    EXPECT_EQ(encode(0x10FFFF), "\xF4\x8F\xBF\xBF");
}

TEST_F(UtfConversionTest, Utf32ToUtf8InvalidCodePointsBecomeReplacement) {
    auto encode = [](const char32_t cp) { return Utf::Utf32ToUtf8(&cp, 1); };
    EXPECT_EQ(encode(0xD800), "\xEF\xBF\xBD");
    EXPECT_EQ(encode(0xDFFF), "\xEF\xBF\xBD");
    EXPECT_EQ(encode(0x110000), "\xEF\xBF\xBD");
    EXPECT_EQ(encode(0xFFFFFFFF), "\xEF\xBF\xBD");
}

TEST_F(UtfConversionTest, Utf32ToUtf16Boundaries) {
    auto encode = [](const char32_t cp) { return Utf::Utf32ToUtf16(&cp, 1); };
    EXPECT_EQ(encode(0xD7FF), std::u16string({0xD7FF}));
    EXPECT_EQ(encode(0xE000), std::u16string({0xE000}));
    EXPECT_EQ(encode(0xFFFF), std::u16string({0xFFFF}));
    EXPECT_EQ(encode(0x10000), std::u16string({0xD800, 0xDC00}));
    EXPECT_EQ(encode(0x10FFFF), std::u16string({0xDBFF, 0xDFFF}));
    EXPECT_EQ(encode(0xDFFF), std::u16string({0xFFFD}));
}

TEST_F(UtfConversionTest, ZeroLengthInputs) {
    const char32_t in32[] = {U'a'};
    EXPECT_TRUE(Utf::Utf32ToUtf8(in32, 0).empty());
    EXPECT_TRUE(Utf::Utf32ToUtf16(in32, 0).empty());
    EXPECT_TRUE(Utf::Utf8ToUtf32("").empty());
    EXPECT_TRUE(Utf::Utf8ToUtf16("").empty());
}

TEST_F(UtfConversionTest, Utf16Strlen) {
    const char16_t in[] = {u'a', u'b', 0, u'c'};
    EXPECT_EQ(Utf::Utf16Strlen(in), 2u);                 // stops at the first NUL
    const char16_t empty[] = {0};
    EXPECT_EQ(Utf::Utf16Strlen(empty), 0u);
    const char16_t surrogates[] = {0xD83D, 0xDE80, 0};
    EXPECT_EQ(Utf::Utf16Strlen(surrogates), 2u);         // counts code units, not code points
}

TEST_F(UtfConversionTest, AsciiToUpperBoundaries) {
    // The characters just outside 'a'..'z' must not change
    EXPECT_EQ(Utf::AsciiToUpper("`az{"), "`AZ{");
    EXPECT_EQ(Utf::AsciiToUpper("@AZ["), "@AZ[");
    EXPECT_EQ(Utf::AsciiToUpper("0123456789 -_."), "0123456789 -_.");
    EXPECT_EQ(Utf::AsciiToUpper(std::string("a\0b", 3)), std::string("A\0B", 3));
}

// Every byte of a multi-byte sequence is >= 0x80, so none is ever touched
TEST_F(UtfConversionTest, AsciiToUpperLeavesEveryHighByteAlone) {
    for (unsigned int b = 0x80; b <= 0xFF; b++) {
        const std::string in(1, static_cast<char>(b));
        EXPECT_EQ(Utf::AsciiToUpper(in), in) << "byte " << b;
    }
}

// All 1,112,064 scalar values survive UTF-32 -> UTF-8 -> UTF-32 and UTF-32 -> UTF-16 -> UTF-32 unchanged.
TEST_F(UtfConversionTest, RoundTripsEveryScalarValue) {
    std::u32string all;
    all.reserve(Utf::MAX_CODE_POINT);
    for (char32_t cp = 0; cp <= Utf::MAX_CODE_POINT; cp++) {
        if (Utf::IsValidCodePoint(cp)) {
            all.push_back(cp);
        }
    }
    EXPECT_EQ(all.size(), 0x110000u - 0x800u);

    const std::string utf8 = Utf::Utf32ToUtf8(all.data(), all.size());
    EXPECT_EQ(Utf::Utf8ToUtf32(utf8), all);

    const std::u16string utf16 = Utf::Utf32ToUtf16(all.data(), all.size());
    EXPECT_EQ(Utf::Utf16ToUtf32(utf16.data(), utf16.size()), all);
    EXPECT_EQ(Utf::Utf16ToUtf8(utf16.data(), utf16.size()), utf8);
}
