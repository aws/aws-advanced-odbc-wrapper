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

#include <chrono>
#include <string>
#include <thread>

#include "../common/connection_string_builder.h"
#include "../common/odbc_helper.h"
#include "../common/string_helper.h"
#include "../common/test_utils.h"

class ConnectionLifetimeIntegrationTest : public BaseFailoverIntegrationTest {
protected:
    // Long enough to connect and run a few statements on a slow test host before the lifetime ends
    static constexpr int LIFETIME_MS = 15000;
    const std::string LIFETIME_RECONNECTED = "08S02";
    const std::string LIFETIME_CLOSED = "08003";

    std::string access_key = TEST_UTILS::GetEnvVar("AWS_ACCESS_KEY_ID");
    std::string secret_access_key = TEST_UTILS::GetEnvVar("AWS_SECRET_ACCESS_KEY");
    std::string session_token = TEST_UTILS::GetEnvVar("AWS_SESSION_TOKEN");
    std::string rds_endpoint = TEST_UTILS::GetEnvVar("RDS_ENDPOINT");
    std::string rds_region = TEST_UTILS::GetEnvVar("TEST_REGION", "us-west-1");
    Aws::RDS::RDSClientConfiguration client_config;
    Aws::RDS::RDSClient rds_client;
    std::string test_cluster_id;
    std::string connection_id_query;
    std::string stmt_set_read_only_true;

    static void SetUpTestSuite() {
        BaseFailoverIntegrationTest::SetUpTestSuite();
        Aws::InitAPI(options);
    }

    static void TearDownTestSuite() {
        Aws::ShutdownAPI(options);
        BaseFailoverIntegrationTest::TearDownTestSuite();
    }

    void SetUp() override {
        BaseFailoverIntegrationTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) {
            return;
        }
        const Aws::Auth::AWSCredentials credentials =
            session_token.empty() ? Aws::Auth::AWSCredentials(access_key, secret_access_key)
                                  : Aws::Auth::AWSCredentials(access_key, secret_access_key, session_token);
        client_config.region = rds_region;
        if (!rds_endpoint.empty()) {
            client_config.endpointOverride = rds_endpoint;
        }
        rds_client = Aws::RDS::RDSClient(credentials, client_config);

        if (test_dialect == "AURORA_MYSQL" || test_dialect == "MULTI_AZ_MYSQL") {
            connection_id_query = "SELECT CONNECTION_ID()";
            stmt_set_read_only_true = "set session transaction read only";
        } else {
            connection_id_query = "SELECT pg_catalog.pg_backend_pid()";
            stmt_set_read_only_true = "set session characteristics as transaction read only";
        }

        const ::testing::TestInfo* test_info = ::testing::UnitTest::GetInstance()->current_test_info();
        test_cluster_id = test_info ? test_info->name() : cluster_id;

        WaitForDbReady(rds_client, cluster_id);
        WaitForAllInstancesReady(rds_client, cluster_id);
        WaitForWriterStable(rds_client, cluster_id);

        // Every connection goes to the same instance, so two connections never share a connection ID
        writer_id = GetWriterId(GetTopologyViaSdk(rds_client, cluster_id));
        writer_endpoint = GetEndpoint(writer_id);
    }

    ConnectionStringBuilder LifetimeConnStr(const std::string& action) const {
        return ConnectionStringBuilder(test_dsn, writer_endpoint, test_port)
            .withUID(test_uid)
            .withPWD(test_pwd)
            .withDatabase(test_db)
            .withDatabaseDialect(test_dialect)
            .withClusterId(test_cluster_id)
            .withConnectionLifetime(LIFETIME_MS, action);
    }

    static void WaitForLifetime() {
        std::this_thread::sleep_for(std::chrono::milliseconds(LIFETIME_MS));
    }

    // The database server's ID of the connection the statement runs on
    std::string QueryConnectionId(const SQLHSTMT stmt) const {
        SQLTCHAR buf[SQL_MAX_MESSAGE_LENGTH] = {0};
        SQLLEN buflen = 0;
        EXPECT_EQ(SQL_SUCCESS, ODBC_HELPER::ExecuteQuery(stmt, connection_id_query));
        EXPECT_EQ(SQL_SUCCESS, SQLFetch(stmt));
        EXPECT_EQ(SQL_SUCCESS, SQLGetData(stmt, 1, SQL_C_TCHAR, buf, sizeof(buf), &buflen));
        EXPECT_EQ(SQL_SUCCESS, SQLFreeStmt(stmt, SQL_CLOSE));
        return STRING_HELPER::SqltcharToAnsi(buf);
    }

    void ExpectStatementFails(const SQLHSTMT stmt, const std::string& expected_state) const {
        SQLTCHAR state[MAX_SQLSTATE_LENGTH] = {0};
        SQLTCHAR msg[SQL_MAX_MESSAGE_LENGTH] = {0};
        SQLINTEGER native_err = 0;
        SQLSMALLINT msg_length = 0;
        EXPECT_EQ(SQL_ERROR, ODBC_HELPER::ExecuteQuery(stmt, connection_id_query));
        EXPECT_EQ(SQL_SUCCESS,
            SQLGetDiagRec(SQL_HANDLE_STMT, stmt, 1, state, &native_err, msg, SQL_MAX_MESSAGE_LENGTH - 1, &msg_length));
        EXPECT_STREQ(expected_state.c_str(), STRING_HELPER::SqltcharToAnsi(state));
    }
};

