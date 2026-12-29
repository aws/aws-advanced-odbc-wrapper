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

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "failover_mock_objects.h"

#include "../../driver/dialect/dialect_aurora_db_cluster_group.h"
#include "../../driver/dialect/dialect_aurora_mysql.h"
#include "../../driver/dialect/dialect_aurora_postgres.h"
#include "../../driver/host_list_providers/host_list_provider.h"
#include "../../driver/odbcapi.h"
#include "../../driver/util/odbc_helper.h"

class FailoverPluginTest : public ::testing::Test {};

TEST_F(FailoverPluginTest, TopologyMonitorReferenceCountingTest) {
    const std::string cluster_id = "test-cluster";

    auto mock_lib_loader = std::make_shared<FailoverMockRdsLibLoader>();
    auto mock_plugin_service = std::make_shared<FailoverMockPluginService>();

    ENV env;
    env.driver_lib_loader = mock_lib_loader;

    DBC* dbc = new DBC();
    dbc->env = &env;
    dbc->conn_attr[KEY_CLUSTER_ID] = cluster_id;
    dbc->plugin_service = mock_plugin_service;

    {
        FailoverPlugin plugin1(dbc, nullptr);
        FailoverPlugin plugin2(dbc, nullptr);
    }

    delete dbc;
}

namespace {

const std::string OLD_WRITER = "instance-1.xyz.us-east-2.rds.amazonaws.com";
const std::string NEW_WRITER = "instance-2.xyz.us-east-2.rds.amazonaws.com";

// The topology right after a failover, before the monitor has seen it: the old writer is still listed as the writer.
const std::vector<HostInfo> STALE_TOPOLOGY = {
    HostInfo(OLD_WRITER, 5432, UP, WRITER),
    HostInfo(NEW_WRITER, 5432, UP, READER),
};
const std::vector<HostInfo> UPDATED_TOPOLOGY = {
    HostInfo(OLD_WRITER, 5432, UP, READER),
    HostInfo(NEW_WRITER, 5432, UP, WRITER),
};

// GetNodeId binds a column and fetches it. Fill the bound buffer with an instance id.
SQLTCHAR* bound_node_id = nullptr;
int stmt_token = 0;

SQLRETURN FakeAllocHandle(SQLSMALLINT /* HandleType */, SQLHANDLE /* InputHandle */, SQLHANDLE* OutputHandlePtr) {
    *OutputHandlePtr = &stmt_token;
    return SQL_SUCCESS;
}

SQLRETURN FakeBindCol(SQLHSTMT /* StatementHandle */, SQLUSMALLINT /* ColumnNumber */, SQLSMALLINT /* TargetType */,
    SQLPOINTER TargetValuePtr, SQLLEN /* BufferLength */, SQLLEN* /* StrLen_or_IndPtr */) {
    bound_node_id = static_cast<SQLTCHAR*>(TargetValuePtr);
    return SQL_SUCCESS;
}

SQLRETURN FakeFetch(SQLHSTMT /* StatementHandle */) {
    const std::string node_id = "instance";
    for (size_t i = 0; i < node_id.size(); i++) {
        bound_node_id[i] = static_cast<SQLTCHAR>(node_id[i]);
    }
    return SQL_SUCCESS;
}

SQLRETURN FakeFreeHandle(SQLSMALLINT /* HandleType */, SQLHANDLE /* Handle */) {
    return SQL_SUCCESS;
}

class NodeIdRdsLibLoader : public RdsLibLoader {
public:
    RdsPlatform::FuncHandle GetFunction(const std::string& function_name) override {
        if (function_name == RdsFuncNames::AllocHandle) {
            return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeAllocHandle);
        }
        if (function_name == RdsFuncNames::BindCol) {
            return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeBindCol);
        }
        if (function_name == RdsFuncNames::Fetch) {
            return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeFetch);
        }
        if (function_name == RdsFuncNames::FreeHandle) {
            return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeFreeHandle);
        }
        return nullptr;
    }
};

