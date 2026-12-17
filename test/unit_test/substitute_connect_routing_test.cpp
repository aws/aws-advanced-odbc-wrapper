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

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/plugin/blue_green/blue_green_role.h"
#include "../../driver/plugin/blue_green/blue_green_status.h"
#include "../../driver/plugin/blue_green/routing/connect/substitute_connect_routing.h"
#include "../../driver/util/concurrent_map.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_manager.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"

namespace {

const std::string BLUE_HOST = "db-1.xyz.us-west-2.rds.amazonaws.com";
const std::string GREEN_HOST = "db-1-green-abc123.xyz.us-west-2.rds.amazonaws.com";
const std::string GREEN_IP = "10.0.0.2";
constexpr int PORT = 5432;

// Records the connect it is asked to open instead of opening one
class RecordingConnectPlugin : public BasePlugin {
public:
    SQLRETURN Connect(
        SQLHDBC        ConnectionHandle,
        SQLHWND        /* WindowHandle */,
        SQLTCHAR *     /* OutConnectionString */,
        SQLSMALLINT    /* BufferLength */,
        SQLSMALLINT *  /* StringLengthPtr */,
        SQLUSMALLINT   /* DriverCompletion */) override
    {
        const DBC* dbc = static_cast<DBC*>(ConnectionHandle);
        connected_dbc = dbc;
        server = Attr(dbc, KEY_SERVER);
        port = Attr(dbc, KEY_PORT);
        iam_host = Attr(dbc, KEY_IAM_HOST);
        monitoring_conn = dbc->conn_attr.contains(KEY_MONITORING_CONN_UUID);
        return SQL_SUCCESS;
    }

    const DBC* connected_dbc = nullptr;
    std::string server;
    std::string port;
    std::string iam_host;
    bool monitoring_conn = false;

private:
    static std::string Attr(const DBC* dbc, const std::string& key) {
        return dbc->conn_attr.contains(key) ? dbc->conn_attr.at(key) : "";
    }
};

}  // namespace

// The connection the Blue/Green plugin belongs to owns the chain. A read write splitting reader or writer DBC that
// the plugin connects only borrows that connection's PluginService and has no PluginManager of its own.
class SubstituteConnectRoutingTest : public testing::Test {
protected:
    void SetUp() override {
        owner_dbc_.env = &env_;
        owner_dbc_.service_container->SetPluginService(plugin_service_);
        owner_dbc_.service_container->SetPluginManager(std::make_shared<PluginManager>(recording_plugin_));

        internal_dbc_.env = &env_;
        internal_dbc_.service_container->SetPluginService(owner_dbc_.service_container->GetPluginService());
        internal_dbc_.conn_attr.insert_or_assign(KEY_SERVER, BLUE_HOST);
        ASSERT_EQ(nullptr, internal_dbc_.service_container->GetPluginManager());
    }

    std::shared_ptr<BasePlugin> OwnerChain() const {
        return owner_dbc_.service_container->GetPluginManager()->GetPluginChain();
    }

    std::shared_ptr<PluginService> plugin_service_ = std::make_shared<PluginService>();
    std::shared_ptr<RecordingConnectPlugin> recording_plugin_ = std::make_shared<RecordingConnectPlugin>();
    std::shared_ptr<OdbcHelper> odbc_helper_ = std::make_shared<OdbcHelper>(std::make_shared<RdsLibLoader>(), nullptr);
    std::shared_ptr<ConcurrentMap<std::string, BlueGreenStatus>> status_cache_ =
        std::make_shared<ConcurrentMap<std::string, BlueGreenStatus>>();
    ENV env_;
    DBC owner_dbc_;
    DBC internal_dbc_;
};

TEST_F(SubstituteConnectRoutingTest, InternalDbc_ConnectsThroughTheOwnersChain) {
    SubstituteConnectRouting route(BLUE_HOST, BlueGreenRole::SOURCE, HostInfo(GREEN_HOST, PORT), {});

    EXPECT_EQ(SQL_SUCCESS, route.Connect(&internal_dbc_, HostInfo(BLUE_HOST), odbc_helper_, status_cache_, OwnerChain()));

    EXPECT_EQ(&internal_dbc_, recording_plugin_->connected_dbc);
    EXPECT_EQ(GREEN_HOST, recording_plugin_->server);
    EXPECT_EQ(std::to_string(PORT), recording_plugin_->port);
}

TEST_F(SubstituteConnectRoutingTest, InternalDbcWithIamAndIpHost_ConnectsThroughTheOwnersChain) {
    internal_dbc_.conn_attr.insert_or_assign(KEY_AUTH_TYPE, VALUE_AUTH_IAM);
    std::string notified_iam_host;
    SubstituteConnectRouting route(BLUE_HOST, BlueGreenRole::SOURCE, HostInfo(GREEN_IP, PORT), {HostInfo(GREEN_HOST, PORT)},
        [&notified_iam_host](const std::string& iam_host) { notified_iam_host = iam_host; });

    EXPECT_EQ(SQL_SUCCESS, route.Connect(&internal_dbc_, HostInfo(BLUE_HOST), odbc_helper_, status_cache_, OwnerChain()));

    EXPECT_EQ(&internal_dbc_, recording_plugin_->connected_dbc);
    EXPECT_EQ(GREEN_IP, recording_plugin_->server);
    EXPECT_EQ(GREEN_HOST, recording_plugin_->iam_host);
    EXPECT_TRUE(recording_plugin_->monitoring_conn);
    EXPECT_EQ(GREEN_HOST, notified_iam_host);
}

// Without a chain the route fails with an error the Blue/Green plugin reports, instead of crashing
TEST_F(SubstituteConnectRoutingTest, NoChain_ThrowsWithoutConnecting) {
    SubstituteConnectRouting route(BLUE_HOST, BlueGreenRole::SOURCE, HostInfo(GREEN_HOST, PORT), {});

    EXPECT_THROW(route.Connect(&internal_dbc_, HostInfo(BLUE_HOST), odbc_helper_, status_cache_, nullptr), std::runtime_error);

    EXPECT_EQ(nullptr, recording_plugin_->connected_dbc);
    EXPECT_EQ(BLUE_HOST, internal_dbc_.conn_attr.at(KEY_SERVER));
}
