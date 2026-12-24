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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <map>
#include <set>
#include <string>
#include <vector>

#include "../../driver/dialect/dialect.h"
#include "../../driver/driver.h"
#include "../../driver/host_info.h"
#include "../../driver/host_list_providers/rds_host_list_provider.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"

namespace {
    const std::string DSQL_HOST = "abcdefghijklmnopqrstuvwxyz.dsql.us-east-1.on.aws";
    const std::string PSQLODBC_PATH = "/usr/lib/x86_64-linux-gnu/odbc/psqlodbcw.so";
    const std::string MYSQL_ODBC_PATH = "/usr/lib/x86_64-linux-gnu/odbc/libmyodbc9w.so";
    const std::string CLUSTER_GROUP_WRITER = "group-test-name.rw-XYZ.db-cluster-group.us-east-2.rds.amazonaws.com";
    const std::string CLUSTER_GROUP_READER = "group-test-name.ro-XYZ.db-cluster-group.us-east-2.rds.amazonaws.com";

    // Records every base-driver function the wrapper looks up, and returns nullptr so nothing is called.
    class RecordingRdsLibLoader : public RdsLibLoader {
    public:
        RdsPlatform::FuncHandle GetFunction(const std::string& function_name) override {
            requested_functions.push_back(function_name);
            return nullptr;
        }
        std::vector<std::string> requested_functions;
    };
}  // namespace

class PluginServiceTest : public testing::Test {
protected:
    std::shared_ptr<PluginService> plugin_service_;
    std::vector<HostInfo> all_hosts_;
    HostInfo host_a_ = HostInfo("host_a.region.com", 1234, UP, READER, 0);
    HostInfo host_b_ = HostInfo("host_b.region.com", 1234, UP, READER, 0);
    HostInfo host_c_ = HostInfo("host_c.region.com", 1234, UP, READER, 0);

    // Runs once per suite
    static void SetUpTestSuite() {}
    static void TearDownTestSuite() {}

    void SetUp() override {
        all_hosts_.push_back(host_a_);
        all_hosts_.push_back(host_b_);
        all_hosts_.push_back(host_c_);
        // Topology and host filters are process wide, use keys no other test shares
        const std::map<std::string, std::string> conn_attr = {
            {KEY_CLUSTER_ID, TEST_CLUSTER_ID},
            {KEY_SERVER, TEST_ENDPOINT},
        };
        plugin_service_ = std::make_shared<PluginService>(nullptr, nullptr, conn_attr, "ClusterId");
        plugin_service_->SetHosts(all_hosts_);
    }
    void TearDown() override {
        plugin_service_->SetHosts({});
        plugin_service_->SetHostFilter({});
    }

    static inline const std::string TEST_CLUSTER_ID = "plugin-service-test-cluster";
    static inline const std::string TEST_ENDPOINT = "plugin-service-test.cluster-custom-xyz.us-east-1.rds.amazonaws.com";
};

TEST_F(PluginServiceTest, GetHosts) {
    std::vector<HostInfo> topology_hosts = plugin_service_->GetHosts();
    EXPECT_EQ(all_hosts_, topology_hosts);
}

TEST_F(PluginServiceTest, GetHosts_WithFilter) {
    HostFilter filter;
    filter.blocked_host_ids.insert(host_a_.GetHostId());
    filter.blocked_host_ids.insert(host_b_.GetHostId());
    filter.blocked_host_ids.insert(host_c_.GetHostId());
    plugin_service_->SetHostFilter(filter);

    std::vector<HostInfo> topology_hosts = plugin_service_->GetHosts();
    EXPECT_EQ(all_hosts_, topology_hosts);
}

TEST_F(PluginServiceTest, GetFilteredHosts_Allowed) {
    std::vector<HostInfo> expected_hosts;
    expected_hosts.push_back(host_a_);

    HostFilter filter;
    filter.allowed_host_ids.insert(host_a_.GetHostId());
    plugin_service_->SetHostFilter(filter);

    std::vector<HostInfo> topology_hosts = plugin_service_->GetFilteredHosts();
    EXPECT_EQ(expected_hosts, topology_hosts);
}