class FailoverWriterTestOdbcHelper : public OdbcHelper {
public:
    FailoverWriterTestOdbcHelper() : OdbcHelper(std::make_shared<RdsLibLoader>(), nullptr) {}
    using OdbcHelper::Disconnect;

    void Disconnect(DBC* dbc) override {
        dbc->wrapped_dbc = SQL_NULL_HDBC;
        dbc->conn_status = CONN_NOT_CONNECTED;
    }

    RdsLibResult ExecDirect(const SQLHSTMT* /* stmt */, const std::string& /* query */) override {
        return { .fn_load_success = true, .fn_result = SQL_SUCCESS };
    }
};

// Records each connection attempt and connects to any host.
class RecordingConnectPlugin : public BasePlugin {
public:
    SQLRETURN Connect(SQLHDBC ConnectionHandle, SQLHWND /* WindowHandle */, SQLTCHAR* /* OutConnectionString */,
        SQLSMALLINT /* BufferLength */, SQLSMALLINT* /* StringLengthPtr */, SQLUSMALLINT /* DriverCompletion */) override {
        DBC* dbc = static_cast<DBC*>(ConnectionHandle);
        attempts.push_back(dbc->conn_attr.at(KEY_SERVER));
        dbc->wrapped_dbc = &connection_token_;
        dbc->conn_status = CONN_CONNECTED;
        return SQL_SUCCESS;
    }

    std::vector<std::string> attempts;

private:
    int connection_token_ = 0;
};

// Reports each instance's actual role, which can differ from its role in the cached topology.
class ActualRoleHostListProvider : public HostListProvider {
public:
    explicit ActualRoleHostListProvider(std::map<std::string, HOST_ROLE> roles)
        : HostListProvider("test-cluster"), roles_(std::move(roles)) {}

    HOST_ROLE GetConnectionRole(SQLHDBC hdbc) override {
        return roles_.at(static_cast<DBC*>(hdbc)->conn_attr.at(KEY_SERVER));
    }

private:
    std::map<std::string, HOST_ROLE> roles_;
};

// Reports each instance's roles in order, then keeps reporting the last one. Lets a role query fail and then succeed.
class SequencedRoleHostListProvider : public HostListProvider {
public:
    explicit SequencedRoleHostListProvider(std::map<std::string, std::vector<HOST_ROLE>> roles)
        : HostListProvider("test-cluster"), roles_(std::move(roles)) {}

    HOST_ROLE GetConnectionRole(SQLHDBC hdbc) override {
        const std::string host = static_cast<DBC*>(hdbc)->conn_attr.at(KEY_SERVER);
        const std::vector<HOST_ROLE>& sequence = roles_.at(host);
        const size_t call = calls_[host]++;
        return sequence[std::min(call, sequence.size() - 1)];
    }

private:
    std::map<std::string, std::vector<HOST_ROLE>> roles_;
    std::map<std::string, size_t> calls_;
};

class FirstHostSelector : public HostSelector {
public:
    HostInfo GetHost(std::vector<HostInfo> hosts, bool /* is_writer */, std::unordered_map<std::string, std::string> /* properties */) override {
        if (hosts.empty()) {
            throw std::runtime_error("No hosts");
        }
        return hosts.front();
    }
};

class WriterHostSelector : public HostSelector {
public:
    HostInfo GetHost(std::vector<HostInfo> hosts, bool is_writer, std::unordered_map<std::string, std::string> /* properties */) override {
        for (const HostInfo& host : hosts) {
            if (host.IsHostWriter() == is_writer) {
                return host;
            }
        }
        throw std::runtime_error("No host with the requested role");
    }
};

