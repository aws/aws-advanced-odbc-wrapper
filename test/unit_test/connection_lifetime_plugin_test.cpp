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

#include <array>
#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/error.h"
#include "../../driver/host_info.h"
#include "../../driver/host_list_providers/host_list_provider.h"
#include "../../driver/odbcapi.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/plugin/aurora_initial_connection_strategy/aurora_initial_connection_strategy_plugin.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/plugin/connection_lifetime/connection_lifetime_plugin.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/plugin/failover/failover_plugin.h"
#include "../../driver/util/attribute_validator.h"
#include "../../driver/util/connection_lifetime_tracker.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"

namespace {
    const std::string CONFIGURED_HOST = "database-1.cluster-xyz.us-east-2.rds.amazonaws.com";
    const std::string INSTANCE_HOST = "instance-2.xyz.us-east-2.rds.amazonaws.com";
    const std::string CONFIGURED_PORT = "5432";
    constexpr std::chrono::milliseconds LIFETIME{1000};

    // Base driver calls the plugin makes itself: it disconnects and frees connection handles.
    std::vector<SQLHDBC> disconnected_handles;
    std::vector<SQLHANDLE> freed_handles;

    SQLRETURN FakeDisconnect(SQLHDBC ConnectionHandle) {
        disconnected_handles.push_back(ConnectionHandle);
        return SQL_SUCCESS;
    }

    SQLRETURN FakeFreeHandle(SQLSMALLINT HandleType, SQLHANDLE Handle) {
        if (HandleType == SQL_HANDLE_DBC) {
            freed_handles.push_back(Handle);
        }
        return SQL_SUCCESS;
    }

    class LifetimeTestLibLoader : public RdsLibLoader {
    public:
        RdsPlatform::FuncHandle GetFunction(const std::string& function_name) override {
            if (function_name == RdsFuncNames::Disconnect) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeDisconnect);
            }
            if (function_name == RdsFuncNames::FreeHandle) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeFreeHandle);
            }
            return nullptr;
        }
    };

    // Disconnects the way OdbcHelper does, without a base driver: statement handles go, the connection handle is nulled.
    class LifetimeTestOdbcHelper : public OdbcHelper {
    public:
        LifetimeTestOdbcHelper() : OdbcHelper(std::make_shared<RdsLibLoader>(), nullptr) {}
        using OdbcHelper::Disconnect;
        using OdbcHelper::GetSqlStateAndLogMessage;

        void Disconnect(DBC* dbc) override {
            helper_disconnected.push_back(dbc->wrapped_dbc);
            for (STMT* stmt : dbc->stmt_list) {
                stmt->wrapped_stmt = SQL_NULL_HSTMT;
            }
            dbc->wrapped_dbc = SQL_NULL_HDBC;
        }

        std::string GetSqlStateAndLogMessage(DBC* /* dbc */, std::string& out_message) override {
            out_message = cause_message;
            return cause_state;
        }

        std::vector<SQLHDBC> helper_disconnected;
        std::string cause_state;
        std::string cause_message;
    };

    class LifetimeTestHostListProvider : public HostListProvider {
    public:
        LifetimeTestHostListProvider() : HostListProvider("test-cluster") {}
        HostInfo GetConnectionInfo(SQLHDBC hdbc) override {
            return HostInfo(static_cast<DBC*>(hdbc)->conn_attr.at(KEY_SERVER), 5432);
        }
    };

    class LifetimeTestPluginService : public PluginService {
    public:
        explicit LifetimeTestPluginService(std::map<std::string, std::string> original_conn_attr)
            : original_conn_attr_(std::move(original_conn_attr)) {}

        std::map<std::string, std::string> GetOriginalConnAttr() override { return original_conn_attr_; }
        std::shared_ptr<OdbcHelper> GetOdbcHelper() override { return odbc_helper; }
        std::shared_ptr<HostListProvider> GetHostListProvider() override { return host_list_provider; }
        void SetCurrentHostInfo(const HostInfo& info) override { current_hosts.push_back(info); }

        std::shared_ptr<LifetimeTestOdbcHelper> odbc_helper = std::make_shared<LifetimeTestOdbcHelper>();
        std::shared_ptr<HostListProvider> host_list_provider = std::make_shared<LifetimeTestHostListProvider>();
        std::vector<HostInfo> current_hosts;

    private:
        std::map<std::string, std::string> original_conn_attr_;
    };

    // Stands in for the rest of the chain: each connect gets a new base connection handle, each execute is counted.
    class FakeNextPlugin : public BasePlugin {
    public:
        SQLRETURN Connect(SQLHDBC ConnectionHandle, SQLHWND /* WindowHandle */, SQLTCHAR* /* OutConnectionString */,
            SQLSMALLINT /* BufferLength */, SQLSMALLINT* /* StringLengthPtr */, SQLUSMALLINT /* DriverCompletion */) override {
            DBC* dbc = static_cast<DBC*>(ConnectionHandle);
            connect_servers.push_back(dbc->conn_attr.at(KEY_SERVER));
            if (throw_on_connect) {
                throw std::runtime_error("token request timed out");
            }
            // The default plugin allocates the handle before the base driver's connect can fail
            if (!dbc->wrapped_dbc) {
                dbc->wrapped_dbc = &handles_.at(next_handle_++);
            }
            if (fail_connect) {
                return SQL_ERROR;
            }
            // Instances behind a cluster endpoint: the connect ends up with SERVER set to one of them
            dbc->conn_attr.insert_or_assign(KEY_SERVER, INSTANCE_HOST);
            dbc->conn_status = CONN_CONNECTED;
            dbc->transaction_status = dbc->auto_commit ? TRANSACTION_CLOSED : TRANSACTION_OPEN;
            return SQL_SUCCESS;
        }

        SQLRETURN Execute(SQLHSTMT StatementHandle, SQLTCHAR* /* StatementText */, SQLINTEGER /* TextLength */) override {
            const STMT* stmt = static_cast<STMT*>(StatementHandle);
            executed_on.push_back(stmt->dbc->wrapped_dbc);
            return execute_result;
        }

        std::vector<std::string> connect_servers;
        std::vector<SQLHDBC> executed_on;
        bool fail_connect = false;
        bool throw_on_connect = false;
        SQLRETURN execute_result = SQL_SUCCESS;

    private:
        std::array<int, 16> handles_{};
        std::size_t next_handle_ = 0;
    };

    // The chain is linked through a protected member; a derived class may name it.
    class ChainPeek : public BasePlugin {
    public:
        static BasePlugin* Next(BasePlugin* plugin) {
            return (plugin->*(&ChainPeek::next_plugin_)).get();
        }
    };

    // Statement text in the chain's character width
    class SqlText {
    public:
        explicit SqlText(const std::string& text) {
#if UNICODE
            buffer_ = ConvertUTF8ToUTF16(text);
#else
            buffer_ = text;
#endif
        }
        SQLTCHAR* Get() { return reinterpret_cast<SQLTCHAR*>(buffer_.data()); }

    private:
#if UNICODE
        std::vector<uint16_t> buffer_;
#else
        std::string buffer_;
#endif
    };

    std::map<std::string, std::string> LifetimeAttributes(const std::string& action) {
        std::map<std::string, std::string> attributes = {
            {KEY_SERVER, CONFIGURED_HOST},
            {KEY_PORT, CONFIGURED_PORT},
            {KEY_ENABLE_CONNECTION_LIFETIME, VALUE_BOOL_TRUE},
            {KEY_CONNECTION_LIFETIME_MS, std::to_string(LIFETIME.count())},
        };
        if (!action.empty()) {
            attributes.insert_or_assign(KEY_CONNECTION_LIFETIME_ACTION, action);
        }
        return attributes;
    }
}  // namespace

