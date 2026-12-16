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

#include "base_failover_integration_test.h"

#include "../common/base_connection_test.h"
#include "../common/connection_string_builder.h"
#include "../common/odbc_helper.h"
#include "../common/string_helper.h"
#include "../common/test_utils.h"

#include <chrono>
#include <thread>

namespace {
    void SetEnv(const char* key, const std::string& value) {
    #ifdef _WIN32
        _putenv_s(key, value.c_str());
    #else
        setenv(key, value.c_str(), 1);
    #endif
    }
}

class CustomEndpointIntegrationTest : public BaseFailoverIntegrationTest {
protected:
    std::string access_key = TEST_UTILS::GetEnvVar("AWS_ACCESS_KEY_ID");
    std::string secret_access_key = TEST_UTILS::GetEnvVar("AWS_SECRET_ACCESS_KEY");
    std::string session_token = TEST_UTILS::GetEnvVar("AWS_SESSION_TOKEN");
    std::string rds_endpoint = TEST_UTILS::GetEnvVar("RDS_ENDPOINT");
    std::string rds_region = TEST_UTILS::GetEnvVar("TEST_REGION", "us-west-1");
    Aws::RDS::RDSClientConfiguration client_config;
    Aws::RDS::RDSClient rds_client;

    std::string custom_endpoint_id = TEST_UTILS::GetEnvVar("TEST_CUSTOM_ENDPOINT_ID");

    std::vector<std::string> custom_endpoint_members;
    std::string custom_endpoint_url;

    // Used to store the real credentials when applying the invalid credentials.
    std::string saved_access_key;
    std::string saved_secret_key;
    std::string saved_session_token;
    bool env_overridden = false;

    // Override Aws credentials to force 401/403 error in monitor.
    void OverrideAwsCredentials() {
        saved_access_key = access_key;
        saved_secret_key = secret_access_key;
        saved_session_token = session_token;
        env_overridden = true;
        SetEnv("AWS_ACCESS_KEY_ID", "invalidaccesskeyid");
        SetEnv("AWS_SECRET_ACCESS_KEY", "invalidsecretaccesskey");
        SetEnv("AWS_SESSION_TOKEN", "invalidsessiontoken");
    }

    static void SetUpTestSuite() {
        BaseFailoverIntegrationTest::SetUpTestSuite();
        Aws::InitAPI(options);
    }
    static void TearDownTestSuite() {
        Aws::ShutdownAPI(options);
        BaseFailoverIntegrationTest::TearDownTestSuite();
    }

    void SetUp() override {
        if (test_dialect == "MULTI_AZ_MYSQL" || test_dialect == "MULTI_AZ_POSTGRESQL") {
            GTEST_SKIP() << "Custom endpoints aren't supported for multi-az clusters";
            return;
        }

        BaseFailoverIntegrationTest::SetUp();
        Aws::Auth::AWSCredentials credentials =
            session_token.empty() ? Aws::Auth::AWSCredentials(access_key, secret_access_key)
                                  : Aws::Auth::AWSCredentials(access_key, secret_access_key, session_token);
        client_config.region = rds_region;
        if (!rds_endpoint.empty()) {
            client_config.endpointOverride = rds_endpoint;
        }
        rds_client = Aws::RDS::RDSClient(credentials, client_config);

        // Wait for a settled writer before deriving topology below.
        // A prior failover test may have just promoted a new writer, leaving the SDK reporting a stale writer.
        WaitForWriterStable(rds_client, cluster_id);

        cluster_instances = GetTopologyViaSdk(rds_client, cluster_id);
        if (cluster_instances.empty()) {
            GTEST_SKIP() << "No cluster instances found";
        }
        writer_id = GetWriterId(cluster_instances);

        try {
            const auto endpoint_info = GetCustomEndpointInfo(rds_client, custom_endpoint_id);
            custom_endpoint_url = endpoint_info.GetEndpoint();
            custom_endpoint_members = endpoint_info.GetStaticMembers();
        } catch (const std::runtime_error& e) {
            GTEST_SKIP() << "Custom endpoint not available: " << e.what();
        }

        // Check to see if cluster is available.
        WaitForDbReady(rds_client, cluster_id);
    }

    void TearDown() override {
        // Revert invalid credentials
        if (env_overridden) {
            SetEnv("AWS_ACCESS_KEY_ID", saved_access_key);
            SetEnv("AWS_SECRET_ACCESS_KEY", saved_secret_key);
            SetEnv("AWS_SESSION_TOKEN", saved_session_token);
        }
        BaseFailoverIntegrationTest::TearDown();
    }