// Serves the topologies in order and then keeps serving the last one, as the monitor updates the cache over time.
class FailoverWriterTestPluginService : public PluginService {
public:
    FailoverWriterTestPluginService()
        : test_dialect_(std::make_shared<Dialect>()),
          test_host_selector_(std::make_shared<WriterHostSelector>()),
          test_odbc_helper_(std::make_shared<FailoverWriterTestOdbcHelper>()) {}

    void ForceRefreshHosts(bool verify_writer, std::chrono::milliseconds /* timeout_ms */) override {
        force_refresh_verify_writer.push_back(verify_writer);
    }
    std::vector<HostInfo> GetFilteredHosts() override {
        if (topologies.empty()) {
            return {};
        }
        return topologies[std::min(topology_reads++, topologies.size() - 1)];
    }
    std::shared_ptr<HostListProvider> GetHostListProvider() override { return host_list_provider; }
    std::shared_ptr<HostSelector> GetHostSelector() override { return test_host_selector_; }
    void SetHostSelector(const std::shared_ptr<HostSelector>& selector) { test_host_selector_ = selector; }
    void SetDialect(const std::shared_ptr<Dialect>& dialect) { test_dialect_ = dialect; }
    std::shared_ptr<Dialect> GetDialect() override { return test_dialect_; }
    std::shared_ptr<OdbcHelper> GetOdbcHelper() override { return test_odbc_helper_; }
    std::string GetClusterId() override { return "test-cluster"; }
    HostInfo GetTemplateHostInfo() override { return HostInfo("?.xyz.us-east-2.rds.amazonaws.com", 5432); }
    void SetCurrentHostInfo(const HostInfo& info) override { current_host = info; }

    std::vector<std::vector<HostInfo>> topologies;
    size_t topology_reads = 0;
    std::vector<bool> force_refresh_verify_writer;
    std::shared_ptr<HostListProvider> host_list_provider;
    std::optional<HostInfo> current_host;

private:
    std::shared_ptr<Dialect> test_dialect_;
    std::shared_ptr<HostSelector> test_host_selector_;
    std::shared_ptr<OdbcHelper> test_odbc_helper_;
};

class TestFailoverPlugin : public FailoverPlugin {
public:
    using FailoverPlugin::FailoverPlugin;
    using FailoverPlugin::FailoverWriter;
    using FailoverPlugin::FailoverReader;
    using FailoverPlugin::CheckShouldFailover;
};

}  // namespace

class FailoverWriterTest : public ::testing::Test {
protected:
    void SetUp() override {
        env_.driver_lib_loader = std::make_shared<NodeIdRdsLibLoader>();
        service_ = std::make_shared<FailoverWriterTestPluginService>();
        service_->host_list_provider = std::make_shared<ActualRoleHostListProvider>(
            std::map<std::string, HOST_ROLE>{{OLD_WRITER, READER}, {NEW_WRITER, WRITER}});

        dbc_.env = &env_;
        dbc_.conn_status = CONN_NOT_CONNECTED;
        dbc_.transaction_status = TRANSACTION_CLOSED;
        dbc_.plugin_service = service_;
        dbc_.plugin_head = &connect_plugin_;
        dbc_.conn_attr[KEY_FAILOVER_MODE] = VALUE_FAILOVER_MODE_STRICT_WRITER;
    }

    std::unique_ptr<TestFailoverPlugin> CreatePlugin(const std::chrono::milliseconds failover_timeout) {
        dbc_.conn_attr[KEY_FAILOVER_TIMEOUT] = std::to_string(failover_timeout.count());
        return std::make_unique<TestFailoverPlugin>(&dbc_, nullptr);
    }

    bool IsConnected() const {
        return dbc_.wrapped_dbc != SQL_NULL_HDBC && dbc_.conn_status == CONN_CONNECTED;
    }

    ENV env_;
    DBC dbc_;
    RecordingConnectPlugin connect_plugin_;
    std::shared_ptr<FailoverWriterTestPluginService> service_;
};