TEST_F(PluginServiceTest, GetFilteredHosts_Blocked) {
    std::vector<HostInfo> expected_hosts;
    expected_hosts.push_back(host_b_);
    expected_hosts.push_back(host_c_);

    HostFilter filter;
    filter.blocked_host_ids.insert(host_a_.GetHostId());
    plugin_service_->SetHostFilter(filter);

    std::vector<HostInfo> topology_hosts = plugin_service_->GetFilteredHosts();
    EXPECT_EQ(expected_hosts, topology_hosts);
}

TEST_F(PluginServiceTest, InitClusterId_UserInput) {
    std::map<std::string, std::string> conn_info;
    std::string expected_id = "custom_id";
    conn_info.insert_or_assign(KEY_CLUSTER_ID, expected_id);
    std::string returned_id = PluginService::InitClusterId(conn_info);
    EXPECT_EQ(returned_id, expected_id);
}

TEST_F(PluginServiceTest, InitClusterId_Default) {
    std::map<std::string, std::string> conn_info;
    conn_info.insert_or_assign(KEY_SERVER, "NON_RDS");
    std::string returned_id = PluginService::InitClusterId(conn_info);
    EXPECT_EQ(DEFAULT_CLUSTER_ID, returned_id);
    EXPECT_EQ(DEFAULT_CLUSTER_ID, conn_info.at(KEY_CLUSTER_ID));
}

TEST_F(PluginServiceTest, InitClusterId_NotDerivedFromRdsHost) {
    // Cluster, reader, custom and proxy endpoints of different clusters all get the default
    for (const std::string& host : {
        "my-cluster.cluster-xyz.us-east-1.rds.amazonaws.com",
        "my-cluster.cluster-ro-xyz.us-west-2.rds.amazonaws.com",
        "my-custom.cluster-custom-xyz.us-east-1.rds.amazonaws.com",
        "my-proxy.proxy-xyz.us-east-1.rds.amazonaws.com",
        "instance-1.xyz.us-east-1.rds.amazonaws.com",
        "10.0.0.1"}) {
        std::map<std::string, std::string> conn_info = {{KEY_SERVER, host}};
        EXPECT_EQ(DEFAULT_CLUSTER_ID, PluginService::InitClusterId(conn_info)) << host;
    }
}

TEST_F(PluginServiceTest, InitClusterId_EmptyUsesDefault) {
    std::map<std::string, std::string> conn_info = {{KEY_CLUSTER_ID, ""}};
    EXPECT_EQ(DEFAULT_CLUSTER_ID, PluginService::InitClusterId(conn_info));
    EXPECT_EQ(DEFAULT_CLUSTER_ID, conn_info.at(KEY_CLUSTER_ID));
}

TEST_F(PluginServiceTest, HostFilter_IsPerEndpoint) {
    // Same cluster through its cluster endpoint, shares the topology but not the custom endpoint's filter
    const std::map<std::string, std::string> conn_attr = {
        {KEY_CLUSTER_ID, TEST_CLUSTER_ID},
        {KEY_SERVER, "plugin-service-test.cluster-xyz.us-east-1.rds.amazonaws.com"},
    };
    const auto cluster_endpoint_service = std::make_shared<PluginService>(nullptr, nullptr, conn_attr, "");

    HostFilter filter;
    filter.allowed_host_ids.insert(host_a_.GetHostId());
    plugin_service_->SetHostFilter(filter);

    EXPECT_EQ(std::vector<HostInfo>{host_a_}, plugin_service_->GetFilteredHosts());
    EXPECT_EQ(all_hosts_, cluster_endpoint_service->GetHosts());
    EXPECT_EQ(all_hosts_, cluster_endpoint_service->GetFilteredHosts());
}

TEST_F(PluginServiceTest, SetEndpointHostFilter) {
    HostFilter filter;
    filter.blocked_host_ids.insert(host_c_.GetHostId());
    PluginService::SetEndpointHostFilter(TEST_ENDPOINT, filter);

    const std::vector<HostInfo> expected_hosts = {host_a_, host_b_};
    EXPECT_EQ(expected_hosts, plugin_service_->GetFilteredHosts());

    // A connection opened later through the same endpoint sees the filter as well
    const std::map<std::string, std::string> conn_attr = {
        {KEY_CLUSTER_ID, TEST_CLUSTER_ID},
        {KEY_SERVER, TEST_ENDPOINT},
    };
    const auto later_service = std::make_shared<PluginService>(nullptr, nullptr, conn_attr, "");
    EXPECT_EQ(expected_hosts, later_service->GetFilteredHosts());
}