class ConnectionLifetimePluginTest : public testing::Test {
protected:
    ENV* env_ = nullptr;
    DBC* dbc_ = nullptr;
    STMT* stmt_ = nullptr;
    DESC* desc_ = nullptr;
    std::shared_ptr<LifetimeTestPluginService> service_;
    std::shared_ptr<FakeNextPlugin> next_;
    std::shared_ptr<ConnectionLifetimeTracker> tracker_;
    std::shared_ptr<ConnectionLifetimePlugin> plugin_;
    int base_stmt_stand_in_ = 0;
    int base_desc_stand_in_ = 0;

    std::chrono::steady_clock::time_point steady_now_{std::chrono::hours(1000)};
    std::chrono::system_clock::time_point system_now_{std::chrono::hours(1000)};

    void SetUp() override {
        disconnected_handles.clear();
        freed_handles.clear();
        env_ = new ENV();
        env_->driver_lib_loader = std::make_shared<LifetimeTestLibLoader>();
        dbc_ = new DBC();
        dbc_->env = env_;
        stmt_ = new STMT();
        stmt_->dbc = dbc_;
        dbc_->stmt_list.push_back(stmt_);
        desc_ = new DESC();
        dbc_->desc_list.push_back(desc_);
        tracker_ = std::make_shared<ConnectionLifetimeTracker>(
            LIFETIME, [this] { return steady_now_; }, [this] { return system_now_; });
        next_ = std::make_shared<FakeNextPlugin>();
    }

    void TearDown() override {
        plugin_.reset();
        for (const STMT* stmt : dbc_->stmt_list) {
            delete stmt;
        }
        for (const DESC* desc : dbc_->desc_list) {
            delete desc;
        }
        dbc_->plugin_head = nullptr;
        delete dbc_;
        delete env_;
    }

    void Build(const std::string& action) {
        dbc_->conn_attr = LifetimeAttributes(action);
        service_ = std::make_shared<LifetimeTestPluginService>(dbc_->conn_attr);
        dbc_->plugin_service = service_;
        plugin_ = std::make_shared<ConnectionLifetimePlugin>(dbc_, next_, tracker_);
        dbc_->plugin_head = plugin_.get();
    }