TEST_F(ConnectionLifetimeIntegrationTest, Reconnect_ReplacesTheConnection) {
    ASSERT_TRUE(SQL_SUCCEEDED(ODBC_HELPER::DriverConnect(dbc, LifetimeConnStr("RECONNECT").getString())));
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt));
    const std::string first = QueryConnectionId(stmt);
    EXPECT_EQ(first, QueryConnectionId(stmt));

    WaitForLifetime();
    ExpectStatementFails(stmt, LIFETIME_RECONNECTED);
    EXPECT_FALSE(ODBC_HELPER::IsClosed(dbc));

    // The same statement handle runs on the new connection, which has a lifetime of its own
    const std::string second = QueryConnectionId(stmt);
    EXPECT_NE(first, second);
    EXPECT_EQ(second, QueryConnectionId(stmt));

    WaitForLifetime();
    ExpectStatementFails(stmt, LIFETIME_RECONNECTED);
    EXPECT_NE(second, QueryConnectionId(stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
}

TEST_F(ConnectionLifetimeIntegrationTest, Close_ClosesTheConnection_UntilTheApplicationReconnects) {
    const std::string lifetime_conn_str = LifetimeConnStr("CLOSE").getString();
    ASSERT_TRUE(SQL_SUCCEEDED(ODBC_HELPER::DriverConnect(dbc, lifetime_conn_str)));
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt));
    const std::string first = QueryConnectionId(stmt);
    EXPECT_FALSE(ODBC_HELPER::IsClosed(dbc));

    WaitForLifetime();
    ExpectStatementFails(stmt, LIFETIME_CLOSED);
    ExpectStatementFails(stmt, LIFETIME_CLOSED);
    EXPECT_TRUE(ODBC_HELPER::IsClosed(dbc));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    ASSERT_EQ(SQL_SUCCESS, SQLDisconnect(dbc));

    ASSERT_TRUE(SQL_SUCCEEDED(ODBC_HELPER::DriverConnect(dbc, lifetime_conn_str)));
    ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt));
    EXPECT_NE(first, QueryConnectionId(stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
}

TEST_F(ConnectionLifetimeIntegrationTest, OpenTransaction_KeepsTheConnection_UntilItEnds) {
    ASSERT_TRUE(SQL_SUCCEEDED(ODBC_HELPER::DriverConnect(dbc, LifetimeConnStr("RECONNECT").getString())));
    ASSERT_EQ(SQL_SUCCESS, SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT, reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF), 0));
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt));
    const std::string first = QueryConnectionId(stmt);

    WaitForLifetime();
    EXPECT_EQ(first, QueryConnectionId(stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT));

    ExpectStatementFails(stmt, LIFETIME_RECONNECTED);
    EXPECT_NE(first, QueryConnectionId(stmt));

    // Autocommit is still off on the new connection
    SQLULEN autocommit = SQL_AUTOCOMMIT_ON;
    EXPECT_EQ(SQL_SUCCESS, SQLGetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT, &autocommit, sizeof(autocommit), nullptr));
    EXPECT_EQ(static_cast<SQLUINTEGER>(SQL_AUTOCOMMIT_OFF), static_cast<SQLUINTEGER>(autocommit));
    EXPECT_EQ(SQL_SUCCESS, SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
}

TEST_F(ConnectionLifetimeIntegrationTest, ReadWriteSplitting_KeepsWorkingAfterAReaderIsReplaced) {
    ASSERT_TRUE(SQL_SUCCEEDED(ODBC_HELPER::DriverConnect(dbc,
        LifetimeConnStr("RECONNECT").withEnableRwSplitting(true).getString())));
    EXPECT_EQ(writer_id, QueryInstanceId(dbc));

    ODBC_HELPER::Query(dbc, stmt_set_read_only_true);
    EXPECT_NE(writer_id, QueryInstanceId(dbc));

    // The new connection goes to the host in the connection string, the writer
    WaitForLifetime();
    AssertQueryFail(dbc, SERVER_ID_QUERY, LIFETIME_RECONNECTED);
    EXPECT_EQ(writer_id, QueryInstanceId(dbc));

    ODBC_HELPER::Query(dbc, stmt_set_read_only_true);
    EXPECT_NE(writer_id, QueryInstanceId(dbc));
}