// The cached topology still names the old writer, which is now a reader.
// Failover keeps reading the topology until it names the new writer.
TEST_F(FailoverWriterTest, StaleTopology_RetriesUntilNewWriter) {
    service_->topologies = {STALE_TOPOLOGY, STALE_TOPOLOGY, UPDATED_TOPOLOGY};
    const auto plugin = CreatePlugin(std::chrono::seconds(10));

    EXPECT_TRUE(plugin->FailoverWriter(&dbc_));

    EXPECT_EQ(std::vector<bool>{true}, service_->force_refresh_verify_writer);
    EXPECT_EQ((std::vector<std::string>{OLD_WRITER, OLD_WRITER, NEW_WRITER}), connect_plugin_.attempts);
    EXPECT_TRUE(IsConnected());
    EXPECT_EQ(NEW_WRITER, dbc_.conn_attr.at(KEY_SERVER));
    ASSERT_TRUE(service_->current_host.has_value());
    EXPECT_EQ(NEW_WRITER, service_->current_host->GetHost());
}

// The topology never names the new writer. Failover fails at the timeout
// and does not leave the connection open on the reader.
TEST_F(FailoverWriterTest, OnlyReaderFound_DisconnectsAndFailsAtTimeout) {
    service_->topologies = {STALE_TOPOLOGY};
    constexpr std::chrono::milliseconds failover_timeout(300);
    const auto plugin = CreatePlugin(failover_timeout);

    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(plugin->FailoverWriter(&dbc_));
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_GE(elapsed, failover_timeout);
    EXPECT_GT(connect_plugin_.attempts.size(), 1u);
    for (const std::string& host : connect_plugin_.attempts) {
        EXPECT_EQ(OLD_WRITER, host);
    }
    EXPECT_FALSE(IsConnected());
    EXPECT_FALSE(service_->current_host.has_value());
}

// An Aurora DB cluster group routing endpoint's dialect classifies network errors as its engine does, but has no
// topology, so failover has no host to go to. The error is returned as it is, instead of after the failover timeout.
TEST_F(FailoverWriterTest, NoTopologyDialect_NetworkErrorDoesNotFailover) {
    for (const std::shared_ptr<Dialect>& dialect : std::vector<std::shared_ptr<Dialect>>{
             std::make_shared<DialectAuroraDbClusterGroupPostgres>(),
             std::make_shared<DialectAuroraDbClusterGroupMySql>()}) {
        service_->SetDialect(dialect);
        const auto plugin = CreatePlugin(std::chrono::seconds(1));
        ASSERT_TRUE(dialect->IsSqlStateNetworkError("08S01"));
        EXPECT_FALSE(plugin->CheckShouldFailover("08S01"));
        EXPECT_FALSE(plugin->CheckShouldFailover("42P01"));
    }
}

TEST_F(FailoverWriterTest, TopologyDialect_NetworkErrorFailsOver) {
    service_->SetDialect(std::make_shared<DialectAuroraPostgres>());
    const auto postgres_plugin = CreatePlugin(std::chrono::seconds(1));
    EXPECT_TRUE(postgres_plugin->CheckShouldFailover("08S01"));
    EXPECT_FALSE(postgres_plugin->CheckShouldFailover("42P01"));

    service_->SetDialect(std::make_shared<DialectAuroraMySql>());
    const auto mysql_plugin = CreatePlugin(std::chrono::seconds(1));
    EXPECT_TRUE(mysql_plugin->CheckShouldFailover("HY000"));
    EXPECT_FALSE(mysql_plugin->CheckShouldFailover("42S02"));
}

class FailoverReaderTest : public FailoverWriterTest {
protected:
    void SetUp() override {
        FailoverWriterTest::SetUp();
        service_->SetHostSelector(std::make_shared<FirstHostSelector>());
    }

    void UseRoles(std::map<std::string, std::vector<HOST_ROLE>> roles) {
        service_->host_list_provider = std::make_shared<SequencedRoleHostListProvider>(std::move(roles));
    }
};