    // Connects through the plugin, as the application's SQLDriverConnect does
    void Connect() {
        ASSERT_EQ(SQL_SUCCESS, plugin_->Connect(dbc_, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
        stmt_->wrapped_stmt = &base_stmt_stand_in_;
        desc_->wrapped_desc = &base_desc_stand_in_;
    }

    void Advance(std::chrono::milliseconds by) {
        steady_now_ += by;
        system_now_ += by;
    }

    SQLRETURN Execute(const std::string& query = "SELECT 1") {
        SqlText text(query);
        return plugin_->Execute(stmt_, text.Get(), SQL_NTS);
    }

    std::string StmtState() const { return stmt_->err ? stmt_->err->sqlstate : ""; }
    std::string StmtMessage() const { return stmt_->err ? stmt_->err->error_msg : ""; }
};

// Configuration

TEST_F(ConnectionLifetimePluginTest, MissingLifetime_IsRejected) {
    dbc_->conn_attr = LifetimeAttributes("");
    dbc_->conn_attr.erase(KEY_CONNECTION_LIFETIME_MS);
    try {
        ConnectionLifetimePlugin plugin(dbc_, next_);
        FAIL() << "A missing lifetime was accepted";
    } catch (const std::runtime_error& ex) {
        EXPECT_EQ("CONNECTION_LIFETIME_MS is required when ENABLE_CONNECTION_LIFETIME=1. Set it to the most "
                  "milliseconds a connection is used for.", std::string(ex.what()));
    }
}

TEST_F(ConnectionLifetimePluginTest, InvalidLifetime_IsRejected) {
    for (const std::string value : {"0", "-1", "abc", "10s", "2147483648", ""}) {
        std::map<std::string, std::string> attributes = LifetimeAttributes("");
        attributes.insert_or_assign(KEY_CONNECTION_LIFETIME_MS, value);
        EXPECT_THROW(ConnectionLifetimePlugin::ParseLifetime(attributes), std::runtime_error) << value;
    }
}

TEST_F(ConnectionLifetimePluginTest, ValidLifetime_IsParsed) {
    std::map<std::string, std::string> attributes = LifetimeAttributes("");
    attributes.insert_or_assign(KEY_CONNECTION_LIFETIME_MS, "1");
    EXPECT_EQ(std::chrono::milliseconds(1), ConnectionLifetimePlugin::ParseLifetime(attributes));
    attributes.insert_or_assign(KEY_CONNECTION_LIFETIME_MS, "2147483647");
    EXPECT_EQ(std::chrono::milliseconds(2147483647), ConnectionLifetimePlugin::ParseLifetime(attributes));
}

TEST_F(ConnectionLifetimePluginTest, Action_DefaultsToReconnect_AndIgnoresCase) {
    EXPECT_EQ(ConnectionLifetimeAction::RECONNECT, ConnectionLifetimePlugin::ParseAction(LifetimeAttributes("")));
    EXPECT_EQ(ConnectionLifetimeAction::RECONNECT, ConnectionLifetimePlugin::ParseAction(LifetimeAttributes("Reconnect")));
    EXPECT_EQ(ConnectionLifetimeAction::CLOSE, ConnectionLifetimePlugin::ParseAction(LifetimeAttributes("CLOSE")));
    EXPECT_EQ(ConnectionLifetimeAction::CLOSE, ConnectionLifetimePlugin::ParseAction(LifetimeAttributes("close")));
}

TEST_F(ConnectionLifetimePluginTest, InvalidAction_IsRejected) {
    try {
        ConnectionLifetimePlugin::ParseAction(LifetimeAttributes("RESTART"));
        FAIL() << "An invalid action was accepted";
    } catch (const std::runtime_error& ex) {
        EXPECT_EQ("CONNECTION_LIFETIME_ACTION=RESTART is not valid. Use RECONNECT or CLOSE.", std::string(ex.what()));
    }
}

TEST_F(ConnectionLifetimePluginTest, AttributeValidator_RejectsLifetimeBelowOne) {
    EXPECT_TRUE(AttributeValidator::ValidateMap({{KEY_CONNECTION_LIFETIME_MS, "0"}}).contains(KEY_CONNECTION_LIFETIME_MS));
    EXPECT_TRUE(AttributeValidator::ValidateMap({{KEY_CONNECTION_LIFETIME_MS, "-5"}}).contains(KEY_CONNECTION_LIFETIME_MS));
    EXPECT_TRUE(AttributeValidator::ValidateMap({{KEY_CONNECTION_LIFETIME_MS, "1"}}).empty());
}

// Expiry

TEST_F(ConnectionLifetimePluginTest, BeforeTheLifetime_TheStatementRuns) {
    Build("");
    Connect();
    const SQLHDBC first = dbc_->wrapped_dbc;
    Advance(LIFETIME - std::chrono::milliseconds(1));

    EXPECT_EQ(SQL_SUCCESS, Execute());
    EXPECT_EQ(std::vector<SQLHDBC>{first}, next_->executed_on);
    EXPECT_EQ(1u, next_->connect_servers.size());
    EXPECT_EQ(first, dbc_->wrapped_dbc);
}

TEST_F(ConnectionLifetimePluginTest, AtTheLifetime_TheConnectionIsReplaced) {
    Build("");
    Connect();
    Advance(LIFETIME);

    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08S02", StmtState());
    EXPECT_EQ(2u, next_->connect_servers.size());
}

// On some platforms the steady clock stops while the machine sleeps; the system clock keeps counting.
TEST_F(ConnectionLifetimePluginTest, SleepCountsTowardTheLifetime) {
    Build("");
    Connect();
    system_now_ += LIFETIME;

    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08S02", StmtState());
}

// RECONNECT

TEST_F(ConnectionLifetimePluginTest, Reconnect_ReplacesTheConnection_WithoutRunningTheStatement) {
    Build("RECONNECT");
    Connect();
    const SQLHDBC expired = dbc_->wrapped_dbc;
    // A failover or the initial connection strategy left the connection on an instance
    ASSERT_EQ(INSTANCE_HOST, dbc_->conn_attr.at(KEY_SERVER));
    dbc_->conn_attr.insert_or_assign(KEY_PORT, "6543");
    Advance(LIFETIME);

    EXPECT_EQ(SQL_ERROR, Execute());

    EXPECT_TRUE(next_->executed_on.empty());
    ASSERT_EQ(2u, next_->connect_servers.size());
    EXPECT_EQ(CONFIGURED_HOST, next_->connect_servers.back());
    EXPECT_NE(nullptr, dbc_->wrapped_dbc);
    EXPECT_NE(expired, dbc_->wrapped_dbc);
    EXPECT_EQ(CONFIGURED_PORT, dbc_->conn_attr.at(KEY_PORT));
    EXPECT_EQ(CONN_CONNECTED, dbc_->conn_status);
    EXPECT_EQ(std::vector<SQLHDBC>{expired}, service_->odbc_helper->helper_disconnected);
    EXPECT_EQ(std::vector<SQLHANDLE>{expired}, freed_handles);
    EXPECT_FALSE(tracker_->IsTracked(expired));

    EXPECT_EQ("08S02", StmtState());
    EXPECT_EQ("The active connection has changed because it reached its maximum lifetime (CONNECTION_LIFETIME_MS=1000). "
              "The statement was not run. Please re-configure session state if required and run it again.", StmtMessage());
    EXPECT_EQ(nullptr, stmt_->wrapped_stmt);
    ASSERT_TRUE(desc_->err);
    EXPECT_EQ("08S02", desc_->err->sqlstate);
    EXPECT_EQ(nullptr, desc_->wrapped_desc);
    ASSERT_EQ(1u, service_->current_hosts.size());
    EXPECT_EQ(INSTANCE_HOST, service_->current_hosts.back().GetHost());

    // The application runs the statement again, on the new connection
    const SQLHDBC replacement = dbc_->wrapped_dbc;
    EXPECT_EQ(SQL_SUCCESS, Execute());
    EXPECT_EQ(std::vector<SQLHDBC>{replacement}, next_->executed_on);
}

TEST_F(ConnectionLifetimePluginTest, Reconnect_RestartsTheLifetime) {
    Build("RECONNECT");
    Connect();
    Advance(LIFETIME);
    ASSERT_EQ(SQL_ERROR, Execute());
    const SQLHDBC replacement = dbc_->wrapped_dbc;

    Advance(LIFETIME - std::chrono::milliseconds(1));
    EXPECT_EQ(SQL_SUCCESS, Execute());
    EXPECT_EQ(replacement, dbc_->wrapped_dbc);

    Advance(std::chrono::milliseconds(1));
    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08S02", StmtState());
    EXPECT_NE(replacement, dbc_->wrapped_dbc);
    EXPECT_EQ(3u, next_->connect_servers.size());
}

// A failover connects from the head of the chain, through the plugin, so its new connection starts a new lifetime.
TEST_F(ConnectionLifetimePluginTest, ConnectThroughTheChain_RestartsTheLifetime) {
    Build("RECONNECT");
    Connect();
    Advance(LIFETIME - std::chrono::milliseconds(100));
    dbc_->wrapped_dbc = SQL_NULL_HDBC;
    ASSERT_EQ(SQL_SUCCESS, dbc_->plugin_head->Connect(dbc_, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));

    Advance(std::chrono::milliseconds(100));
    EXPECT_EQ(SQL_SUCCESS, Execute());
    EXPECT_EQ(2u, next_->connect_servers.size());
}

TEST_F(ConnectionLifetimePluginTest, ReconnectFailure_Fails08001_AndKeepsTheConnection) {
    Build("RECONNECT");
    Connect();
    const SQLHDBC expired = dbc_->wrapped_dbc;
    Advance(LIFETIME);
    next_->fail_connect = true;
    service_->odbc_helper->cause_state = "28000";
    service_->odbc_helper->cause_message = "password authentication failed";

    EXPECT_EQ(SQL_ERROR, Execute());

    EXPECT_EQ("08001", StmtState());
    EXPECT_EQ("The connection reached its maximum lifetime (CONNECTION_LIFETIME_MS=1000), and a new connection could not "
              "be opened: [28000] password authentication failed. The statement was not run. The connection in use is "
              "kept, and the next statement tries again.", StmtMessage());
    EXPECT_TRUE(next_->executed_on.empty());
    EXPECT_EQ(expired, dbc_->wrapped_dbc);
    EXPECT_EQ(INSTANCE_HOST, dbc_->conn_attr.at(KEY_SERVER));
    EXPECT_EQ(CONN_CONNECTED, dbc_->conn_status);
    EXPECT_TRUE(service_->odbc_helper->helper_disconnected.empty());
    // The handle allocated for the failed connect is freed, the one in use is not
    ASSERT_EQ(1u, freed_handles.size());
    EXPECT_NE(expired, freed_handles.front());
    EXPECT_EQ(&base_stmt_stand_in_, stmt_->wrapped_stmt);

    // The next statement tries again
    next_->fail_connect = false;
    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08S02", StmtState());
    EXPECT_EQ(3u, next_->connect_servers.size());
    EXPECT_TRUE(next_->executed_on.empty());
}

TEST_F(ConnectionLifetimePluginTest, ReconnectException_Fails08001_WithTheCause) {
    Build("RECONNECT");
    Connect();
    const SQLHDBC expired = dbc_->wrapped_dbc;
    Advance(LIFETIME);
    next_->throw_on_connect = true;

    EXPECT_EQ(SQL_ERROR, Execute());

    EXPECT_EQ("08001", StmtState());
    EXPECT_NE(std::string::npos, StmtMessage().find("a new connection could not be opened: token request timed out."));
    EXPECT_EQ(expired, dbc_->wrapped_dbc);
    EXPECT_TRUE(next_->executed_on.empty());
}

// CLOSE

TEST_F(ConnectionLifetimePluginTest, Close_ClosesTheConnection_WithoutRunningTheStatement) {
    Build("CLOSE");
    Connect();
    const SQLHDBC expired = dbc_->wrapped_dbc;
    Advance(LIFETIME);

    EXPECT_EQ(SQL_ERROR, Execute());

    EXPECT_EQ("08003", StmtState());
    EXPECT_EQ("The connection was closed because it reached its maximum lifetime (CONNECTION_LIFETIME_MS=1000). The "
              "statement was not run. Disconnect, then connect again to open a new connection.", StmtMessage());
    EXPECT_TRUE(next_->executed_on.empty());
    EXPECT_EQ(1u, next_->connect_servers.size());
    EXPECT_EQ(nullptr, dbc_->wrapped_dbc);
    EXPECT_EQ(CONN_DOWN, dbc_->conn_status);
    EXPECT_TRUE(plugin_->IsClosed());
    EXPECT_EQ(std::vector<SQLHDBC>{expired}, service_->odbc_helper->helper_disconnected);
    EXPECT_EQ(std::vector<SQLHANDLE>{expired}, freed_handles);
    EXPECT_EQ(nullptr, stmt_->wrapped_stmt);
    ASSERT_TRUE(desc_->err);
    EXPECT_EQ("08003", desc_->err->sqlstate);
}

TEST_F(ConnectionLifetimePluginTest, Close_LaterStatementsFail08003_UntilTheApplicationReconnects) {
    Build("CLOSE");
    Connect();
    Advance(LIFETIME);
    ASSERT_EQ(SQL_ERROR, Execute());

    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08003", StmtState());
    EXPECT_TRUE(next_->executed_on.empty());

    // A driver manager's pool asks before it hands the connection out again
    SQLUINTEGER dead = SQL_CD_FALSE;
    EXPECT_EQ(SQL_SUCCESS, RDS_GetConnectAttr(dbc_, SQL_ATTR_CONNECTION_DEAD, &dead, 0, nullptr));
    EXPECT_EQ(static_cast<SQLUINTEGER>(SQL_CD_TRUE), dead);

    // SQLDisconnect succeeds, and frees the application's statements
    EXPECT_EQ(SQL_SUCCESS, SQLDisconnect(dbc_));
    stmt_ = nullptr;
    EXPECT_EQ(CONN_NOT_CONNECTED, dbc_->conn_status);
    EXPECT_FALSE(plugin_->IsClosed());

    // Connecting the handle again opens a new connection with a lifetime of its own
    ASSERT_EQ(SQL_SUCCESS, plugin_->Connect(dbc_, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
    STMT* stmt = new STMT();
    stmt->dbc = dbc_;
    dbc_->stmt_list.push_back(stmt);
    SqlText text("SELECT 1");
    EXPECT_EQ(SQL_SUCCESS, plugin_->Execute(stmt, text.Get(), SQL_NTS));
    EXPECT_EQ(1u, next_->executed_on.size());
}

// Transactions

TEST_F(ConnectionLifetimePluginTest, OpenTransaction_DefersTheAction_UntilItEnds) {
    Build("RECONNECT");
    Connect();
    const SQLHDBC expired = dbc_->wrapped_dbc;
    dbc_->transaction_status = TRANSACTION_OPEN;
    Advance(LIFETIME);

    EXPECT_EQ(SQL_SUCCESS, Execute("INSERT INTO t VALUES (1)"));
    EXPECT_EQ(SQL_SUCCESS, Execute("INSERT INTO t VALUES (2)"));
    EXPECT_EQ((std::vector<SQLHDBC>{expired, expired}), next_->executed_on);
    EXPECT_EQ(1u, next_->connect_servers.size());

    // COMMIT ran
    dbc_->transaction_status = TRANSACTION_CLOSED;
    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08S02", StmtState());
    EXPECT_EQ(2u, next_->executed_on.size());
    EXPECT_EQ(2u, next_->connect_servers.size());
}

// In manual-commit mode, the driver's transaction status stays closed after SQLEndTran even once a statement starts
// the next transaction. The plugin waits for the next SQLEndTran.
TEST_F(ConnectionLifetimePluginTest, ManualCommit_DefersUntilSqlEndTran) {
    Build("CLOSE");
    dbc_->auto_commit = false;
    Connect();
    ASSERT_EQ(TRANSACTION_OPEN, dbc_->transaction_status);
    dbc_->transaction_status = TRANSACTION_CLOSED;  // an SQLEndTran ended the first transaction

    EXPECT_EQ(SQL_SUCCESS, Execute("UPDATE t SET c = 1"));
    Advance(LIFETIME);
    EXPECT_EQ(SQL_SUCCESS, Execute("UPDATE t SET c = 2"));
    EXPECT_EQ(2u, next_->executed_on.size());
    EXPECT_FALSE(plugin_->IsClosed());

    EXPECT_FALSE(plugin_->TryEndTran(dbc_, SQL_COMMIT).has_value());
    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08003", StmtState());
    EXPECT_TRUE(plugin_->IsClosed());
    EXPECT_EQ(2u, next_->executed_on.size());
}

TEST_F(ConnectionLifetimePluginTest, ManualCommit_CommitStatementEndsTheTransaction) {
    Build("CLOSE");
    dbc_->auto_commit = false;
    Connect();
    dbc_->transaction_status = TRANSACTION_CLOSED;

    EXPECT_EQ(SQL_SUCCESS, Execute("UPDATE t SET c = 1"));
    Advance(LIFETIME);
    EXPECT_EQ(SQL_SUCCESS, Execute("COMMIT"));
    EXPECT_FALSE(plugin_->IsClosed());

    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_TRUE(plugin_->IsClosed());
    EXPECT_EQ(2u, next_->executed_on.size());
}

TEST_F(ConnectionLifetimePluginTest, ManualCommit_FailedCommitStatementKeepsDeferring) {
    Build("CLOSE");
    dbc_->auto_commit = false;
    Connect();
    dbc_->transaction_status = TRANSACTION_CLOSED;

    EXPECT_EQ(SQL_SUCCESS, Execute("UPDATE t SET c = 1"));
    Advance(LIFETIME);
    next_->execute_result = SQL_ERROR;
    EXPECT_EQ(SQL_ERROR, Execute("COMMIT"));
    next_->execute_result = SQL_SUCCESS;

    EXPECT_EQ(SQL_SUCCESS, Execute());
    EXPECT_FALSE(plugin_->IsClosed());
}

// Connections

TEST_F(ConnectionLifetimePluginTest, MonitoringConnections_AreNotTracked) {
    Build("");
    DBC monitor_dbc;
    monitor_dbc.env = env_;
    monitor_dbc.conn_attr = LifetimeAttributes("");
    monitor_dbc.conn_attr.insert_or_assign(KEY_MONITORING_CONN_UUID, VALUE_BOOL_TRUE);

    ASSERT_EQ(SQL_SUCCESS, plugin_->Connect(&monitor_dbc, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
    EXPECT_NE(nullptr, monitor_dbc.wrapped_dbc);
    EXPECT_FALSE(tracker_->IsTracked(monitor_dbc.wrapped_dbc));
    EXPECT_EQ(0u, tracker_->Size());
}

// A connect routing can mark the application's own handle as a monitoring connection to skip other plugins; it is
// still the application's connection.
TEST_F(ConnectionLifetimePluginTest, ApplicationHandleMarkedAsMonitoring_IsTracked) {
    Build("");
    dbc_->conn_attr.insert_or_assign(KEY_MONITORING_CONN_UUID, VALUE_BOOL_TRUE);
    Connect();
    EXPECT_TRUE(tracker_->IsTracked(dbc_->wrapped_dbc));
}

// Read/write splitting opens connections on DBCs of its own and moves them to the application's handle. Each keeps
// the age it was opened with.
TEST_F(ConnectionLifetimePluginTest, InternalConnection_KeepsItsAge_WhenMovedToTheApplicationHandle) {
    Build("RECONNECT");
    DBC internal_dbc;
    internal_dbc.env = env_;
    internal_dbc.conn_attr = LifetimeAttributes("");
    ASSERT_EQ(SQL_SUCCESS, plugin_->Connect(&internal_dbc, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
    Advance(LIFETIME / 2);
    Connect();
    const SQLHDBC application_connection = dbc_->wrapped_dbc;
    Advance(LIFETIME / 2);

    EXPECT_EQ(SQL_SUCCESS, Execute());
    EXPECT_EQ(std::vector<SQLHDBC>{application_connection}, next_->executed_on);

    // Splitting switched the application to the internal connection, which is now LIFETIME old
    dbc_->wrapped_dbc = internal_dbc.wrapped_dbc;
    EXPECT_EQ(SQL_ERROR, Execute());
    EXPECT_EQ("08S02", StmtState());
    EXPECT_EQ(1u, next_->executed_on.size());
    internal_dbc.wrapped_dbc = SQL_NULL_HDBC;
}

TEST_F(ConnectionLifetimePluginTest, ReleaseResources_ForgetsTheConnections) {
    Build("");
    Connect();
    ASSERT_EQ(1u, tracker_->Size());
    plugin_->ReleaseResources();
    EXPECT_EQ(0u, tracker_->Size());
}

// The API calls reach the plugin

TEST_F(ConnectionLifetimePluginTest, SqlExecDirect_ReachesThePlugin) {
    Build("RECONNECT");
    Connect();
    Advance(LIFETIME);

    SqlText text("SELECT 1");
    EXPECT_EQ(SQL_ERROR, RDS_SQLExecDirect(stmt_, text.Get(), SQL_NTS));
    EXPECT_EQ("08S02", StmtState());
    EXPECT_TRUE(next_->executed_on.empty());
}

// Tracker

class ConnectionLifetimeTrackerTest : public testing::Test {
protected:
    std::chrono::steady_clock::time_point steady_now_{std::chrono::hours(1000)};
    std::chrono::system_clock::time_point system_now_{std::chrono::hours(1000)};
    ConnectionLifetimeTracker tracker_{LIFETIME, [this] { return steady_now_; }, [this] { return system_now_; }};
    std::array<int, ConnectionLifetimeTracker::MAX_TRACKED_CONNECTIONS + 1> connections_{};
};

TEST_F(ConnectionLifetimeTrackerTest, FirstSeenConnection_StartsNow) {
    EXPECT_FALSE(tracker_.IsExpired(&connections_[0]));
    steady_now_ += LIFETIME - std::chrono::milliseconds(1);
    system_now_ += LIFETIME - std::chrono::milliseconds(1);
    EXPECT_FALSE(tracker_.IsExpired(&connections_[0]));
    steady_now_ += std::chrono::milliseconds(1);
    system_now_ += std::chrono::milliseconds(1);
    EXPECT_TRUE(tracker_.IsExpired(&connections_[0]));
}

TEST_F(ConnectionLifetimeTrackerTest, SystemTimeSetBack_DoesNotMakeAConnectionYounger) {
    tracker_.Start(&connections_[0], tracker_.Now());
    steady_now_ += LIFETIME;
    system_now_ -= std::chrono::hours(1);
    EXPECT_TRUE(tracker_.IsExpired(&connections_[0]));
}

TEST_F(ConnectionLifetimeTrackerTest, Start_ReplacesAReusedHandle) {
    tracker_.Start(&connections_[0], tracker_.Now());
    steady_now_ += LIFETIME;
    system_now_ += LIFETIME;
    tracker_.Start(&connections_[0], tracker_.Now());
    EXPECT_FALSE(tracker_.IsExpired(&connections_[0]));
}

TEST_F(ConnectionLifetimeTrackerTest, WhenFull_TheLeastRecentlyUsedConnectionGoes) {
    const ConnectionLifetimeTracker::Instant opened_at = tracker_.Now();
    for (std::size_t i = 0; i < ConnectionLifetimeTracker::MAX_TRACKED_CONNECTIONS; i++) {
        tracker_.Start(&connections_[i], opened_at);
    }
    // The first connection is in use; the second was freed by the base driver long ago
    EXPECT_FALSE(tracker_.IsExpired(&connections_[0]));
    tracker_.Start(&connections_[ConnectionLifetimeTracker::MAX_TRACKED_CONNECTIONS], opened_at);

    EXPECT_EQ(ConnectionLifetimeTracker::MAX_TRACKED_CONNECTIONS, tracker_.Size());
    EXPECT_TRUE(tracker_.IsTracked(&connections_[0]));
    EXPECT_FALSE(tracker_.IsTracked(&connections_[1]));
    EXPECT_TRUE(tracker_.IsTracked(&connections_[ConnectionLifetimeTracker::MAX_TRACKED_CONNECTIONS]));
}

// Chain

class ConnectionLifetimeChainTest : public testing::Test {
protected:
    const char* const FAKE_DRIVER_PATH = "/nonexistent/connection-lifetime-test-driver.so";
    ENV* env_ = nullptr;
    DBC* dbc_ = nullptr;
    int base_env_stand_in_ = 0;

    void SetUp() override {
        env_ = new ENV();
        env_->driver_lib_loader = std::make_shared<RdsLibLoader>(FAKE_DRIVER_PATH);
        env_->wrapped_env = static_cast<SQLHENV>(&base_env_stand_in_);
        dbc_ = new DBC();
        dbc_->env = env_;
        dbc_->conn_attr.insert_or_assign(KEY_BASE_DRIVER, FAKE_DRIVER_PATH);
        dbc_->conn_attr.insert_or_assign(KEY_SERVER, "localhost");
    }

    void TearDown() override {
        delete dbc_;
        delete env_;
    }
};

// Read/write splitting, custom endpoint and blue/green come after the initial connection strategy, so they are
// outside the lifetime plugin too.
TEST_F(ConnectionLifetimeChainTest, ThePluginSitsBetweenFailoverAndTheInitialConnectionStrategy) {
    dbc_->conn_attr.insert_or_assign(KEY_ENABLE_FAILOVER, VALUE_BOOL_TRUE);
    dbc_->conn_attr.insert_or_assign(KEY_ENABLE_AURORA_INITIAL_CONNECTION_STRATEGY, VALUE_BOOL_TRUE);
    dbc_->conn_attr.insert_or_assign(KEY_ENABLE_CONNECTION_LIFETIME, VALUE_BOOL_TRUE);
    dbc_->conn_attr.insert_or_assign(KEY_CONNECTION_LIFETIME_MS, "1800000");
    ASSERT_EQ(SQL_SUCCESS, RDS_InitializeConnection(dbc_, ""));

    BasePlugin* plugin = dbc_->plugin_head;
    ASSERT_NE(nullptr, dynamic_cast<AuroraInitialConnectionStrategyPlugin*>(plugin));
    plugin = ChainPeek::Next(plugin);
    const auto* lifetime = dynamic_cast<ConnectionLifetimePlugin*>(plugin);
    ASSERT_NE(nullptr, lifetime);
    EXPECT_EQ(std::chrono::milliseconds(1800000), lifetime->GetLifetime());
    EXPECT_EQ(ConnectionLifetimeAction::RECONNECT, lifetime->GetAction());
    plugin = ChainPeek::Next(plugin);
    ASSERT_NE(nullptr, dynamic_cast<FailoverPlugin*>(plugin));
    plugin = ChainPeek::Next(plugin);
    EXPECT_NE(nullptr, dynamic_cast<DefaultPlugin*>(plugin));
}

TEST_F(ConnectionLifetimeChainTest, NotEnabled_IsNotInTheChain) {
    dbc_->conn_attr.insert_or_assign(KEY_CONNECTION_LIFETIME_MS, "1800000");
    ASSERT_EQ(SQL_SUCCESS, RDS_InitializeConnection(dbc_, ""));
    for (BasePlugin* plugin = dbc_->plugin_head; plugin != nullptr; plugin = ChainPeek::Next(plugin)) {
        EXPECT_EQ(nullptr, dynamic_cast<ConnectionLifetimePlugin*>(plugin));
    }
}

TEST_F(ConnectionLifetimeChainTest, EnabledWithoutALifetime_FailsTheConnect) {
    dbc_->conn_attr.insert_or_assign(KEY_ENABLE_CONNECTION_LIFETIME, VALUE_BOOL_TRUE);
    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("01S00", dbc_->err->sqlstate);
    EXPECT_EQ("Error initializing plugins: CONNECTION_LIFETIME_MS is required when ENABLE_CONNECTION_LIFETIME=1. Set it "
              "to the most milliseconds a connection is used for.", dbc_->err->error_msg);
}

TEST_F(ConnectionLifetimeChainTest, InvalidAction_FailsTheConnect) {
    dbc_->conn_attr.insert_or_assign(KEY_ENABLE_CONNECTION_LIFETIME, VALUE_BOOL_TRUE);
    dbc_->conn_attr.insert_or_assign(KEY_CONNECTION_LIFETIME_MS, "1800000");
    dbc_->conn_attr.insert_or_assign(KEY_CONNECTION_LIFETIME_ACTION, "RETIRE");
    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("01S00", dbc_->err->sqlstate);
}

TEST_F(ConnectionLifetimeChainTest, ZeroLifetime_FailsTheConnect) {
    dbc_->conn_attr.insert_or_assign(KEY_ENABLE_CONNECTION_LIFETIME, VALUE_BOOL_TRUE);
    dbc_->conn_attr.insert_or_assign(KEY_CONNECTION_LIFETIME_MS, "0");
    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("01S00", dbc_->err->sqlstate);
}
