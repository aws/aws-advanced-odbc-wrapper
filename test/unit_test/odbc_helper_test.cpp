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

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/rds_lib_loader.h"

// The base driver's character width is a property of the driver, not of one helper or one ENV. The
// topology monitor runs its queries through a different OdbcHelper than the connection that detected
// the width, and a connection from another ENV can hand the monitor its own helper.
//
// The width is kept per driver path for the life of the process, so each test uses a path of its own
// to keep state from leaking between tests. The paths do not exist; the loaders just fail to load.
namespace {
std::shared_ptr<RdsLibLoader> LoaderFor(const std::string& test_name) {
    return std::make_shared<RdsLibLoader>("/nonexistent/odbc_helper_test/" + test_name + ".so");
}
} // namespace

TEST(OdbcHelperTest, DefaultsTo2ByteBaseDriver) {
    const OdbcHelper helper(LoaderFor("DefaultsTo2ByteBaseDriver"), nullptr);
    EXPECT_FALSE(helper.GetUse4BytesBaseDriver());
}

TEST(OdbcHelperTest, Flag_SharedBetweenHelpersOnSameLoader) {
    const auto loader = LoaderFor("SharedBetweenHelpersOnSameLoader");
    OdbcHelper main_helper(loader, nullptr);
    const OdbcHelper monitor_helper(loader, nullptr);

    main_helper.SetUse4BytesBaseDriver(true);

    EXPECT_TRUE(main_helper.GetUse4BytesBaseDriver());
    EXPECT_TRUE(monitor_helper.GetUse4BytesBaseDriver());
}

TEST(OdbcHelperTest, Flag_VisibleToHelperCreatedAfterItWasSet) {
    const auto loader = LoaderFor("VisibleToHelperCreatedAfterItWasSet");
    OdbcHelper main_helper(loader, nullptr);
    main_helper.SetUse4BytesBaseDriver(true);

    const OdbcHelper late_helper(loader, nullptr);

    EXPECT_TRUE(late_helper.GetUse4BytesBaseDriver());
}

TEST(OdbcHelperTest, Flag_CanBeClearedForAllHelpers) {
    const auto loader = LoaderFor("CanBeClearedForAllHelpers");
    OdbcHelper main_helper(loader, nullptr);
    const OdbcHelper monitor_helper(loader, nullptr);

    main_helper.SetUse4BytesBaseDriver(true);
    main_helper.SetUse4BytesBaseDriver(false);

    EXPECT_FALSE(main_helper.GetUse4BytesBaseDriver());
    EXPECT_FALSE(monitor_helper.GetUse4BytesBaseDriver());
}

// A second ENV gets its own loader for the same driver. A monitor it joins must still see the width
// the first ENV's connection detected, including a loader created after the width was set.
TEST(OdbcHelperTest, Flag_SharedAcrossLoadersForSameDriverPath) {
    const std::string test_name = "SharedAcrossLoadersForSameDriverPath";
    const auto first_env_loader = LoaderFor(test_name);
    OdbcHelper first_env_helper(first_env_loader, nullptr);
    const auto second_env_loader = LoaderFor(test_name);
    const OdbcHelper second_env_helper(second_env_loader, nullptr);

    first_env_helper.SetUse4BytesBaseDriver(true);

    EXPECT_TRUE(second_env_helper.GetUse4BytesBaseDriver());
    EXPECT_TRUE(second_env_loader->GetUse4BytesBaseDriver());

    const OdbcHelper third_env_helper(LoaderFor(test_name), nullptr);
    EXPECT_TRUE(third_env_helper.GetUse4BytesBaseDriver());
}

TEST(OdbcHelperTest, Flag_NotSharedAcrossDifferentDriverPaths) {
    OdbcHelper helper_a(LoaderFor("NotSharedAcrossDifferentDriverPaths_A"), nullptr);
    const OdbcHelper helper_b(LoaderFor("NotSharedAcrossDifferentDriverPaths_B"), nullptr);

    helper_a.SetUse4BytesBaseDriver(true);

    EXPECT_TRUE(helper_a.GetUse4BytesBaseDriver());
    EXPECT_FALSE(helper_b.GetUse4BytesBaseDriver());
}

TEST(OdbcHelperTest, Flag_NotSharedBetweenLoadersWithoutDriverPath) {
    OdbcHelper helper_a(std::make_shared<RdsLibLoader>(), nullptr);
    const OdbcHelper helper_b(std::make_shared<RdsLibLoader>(), nullptr);

    helper_a.SetUse4BytesBaseDriver(true);

    EXPECT_TRUE(helper_a.GetUse4BytesBaseDriver());
    EXPECT_FALSE(helper_b.GetUse4BytesBaseDriver());
}

TEST(OdbcHelperTest, Flag_WithoutLoaderIsAlways2Byte) {
    OdbcHelper helper(nullptr, nullptr);

    helper.SetUse4BytesBaseDriver(true);

    EXPECT_FALSE(helper.GetUse4BytesBaseDriver());
}

#ifdef UNICODE
// The base driver's string and its terminator go into the app's buffer, and nothing past them: the rest keeps what
// the app had there. For the same character size on both sides, and a 4-byte app over a 2-byte base driver.
TEST(OdbcHelperTest, ConvertDriverOutput_WritesOnlyTheString) {
    ENV env;
    OdbcHelper helper(LoaderFor("ConvertDriverOutput_WritesOnlyTheString"), &env);
    constexpr SQLTCHAR NARROW_GUARD = 0x5A5A;
    constexpr uint32_t WIDE_GUARD = 0x5A5A5A5A;
    // "ab" as the base driver wrote it, and the zeros after it in the wrapper's buffer
    std::vector<SQLTCHAR> utf16(16, 0);
    utf16[0] = 'a';
    utf16[1] = 'b';
    std::vector<uint32_t> utf32(16, 0);
    utf32[0] = 'a';
    utf32[1] = 'b';
    std::vector<SQLTCHAR> narrow_expected(16, NARROW_GUARD);
    std::copy_n(utf16.begin(), 3, narrow_expected.begin());
    std::vector<uint32_t> wide_expected(16, WIDE_GUARD);
    std::copy_n(utf32.begin(), 3, wide_expected.begin());

    std::vector<SQLTCHAR> narrow(16, NARROW_GUARD);
    helper.ConvertDriverOutputToTarget(utf16.data(), narrow.data(), utf16.size() * sizeof(SQLTCHAR),
        narrow.size() * sizeof(SQLTCHAR));
    EXPECT_EQ(narrow_expected, narrow);

    env.use_4_bytes_user_app = true;
    std::vector<uint32_t> wide(16, WIDE_GUARD);
    helper.ConvertDriverOutputToTarget(utf16.data(), reinterpret_cast<SQLTCHAR*>(wide.data()),
        utf16.size() * sizeof(SQLTCHAR), wide.size() * sizeof(uint32_t));
    EXPECT_EQ(wide_expected, wide);

    helper.SetUse4BytesBaseDriver(true);
    std::vector<uint32_t> same_wide(16, WIDE_GUARD);
    helper.ConvertDriverOutputToTarget(reinterpret_cast<SQLTCHAR*>(utf32.data()),
        reinterpret_cast<SQLTCHAR*>(same_wide.data()), utf32.size() * sizeof(uint32_t),
        same_wide.size() * sizeof(uint32_t));
    EXPECT_EQ(wide_expected, same_wide);
}
#endif