TEST_F(PluginServiceTest, InitDialect_DsqlHostWithPsqlodbc) {
    const std::map<std::string, std::string> conn_info = {
        {KEY_SERVER, DSQL_HOST},
        {KEY_DRIVER, PSQLODBC_PATH},
    };
    EXPECT_EQ(DatabaseDialectType::AURORA_DSQL, PluginService::InitDialect(conn_info)->GetDialectType());
}

// A custom DNS name or VPC endpoint doesn't match the DSQL pattern, but the auth type still says DSQL.
TEST_F(PluginServiceTest, InitDialect_DsqlAuthTypeCustomHost) {
    const std::map<std::string, std::string> conn_info = {
        {KEY_SERVER, "db.internal.example.com"},
        {KEY_DRIVER, PSQLODBC_PATH},
        {KEY_AUTH_TYPE, "dsql"},
    };
    EXPECT_EQ(DatabaseDialectType::AURORA_DSQL, PluginService::InitDialect(conn_info)->GetDialectType());
}

// DATABASE_DIALECT names the dialect, and an explicit one wins over the host and the auth type.
TEST_F(PluginServiceTest, InitDialect_DatabaseDialect) {
    EXPECT_EQ(DatabaseDialectType::AURORA_DSQL, PluginService::InitDialect(
        {{KEY_SERVER, "my-endpoint.example.com"}, {KEY_DATABASE_DIALECT, "aurora_dsql"}})->GetDialectType());
    EXPECT_EQ(DatabaseDialectType::AURORA_POSTGRESQL, PluginService::InitDialect(
        {{KEY_SERVER, DSQL_HOST}, {KEY_AUTH_TYPE, VALUE_AUTH_DSQL},
         {KEY_DATABASE_DIALECT, VALUE_DB_DIALECT_AURORA_POSTGRESQL}})->GetDialectType());
}

// psqlODBC connects to SERVERNAME when it's set, so the Aurora DSQL endpoint is looked for there.
TEST_F(PluginServiceTest, InitDialect_ServernameIsTheHost) {
    EXPECT_EQ(DatabaseDialectType::AURORA_POSTGRESQL, PluginService::InitDialect({{KEY_SERVER, DSQL_HOST},
        {ALIAS_KEY_SERVER_1, "database-test-name.cluster-XYZ.us-east-2.rds.amazonaws.com"},
        {KEY_DRIVER, PSQLODBC_PATH}})->GetDialectType());
    EXPECT_EQ(DatabaseDialectType::AURORA_DSQL, PluginService::InitDialect({{KEY_SERVER, "other.example.com"},
        {ALIAS_KEY_SERVER_1, DSQL_HOST}, {KEY_DRIVER, PSQLODBC_PATH}})->GetDialectType());
}

TEST_F(PluginServiceTest, InitDialect_PsqlodbcAuroraHost_Unchanged) {
    const std::map<std::string, std::string> conn_info = {
        {KEY_SERVER, "database-test-name.cluster-XYZ.us-east-2.rds.amazonaws.com"},
        {KEY_DRIVER, PSQLODBC_PATH},
    };
    EXPECT_EQ(DatabaseDialectType::AURORA_POSTGRESQL, PluginService::InitDialect(conn_info)->GetDialectType());
}

TEST_F(PluginServiceTest, DsqlDialect_Defaults) {
    const std::map<std::string, std::string> conn_info = {{KEY_SERVER, DSQL_HOST}};
    const std::shared_ptr<Dialect> dialect = PluginService::InitDialect(conn_info);
    EXPECT_EQ(5432, dialect->GetDefaultPort());
    EXPECT_EQ("", dialect->GetTopologyQuery());
    EXPECT_TRUE(dialect->IsSqlStateAccessError("28P01", ""));
    EXPECT_TRUE(dialect->IsSqlStateNetworkError("08006"));
    EXPECT_FALSE(dialect->IsSqlStateNetworkError("40001"));
}

