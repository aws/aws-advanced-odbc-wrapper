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

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "../../driver/driver.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/plugin/dsql/dsql_auth_plugin.h"
#include "../../driver/plugin/dsql/dsql_occ_retry_plugin.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/core_service.h"
#include "../../driver/util/full_service_container.h"
#include "../../driver/util/plugin_manager.h"
#include "../../driver/util/plugin_service.h"

#include <sqlext.h>

using testing::Return;

namespace {
    const std::string DSQL_HOST = "abcdefghijklmnopqrstuvwxyz.dsql.us-west-2.on.aws";

    class MockChainPlugin : public BasePlugin {
    public:
        MockChainPlugin() : BasePlugin() {}

        MOCK_METHOD(SQLRETURN, Connect,
            (SQLHDBC ConnectionHandle, SQLHWND WindowHandle, SQLTCHAR *OutConnectionString, SQLSMALLINT BufferLength,
            SQLSMALLINT *StringLengthPtr, SQLUSMALLINT DriverCompletion), (override));
        MOCK_METHOD(SQLRETURN, Execute,
            (SQLHSTMT StatementHandle, SQLTCHAR* StatementText, SQLINTEGER TextLength), (override));
        MOCK_METHOD(void, ReleaseResources, (), (override));
        MOCK_METHOD((std::optional<SQLRETURN>), TrySetConnectAttr,
            (SQLHDBC ConnectionHandle, SQLINTEGER Attribute, SQLPOINTER ValuePtr, SQLINTEGER StringLength), (override));
        MOCK_METHOD((std::optional<SQLRETURN>), TryGetConnectAttr,
            (SQLHDBC ConnectionHandle, SQLINTEGER Attribute, SQLPOINTER ValuePtr, SQLINTEGER BufferLength,
            SQLINTEGER *StringLengthPtr), (override));
        MOCK_METHOD((std::optional<SQLRETURN>), TryGetInfo,
            (SQLHDBC ConnectionHandle, SQLUSMALLINT InfoType, SQLPOINTER InfoValuePtr, SQLSMALLINT BufferLength,
            SQLSMALLINT *StringLengthPtr), (override));
        MOCK_METHOD((std::optional<SQLRETURN>), TrySetStmtAttr,
            (SQLHSTMT StatementHandle, SQLINTEGER Attribute, SQLPOINTER ValuePtr, SQLINTEGER StringLength), (override));
        MOCK_METHOD((std::optional<SQLRETURN>), TryEndTran,
            (SQLHDBC ConnectionHandle, SQLSMALLINT CompletionType), (override));
    };
}  // namespace

class FullServiceContainerTest : public testing::Test {
protected:
    ENV env_;
    DBC* dbc_ = nullptr;

    void SetUp() override {
        dbc_ = new DBC();
        dbc_->env = &env_;
        dbc_->conn_attr.insert_or_assign(KEY_SERVER, "database-test-name.cluster-XYZ.us-east-2.rds.amazonaws.com");
    }

    void TearDown() override {
        delete dbc_;
    }
};

TEST_F(FullServiceContainerTest, NewDbcHasEmptyContainer) {
    ASSERT_NE(nullptr, dbc_->service_container);
    EXPECT_EQ(nullptr, dbc_->service_container->GetPluginService());
    EXPECT_EQ(nullptr, dbc_->service_container->GetPluginManager());
}

TEST_F(FullServiceContainerTest, CoreServicesRetrievedFromCore) {
    CoreService& core_service = CoreService::Instance();
    const FullServiceContainer container;
    EXPECT_EQ(&core_service.GetStorageService(), &container.GetStorageService());
    EXPECT_EQ(&core_service.GetMonitorService(), &container.GetMonitorService());
    // Every DBC's container shares the same services
    EXPECT_EQ(&container.GetStorageService(), &dbc_->service_container->GetStorageService());
    EXPECT_EQ(&container.GetMonitorService(), &dbc_->service_container->GetMonitorService());
}