// The role query fails on the first reader, so STRICT_READER disconnects it and the original writer is not accepted
// when its role is unknown. The reader is retried on the next pass.
TEST_F(FailoverReaderTest, StrictReader_UnknownReaderRole_RetriesHost) {
    dbc_.conn_attr[KEY_FAILOVER_MODE] = VALUE_FAILOVER_MODE_STRICT_READER;
    service_->topologies = {UPDATED_TOPOLOGY};  // OLD_WRITER is a reader, NEW_WRITER is the writer
    UseRoles({{OLD_WRITER, {UNKNOWN, READER}}, {NEW_WRITER, {WRITER}}});
    const auto plugin = CreatePlugin(std::chrono::seconds(10));

    EXPECT_TRUE(plugin->FailoverReader(&dbc_));

    EXPECT_EQ((std::vector<std::string>{OLD_WRITER, NEW_WRITER, OLD_WRITER}), connect_plugin_.attempts);
    EXPECT_TRUE(IsConnected());
    ASSERT_TRUE(service_->current_host.has_value());
    EXPECT_EQ(OLD_WRITER, service_->current_host->GetHost());
}

// Without STRICT_READER, a reader whose role cannot be determined is still not accepted.
TEST_F(FailoverReaderTest, ReaderOrWriter_UnknownRoles_NotAccepted) {
    dbc_.conn_attr[KEY_FAILOVER_MODE] = VALUE_FAILOVER_MODE_READER_OR_WRITER;
    service_->topologies = {UPDATED_TOPOLOGY};
    UseRoles({{OLD_WRITER, {UNKNOWN}}, {NEW_WRITER, {UNKNOWN}}});
    const auto plugin = CreatePlugin(std::chrono::milliseconds(300));

    EXPECT_FALSE(plugin->FailoverReader(&dbc_));

    EXPECT_GT(connect_plugin_.attempts.size(), 2u);
    EXPECT_FALSE(IsConnected());
    EXPECT_FALSE(service_->current_host.has_value());
}

// The original writer is only tried as a demoted reader. STRICT_READER does not accept it while its role is unknown.
TEST_F(FailoverReaderTest, StrictReader_UnknownOriginalWriterRole_NotAccepted) {
    dbc_.conn_attr[KEY_FAILOVER_MODE] = VALUE_FAILOVER_MODE_STRICT_READER;
    service_->topologies = {{HostInfo(OLD_WRITER, 5432, UP, WRITER)}};
    UseRoles({{OLD_WRITER, {UNKNOWN}}});
    const auto plugin = CreatePlugin(std::chrono::milliseconds(300));

    EXPECT_FALSE(plugin->FailoverReader(&dbc_));

    EXPECT_GT(connect_plugin_.attempts.size(), 1u);
    EXPECT_FALSE(IsConnected());
    EXPECT_FALSE(service_->current_host.has_value());
}

// The original writer is retried after an unknown role and accepted once it reports it was demoted to a reader.
TEST_F(FailoverReaderTest, UnknownOriginalWriterRole_RetriesUntilDemoted) {
    dbc_.conn_attr[KEY_FAILOVER_MODE] = VALUE_FAILOVER_MODE_STRICT_READER;
    service_->topologies = {{HostInfo(OLD_WRITER, 5432, UP, WRITER)}};
    UseRoles({{OLD_WRITER, {UNKNOWN, READER}}});
    const auto plugin = CreatePlugin(std::chrono::seconds(10));

    EXPECT_TRUE(plugin->FailoverReader(&dbc_));

    EXPECT_EQ((std::vector<std::string>{OLD_WRITER, OLD_WRITER}), connect_plugin_.attempts);
    EXPECT_TRUE(IsConnected());
    ASSERT_TRUE(service_->current_host.has_value());
    EXPECT_EQ(OLD_WRITER, service_->current_host->GetHost());
}