// A host and driver the wrapper doesn't recognize get the base dialect, which has no topology query to run.
TEST_F(PluginServiceTest, UpdateDialect_BaseDialect_SkipsTopologyQuery) {
    const auto lib_loader = std::make_shared<RecordingRdsLibLoader>();
    PluginService service(lib_loader, nullptr, {{KEY_SERVER, "db.internal.example.com"}}, "");
    ASSERT_EQ(DatabaseDialectType::UNKNOWN_DIALECT, service.GetDialect()->GetDialectType());
    DBC dbc;
    // Any non-null handle, so a topology query would get as far as allocating a statement.
    dbc.wrapped_dbc = reinterpret_cast<SQLHDBC>(&dbc);

    service.UpdateDialect(&dbc);

    EXPECT_TRUE(lib_loader->requested_functions.empty());
    dbc.wrapped_dbc = SQL_NULL_HDBC;
}

// A dialect with a topology query, here Aurora PostgreSQL from the psqlODBC driver name, still runs it.
TEST_F(PluginServiceTest, UpdateDialect_AuroraPostgres_RunsTopologyQuery) {
    const auto lib_loader = std::make_shared<RecordingRdsLibLoader>();
    PluginService service(lib_loader, nullptr, {
        {KEY_SERVER, "database-test-name.cluster-XYZ.us-east-2.rds.amazonaws.com"},
        {KEY_DRIVER, PSQLODBC_PATH},
    }, "");
    ASSERT_EQ(DatabaseDialectType::AURORA_POSTGRESQL, service.GetDialect()->GetDialectType());
    DBC dbc;
    dbc.wrapped_dbc = reinterpret_cast<SQLHDBC>(&dbc);

    service.UpdateDialect(&dbc);

    EXPECT_FALSE(lib_loader->requested_functions.empty());
    dbc.wrapped_dbc = SQL_NULL_HDBC;
}

TEST_F(PluginServiceTest, InitDialect_MySqlAuroraHost_Unchanged) {
    EXPECT_EQ(DatabaseDialectType::AURORA_MYSQL, PluginService::InitDialect({
        {KEY_SERVER, "database-test-name.cluster-XYZ.us-east-2.rds.amazonaws.com"},
        {KEY_DRIVER, MYSQL_ODBC_PATH}})->GetDialectType());
    EXPECT_EQ(DatabaseDialectType::AURORA_MYSQL, PluginService::InitDialect({
        {KEY_SERVER, "database-test-name.cluster-ro-XYZ.us-east-2.rds.amazonaws.com"},
        {KEY_DRIVER, MYSQL_ODBC_PATH}})->GetDialectType());
}

// DATABASE_DIALECT selects a routing endpoint dialect for a custom DNS name, whatever the driver name says, and an
// explicit dialect still wins over a routing endpoint host.
TEST_F(PluginServiceTest, InitDialect_DatabaseDialect_ClusterGroup) {
    EXPECT_EQ(DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL, PluginService::InitDialect({
        {KEY_SERVER, "db.internal.example.com"},
        {KEY_DATABASE_DIALECT, "aurora_db_cluster_group_postgresql"}})->GetDialectType());
    EXPECT_EQ(DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL, PluginService::InitDialect({
        {KEY_SERVER, "db.internal.example.com"},
        {KEY_DRIVER, PSQLODBC_PATH},
        {KEY_DATABASE_DIALECT, VALUE_DB_DIALECT_AURORA_DB_CLUSTER_GROUP_MYSQL}})->GetDialectType());
    EXPECT_EQ(DatabaseDialectType::AURORA_POSTGRESQL, PluginService::InitDialect({
        {KEY_SERVER, CLUSTER_GROUP_WRITER},
        {KEY_DRIVER, PSQLODBC_PATH},
        {KEY_DATABASE_DIALECT, VALUE_DB_DIALECT_AURORA_POSTGRESQL}})->GetDialectType());
}