TEST_F(FullServiceContainerTest, InitConnectionServices_CreatesServices) {
    FullServiceContainer::InitConnectionServices(dbc_, "");

    const std::shared_ptr<PluginService> plugin_service = dbc_->service_container->GetPluginService();
    const std::shared_ptr<PluginManager> plugin_manager = dbc_->service_container->GetPluginManager();
    ASSERT_NE(nullptr, plugin_service);
    ASSERT_NE(nullptr, plugin_manager);
    // Plain connections only get the default plugin
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DefaultPlugin>(plugin_manager->GetPluginChain()));
    // Cluster ID is generated into the connection attributes before the PluginService is created
    EXPECT_TRUE(dbc_->conn_attr.contains(KEY_CLUSTER_ID));
    EXPECT_EQ(dbc_->conn_attr.at(KEY_CLUSTER_ID), plugin_service->GetClusterId());
}

TEST_F(FullServiceContainerTest, InitConnectionServices_ReusedOnReconnect) {
    FullServiceContainer::InitConnectionServices(dbc_, "");
    const std::shared_ptr<PluginService> plugin_service = dbc_->service_container->GetPluginService();
    const std::shared_ptr<PluginManager> plugin_manager = dbc_->service_container->GetPluginManager();

    // A reconnect on the same DBC keeps the services of the first connect
    dbc_->conn_attr.insert_or_assign(KEY_SERVER, "other-host.cluster-ABC.us-west-2.rds.amazonaws.com");
    FullServiceContainer::InitConnectionServices(dbc_, "");

    EXPECT_EQ(plugin_service, dbc_->service_container->GetPluginService());
    EXPECT_EQ(plugin_manager, dbc_->service_container->GetPluginManager());
}

TEST_F(FullServiceContainerTest, InitConnectionServices_FailedChainIsRetried) {
    // Simple read write splitting without its endpoints
    dbc_->conn_attr.insert_or_assign(KEY_ENABLE_SRW_SPLIT, VALUE_BOOL_TRUE);
    EXPECT_THROW(FullServiceContainer::InitConnectionServices(dbc_, ""), std::runtime_error);
    // The PluginService exists, but a chain that failed to build is never published
    EXPECT_NE(nullptr, dbc_->service_container->GetPluginService());
    EXPECT_EQ(nullptr, dbc_->service_container->GetPluginManager());

    dbc_->conn_attr.erase(KEY_ENABLE_SRW_SPLIT);
    FullServiceContainer::InitConnectionServices(dbc_, "");
    EXPECT_NE(nullptr, dbc_->service_container->GetPluginManager());
}

TEST_F(FullServiceContainerTest, InitMonitoringServices_CreatesReducedServices) {
    DBC monitor_dbc;
    monitor_dbc.conn_attr = dbc_->conn_attr;
    FullServiceContainer::InitMonitoringServices(&monitor_dbc, nullptr);

    ASSERT_NE(nullptr, monitor_dbc.service_container->GetPluginService());
    const std::shared_ptr<PluginManager> plugin_manager = monitor_dbc.service_container->GetPluginManager();
    ASSERT_NE(nullptr, plugin_manager);
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DefaultPlugin>(plugin_manager->GetPluginChain()));
}

// An Aurora DSQL connection's chain has the Aurora DSQL auth plugin, above the compatibility plugin, which answers
// SQL_TXN_ISOLATION_OPTION through the PluginManager in place of the base driver.
TEST_F(FullServiceContainerTest, InitConnectionServices_DsqlTarget_BuildsTheDsqlPlugins) {
    dbc_->conn_attr = {{KEY_SERVER, DSQL_HOST}, {KEY_AUTH_TYPE, VALUE_AUTH_DSQL}};
    FullServiceContainer::InitConnectionServices(dbc_, "");

    const std::shared_ptr<PluginManager> plugin_manager = dbc_->service_container->GetPluginManager();
    ASSERT_NE(nullptr, plugin_manager);
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DsqlAuthPlugin>(plugin_manager->GetPluginChain()));

    int base_dbc_stand_in = 0;
    dbc_->wrapped_dbc = static_cast<SQLHDBC>(&base_dbc_stand_in);
    SQLUINTEGER value = 0;
    const std::optional<SQLRETURN> answer = plugin_manager->TryGetInfo(
        dbc_, SQL_TXN_ISOLATION_OPTION, &value, static_cast<SQLSMALLINT>(sizeof(value)), nullptr);
    dbc_->wrapped_dbc = SQL_NULL_HDBC;
    ASSERT_TRUE(answer.has_value());
    EXPECT_EQ(SQL_SUCCESS, *answer);
    EXPECT_EQ(static_cast<SQLUINTEGER>(SQL_TXN_REPEATABLE_READ), value);
}