    // Monitor has long interval of 60s to make it easy to tell if monitor slept through it.
    static constexpr int LONG_MONITOR_INTERVAL_MS = 60000;
    static constexpr std::chrono::seconds MAX_CLOSE_DURATION = std::chrono::seconds(5);

    std::string BuildMonitorConnStr(const std::string& cluster_id, bool wait_for_info = true) const {
        return ConnectionStringBuilder(test_dsn, custom_endpoint_url, test_port)
            .withUID(test_uid)
            .withPWD(test_pwd)
            .withDatabase(test_db)
            .withDatabaseDialect(test_dialect)
            .withCustomEndpoint(true)
            .withWaitForCustomEndpointInfo(wait_for_info)
            .withCustomEndpointMonitorInterval(LONG_MONITOR_INTERVAL_MS)
            .withEnableClusterFailover(false)
            .withClusterId(cluster_id)
            .getString();
    }

    // Disconnects and frees handle, returning how long SQLFreeHandle took.
    static std::chrono::milliseconds TimedClose(SQLHDBC& handle) {
        EXPECT_EQ(SQL_SUCCESS, SQLDisconnect(handle));
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DBC, handle));
        const auto elapsed = std::chrono::steady_clock::now() - start;
        handle = SQL_NULL_HDBC;
        return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
    }
};

TEST_F(CustomEndpointIntegrationTest, CustomEndpointFailover) {
    // Connect using custom endpoint
    conn_str = ConnectionStringBuilder(test_dsn, custom_endpoint_url, test_port)
        .withUID(test_uid)
        .withPWD(test_pwd)
        .withDatabase(test_db)
        .withCustomEndpoint(true)
        .withEnableClusterFailover(true)
        .withFailoverMode("READER_OR_WRITER")
        .withDatabaseDialect(test_dialect)
        .withClusterId("CustomEndpointFailover")
        .getString();
    SQLRETURN rc = ODBC_HELPER::DriverConnect(dbc, conn_str);
    EXPECT_EQ(SQL_SUCCESS, rc);

    const std::string connection_id = QueryInstanceId(dbc);
    if (connection_id == writer_id) {
        // Failover to any other instances, demote current writer
        FailoverClusterWaitDesiredWriter(rds_client, cluster_id, writer_id);
    } else {
        // Promote current instance to writer
        FailoverClusterWaitDesiredWriter(rds_client, cluster_id, writer_id, connection_id);
    }

    // Ensure failover is successful
    AssertQueryFail(dbc, SERVER_ID_QUERY, ERROR_FAILOVER_SUCCEEDED);

    // Ensure connected to an instance within the static list
    const std::string new_connection_id = QueryInstanceId(dbc);
    EXPECT_NE(std::find(custom_endpoint_members.begin(), custom_endpoint_members.end(), new_connection_id), custom_endpoint_members.end());

    // Cleanup
    EXPECT_EQ(SQL_SUCCESS, SQLDisconnect(dbc));
}

TEST_F(CustomEndpointIntegrationTest, CloseConnectionStopsMonitorPromptly) {
    conn_str = BuildMonitorConnStr("CustomEndpointCloseStopsMonitor");
    ASSERT_EQ(SQL_SUCCESS, ODBC_HELPER::DriverConnect(dbc, conn_str));

    std::this_thread::sleep_for(std::chrono::seconds(1));

    const auto close_duration = TimedClose(dbc);
    EXPECT_LT(close_duration, MAX_CLOSE_DURATION)
        << "Closing the connection took " << close_duration.count()
        << "ms; the custom endpoint monitor likely slept through its refresh interval";
}

// Tests that invalid credentials which usually block for 5 minutes ends quickly.
TEST_F(CustomEndpointIntegrationTest, InvalidCredentialsStopsMonitor) {
    conn_str = BuildMonitorConnStr("InvalidCredentialsStopsMonitor", false);
    OverrideAwsCredentials();

    ASSERT_EQ(SQL_SUCCESS, ODBC_HELPER::DriverConnect(dbc, conn_str));
    std::this_thread::sleep_for(std::chrono::seconds(1));

    const auto close_duration = TimedClose(dbc);
    EXPECT_LT(close_duration, MAX_CLOSE_DURATION)
        << "Closing the connection took " << close_duration.count()
        << "ms; the custom endpoint monitor likely slept through its refresh interval";
}