// Without an engine from the driver name, a routing endpoint keeps the base dialect, which has no topology either.
TEST_F(PluginServiceTest, InitDialect_ClusterGroupUnknownDriver_BaseDialect) {
    for (const std::string& host : {CLUSTER_GROUP_WRITER, CLUSTER_GROUP_READER}) {
        EXPECT_EQ(DatabaseDialectType::UNKNOWN_DIALECT, PluginService::InitDialect({
            {KEY_SERVER, host}, {KEY_DRIVER, "C:\\Program Files\\MariaDB\\MariaDB ODBC Driver 64-bit\\maodbc.dll"}})->GetDialectType()) << host;
        EXPECT_EQ(DatabaseDialectType::UNKNOWN_DIALECT, PluginService::InitDialect({{KEY_SERVER, host}})->GetDialectType()) << host;
    }
}

namespace {
    struct ClusterGroupCase {
        std::string host;
        std::string driver;
        DatabaseDialectType expected;
    };

    std::string ClusterGroupCaseName(const testing::TestParamInfo<ClusterGroupCase>& info) {
        const std::string role = info.param.host == CLUSTER_GROUP_WRITER ? "Writer" : "Reader";
        const std::string engine = info.param.expected == DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL ? "MySql" : "Postgres";
        return role + engine;
    }
}  // namespace

class PluginServiceClusterGroupTest : public testing::TestWithParam<ClusterGroupCase> {};

// A routing endpoint, rw- or ro-, gets the routing endpoint dialect of the engine the driver name identifies.
TEST_P(PluginServiceClusterGroupTest, InitDialect_RoutingEndpoint) {
    const ClusterGroupCase& param = GetParam();
    EXPECT_EQ(param.expected, PluginService::InitDialect({
        {KEY_SERVER, param.host}, {KEY_DRIVER, param.driver}})->GetDialectType());
}

// On a routing endpoint, the host list provider is the plain one, without a topology monitor, and UpdateDialect
// runs no detection or topology query, so the base driver is never asked for a function.
TEST_P(PluginServiceClusterGroupTest, RoutingEndpoint_NoTopologyMonitorOrQueries) {
    const ClusterGroupCase& param = GetParam();
    const auto lib_loader = std::make_shared<RecordingRdsLibLoader>();
    PluginService service(lib_loader, nullptr, {
        {KEY_SERVER, param.host},
        {KEY_DRIVER, param.driver},
        {KEY_CLUSTER_ID, "plugin-service-cluster-group-test"},
        // A topology monitor, if one were created, starts no thread.
        {KEY_RDS_TEST_CONN, VALUE_BOOL_TRUE},
    }, "");
    EXPECT_EQ(param.expected, service.GetDialect()->GetDialectType());

    service.InitHostListProvider();
    EXPECT_NE(nullptr, service.GetHostListProvider());
    EXPECT_EQ(nullptr, std::dynamic_pointer_cast<RdsHostListProvider>(service.GetHostListProvider()));

    DBC dbc;
    // Any non-null handle, so a query would get as far as allocating a statement.
    dbc.wrapped_dbc = reinterpret_cast<SQLHDBC>(&dbc);
    service.UpdateDialect(&dbc);
    dbc.wrapped_dbc = SQL_NULL_HDBC;

    EXPECT_EQ(param.expected, service.GetDialect()->GetDialectType());
    EXPECT_TRUE(lib_loader->requested_functions.empty());
}

INSTANTIATE_TEST_SUITE_P(RoutingEndpoints, PluginServiceClusterGroupTest, testing::Values(
    ClusterGroupCase{.host = CLUSTER_GROUP_WRITER, .driver = PSQLODBC_PATH,
                     .expected = DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL},
    ClusterGroupCase{.host = CLUSTER_GROUP_READER, .driver = PSQLODBC_PATH,
                     .expected = DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL},
    ClusterGroupCase{.host = CLUSTER_GROUP_WRITER, .driver = MYSQL_ODBC_PATH,
                     .expected = DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL},
    ClusterGroupCase{.host = CLUSTER_GROUP_READER, .driver = MYSQL_ODBC_PATH,
                     .expected = DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL}),
    ClusterGroupCaseName);