// A monitor's chain has no Aurora DSQL plugin, whatever the attributes it is built from
TEST_F(FullServiceContainerTest, InitMonitoringServices_DsqlTarget_HasNoDsqlPlugins) {
    DBC monitor_dbc;
    monitor_dbc.conn_attr = {{KEY_SERVER, DSQL_HOST}, {KEY_AUTH_TYPE, VALUE_AUTH_DSQL}};
    FullServiceContainer::InitMonitoringServices(&monitor_dbc, nullptr);

    const std::shared_ptr<PluginManager> plugin_manager = monitor_dbc.service_container->GetPluginManager();
    ASSERT_NE(nullptr, plugin_manager);
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DefaultPlugin>(plugin_manager->GetPluginChain()));
}

// ENABLE_OCC_RETRY=1 on Aurora DSQL puts the OCC retry plugin outermost in the connection's chain, so a retry runs the
// rest of the chain again. A monitor's chain never gets it.
TEST_F(FullServiceContainerTest, InitConnectionServices_DsqlOccRetry_IsOutermost) {
    dbc_->conn_attr = {{KEY_SERVER, DSQL_HOST}, {KEY_AUTH_TYPE, VALUE_AUTH_DSQL}, {KEY_ENABLE_OCC_RETRY, VALUE_BOOL_TRUE}};
    FullServiceContainer::InitConnectionServices(dbc_, "");

    const std::shared_ptr<PluginManager> plugin_manager = dbc_->service_container->GetPluginManager();
    ASSERT_NE(nullptr, plugin_manager);
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DsqlOccRetryPlugin>(plugin_manager->GetPluginChain()));

    DBC monitor_dbc;
    monitor_dbc.conn_attr = dbc_->conn_attr;
    FullServiceContainer::InitMonitoringServices(&monitor_dbc, nullptr);
    const std::shared_ptr<PluginManager> monitor_plugin_manager = monitor_dbc.service_container->GetPluginManager();
    ASSERT_NE(nullptr, monitor_plugin_manager);
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DefaultPlugin>(monitor_plugin_manager->GetPluginChain()));
}

TEST_F(FullServiceContainerTest, BorrowedPluginServiceHasNoPluginManager) {
    FullServiceContainer::InitConnectionServices(dbc_, "");

    // As read write splitting and the monitors do for their internal connections
    DBC internal_dbc;
    internal_dbc.service_container->SetPluginService(dbc_->service_container->GetPluginService());

    EXPECT_EQ(dbc_->service_container->GetPluginService(), internal_dbc.service_container->GetPluginService());
    EXPECT_EQ(nullptr, internal_dbc.service_container->GetPluginManager());
}

TEST(PluginManagerTest, DispatchesToChain) {
    const std::shared_ptr<MockChainPlugin> plugin = std::make_shared<MockChainPlugin>();
    const PluginManager plugin_manager(plugin);
    EXPECT_EQ(plugin, plugin_manager.GetPluginChain());

    EXPECT_CALL(*plugin, Connect(nullptr, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT)).WillOnce(Return(SQL_SUCCESS));
    EXPECT_EQ(SQL_SUCCESS, plugin_manager.Connect(nullptr, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));

    EXPECT_CALL(*plugin, Execute(nullptr, nullptr, -1)).WillOnce(Return(SQL_ERROR));
    EXPECT_EQ(SQL_ERROR, plugin_manager.Execute(nullptr));

    EXPECT_CALL(*plugin, ReleaseResources()).Times(1);
    plugin_manager.ReleaseResources();
}

