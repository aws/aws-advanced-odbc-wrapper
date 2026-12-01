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

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/util/connection_string_helper.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/occ_retry_config.h"

namespace {
    const char* const MISSING_DRIVER = "/nonexistent/path/no-such-driver.so";
    const char* const OCC_NEEDS_DSQL_MESSAGE =
        "ENABLE_OCC_RETRY=1 works only with Aurora DSQL. Use an Aurora DSQL endpoint as SERVER, or set "
        "RDS_AUTH_TYPE=DSQL or DATABASE_DIALECT=AURORA_DSQL; otherwise set ENABLE_OCC_RETRY=0.";
}  // namespace

// The OCC options are the wrapper's: they never reach psqlODBC's connection string.
TEST(DsqlOccRetryConfigTest, OccOptions_AreWrapperKeys) {
    for (const char* key : {KEY_ENABLE_OCC_RETRY, KEY_OCC_MAX_RETRIES, KEY_OCC_BASE_DELAY_MS, KEY_OCC_MAX_DELAY_MS,
                            KEY_OCC_JITTER_FACTOR}) {
        EXPECT_TRUE(ConnectionStringHelper::IsAwsOdbcKey(key)) << key;
    }
    const std::map<std::string, std::string> conn_attr = {
        {KEY_SERVER, "host"}, {KEY_ENABLE_OCC_RETRY, "1"}, {KEY_OCC_MAX_RETRIES, "5"}};
    EXPECT_EQ("SERVER=host", ConnectionStringHelper::BuildMinimumConnectionString(conn_attr));
}

TEST(DsqlOccRetryConfigTest, Parse_Defaults) {
    std::string error;
    const std::optional<OccRetryConfig> config = OccRetryConfig::Parse({}, error);
    ASSERT_TRUE(config.has_value());
    EXPECT_FALSE(config->enabled);
    EXPECT_EQ(3, config->max_retries);
    EXPECT_EQ(100, config->base_delay_ms);
    EXPECT_EQ(5000, config->max_delay_ms);
    EXPECT_DOUBLE_EQ(0.25, config->jitter_factor);
    EXPECT_TRUE(error.empty());
}

TEST(DsqlOccRetryConfigTest, Parse_RejectsBadValuesWithWhatToUse) {
    const std::vector<std::pair<std::map<std::string, std::string>, std::string>> cases = {
        {{{KEY_ENABLE_OCC_RETRY, "yes"}}, "ENABLE_OCC_RETRY=yes (use 0 or 1)"},
        {{{KEY_OCC_MAX_RETRIES, "101"}}, "OCC_MAX_RETRIES=101 (use an integer from 0 to 100)"},
        {{{KEY_OCC_MAX_RETRIES, "three"}}, "OCC_MAX_RETRIES=three (use an integer from 0 to 100)"},
        {{{KEY_OCC_BASE_DELAY_MS, "0"}}, "OCC_BASE_DELAY_MS=0 (use an integer from 1 to 60000)"},
        {{{KEY_OCC_MAX_DELAY_MS, "50"}},
         "OCC_MAX_DELAY_MS=50 (use an integer from OCC_BASE_DELAY_MS, 100, to 60000)"},
        // The 5000 ms default cap is below this base, so the cap has to be set too: the entry says it's the default.
        {{{KEY_OCC_BASE_DELAY_MS, "10000"}},
         "OCC_MAX_DELAY_MS=5000 (the default; set it to an integer from OCC_BASE_DELAY_MS, 10000, to 60000)"},
        {{{KEY_OCC_JITTER_FACTOR, "1.5"}}, "OCC_JITTER_FACTOR=1.5 (use a number from 0.0 to 1.0)"},
        // A decimal comma is never read, whatever locale the application set.
        {{{KEY_OCC_JITTER_FACTOR, "0,25"}}, "OCC_JITTER_FACTOR=0,25 (use a number from 0.0 to 1.0)"},
    };
    for (const auto& [conn_attr, expected] : cases) {
        std::string error;
        EXPECT_FALSE(OccRetryConfig::Parse(conn_attr, error).has_value()) << expected;
        EXPECT_EQ(expected, error);
    }
}

// RDS_InitializeConnection's checks run before the base driver loads, so the missing driver is never reached.
class DsqlOccRetryConnectTest : public testing::Test {
protected:
    ENV* env_ = nullptr;
    DBC* dbc_ = nullptr;

    void SetUp() override {
        env_ = new ENV();
        dbc_ = new DBC();
        dbc_->env = env_;
    }

    void TearDown() override {
        delete dbc_;
        delete env_;
    }
};

// Checked at every connect, whether or not ENABLE_OCC_RETRY is on.
TEST_F(DsqlOccRetryConnectTest, BadOccOption_FailsTheConnect) {
    dbc_->conn_attr = {{KEY_OCC_JITTER_FACTOR, "2"}, {KEY_BASE_DRIVER, MISSING_DRIVER}};

    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));

    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("01S00", dbc_->err->sqlstate);
    EXPECT_NE(std::string::npos, dbc_->err->error_msg.find("OCC_JITTER_FACTOR=2 (use a number from 0.0 to 1.0)"));
}

TEST_F(DsqlOccRetryConnectTest, OtherDatabase_RetryOn_Fails08001) {
    dbc_->conn_attr = {{KEY_SERVER, "localhost"}, {KEY_ENABLE_OCC_RETRY, VALUE_BOOL_TRUE},
        {KEY_BASE_DRIVER, MISSING_DRIVER}};

    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));

    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("08001", dbc_->err->sqlstate);
    EXPECT_EQ(OCC_NEEDS_DSQL_MESSAGE, dbc_->err->error_msg);
    EXPECT_FALSE(env_->driver_lib_loader);
    EXPECT_FALSE(dbc_->plugin_service);
}