// Each plugin hook is the chain's answer, passed through unchanged.
TEST(PluginManagerTest, HooksAnswerFromTheChain) {
    const std::shared_ptr<MockChainPlugin> plugin = std::make_shared<MockChainPlugin>();
    const PluginManager plugin_manager(plugin);
    SQLUINTEGER value = 0;
    SQLINTEGER length = 0;
    SQLSMALLINT info_length = 0;

    EXPECT_CALL(*plugin, TrySetConnectAttr(nullptr, SQL_ATTR_AUTOCOMMIT, nullptr, 0))
        .WillOnce(Return(std::optional<SQLRETURN>(SQL_SUCCESS_WITH_INFO)));
    EXPECT_EQ(std::optional<SQLRETURN>(SQL_SUCCESS_WITH_INFO),
        plugin_manager.TrySetConnectAttr(nullptr, SQL_ATTR_AUTOCOMMIT, nullptr, 0));

    EXPECT_CALL(*plugin, TryGetConnectAttr(nullptr, SQL_ATTR_CONNECTION_DEAD, &value, 0, &length))
        .WillOnce(Return(std::optional<SQLRETURN>(SQL_SUCCESS)));
    EXPECT_EQ(std::optional<SQLRETURN>(SQL_SUCCESS),
        plugin_manager.TryGetConnectAttr(nullptr, SQL_ATTR_CONNECTION_DEAD, &value, 0, &length));

    EXPECT_CALL(*plugin, TryGetInfo(nullptr, SQL_TXN_ISOLATION_OPTION, &value, 4, &info_length))
        .WillOnce(Return(std::optional<SQLRETURN>(SQL_ERROR)));
    EXPECT_EQ(std::optional<SQLRETURN>(SQL_ERROR),
        plugin_manager.TryGetInfo(nullptr, SQL_TXN_ISOLATION_OPTION, &value, 4, &info_length));

    EXPECT_CALL(*plugin, TrySetStmtAttr(nullptr, SQL_ATTR_QUERY_TIMEOUT, nullptr, 0)).WillOnce(Return(std::nullopt));
    EXPECT_EQ(std::nullopt, plugin_manager.TrySetStmtAttr(nullptr, SQL_ATTR_QUERY_TIMEOUT, nullptr, 0));

    EXPECT_CALL(*plugin, TryEndTran(nullptr, SQL_COMMIT)).WillOnce(Return(std::optional<SQLRETURN>(SQL_ERROR)));
    EXPECT_EQ(std::optional<SQLRETURN>(SQL_ERROR), plugin_manager.TryEndTran(nullptr, SQL_COMMIT));
}

// Without a chain no plugin answers, and the caller goes on to the base driver.
TEST(PluginManagerTest, HooksWithoutChainAnswerNothing) {
    const PluginManager plugin_manager;
    EXPECT_EQ(std::nullopt, plugin_manager.TrySetConnectAttr(nullptr, SQL_ATTR_AUTOCOMMIT, nullptr, 0));
    EXPECT_EQ(std::nullopt, plugin_manager.TryGetConnectAttr(nullptr, SQL_ATTR_CONNECTION_DEAD, nullptr, 0, nullptr));
    EXPECT_EQ(std::nullopt, plugin_manager.TryGetInfo(nullptr, SQL_TXN_ISOLATION_OPTION, nullptr, 0, nullptr));
    EXPECT_EQ(std::nullopt, plugin_manager.TrySetStmtAttr(nullptr, SQL_ATTR_QUERY_TIMEOUT, nullptr, 0));
    EXPECT_EQ(std::nullopt, plugin_manager.TryEndTran(nullptr, SQL_COMMIT));
}

TEST(PluginManagerTest, ReleaseResourcesWithoutChain) {
    const PluginManager plugin_manager;
    EXPECT_EQ(nullptr, plugin_manager.GetPluginChain());
    EXPECT_NO_THROW(plugin_manager.ReleaseResources());
}
