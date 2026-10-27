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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/plugin/dsql/dsql_occ_retry_plugin.h"
#include "../../driver/util/connection_string_helper.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/occ_retry_config.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_manager.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"
#include "common_mock_objects.h"

namespace {
    const std::string DSQL_HOST = "abcdefghijklmnopqrstuvwxyz.dsql.us-east-1.on.aws";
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
    EXPECT_FALSE(dbc_->service_container->GetPluginService());
}

namespace {
    // What the fake base driver answers.
    SQLRETURN g_prepare_result = SQL_SUCCESS;
    SQLULEN g_paramset_size = 1;
    // The base driver's diagnostic record 1 for the statement, as psqlODBC keeps it; an empty SQLSTATE means none.
    std::string g_base_state;
    std::string g_base_message;
    // SQLExecDirect on the application's statement returns the next of g_app_results (SQL_SUCCESS when none is
    // left), with an SQL_ERROR's SQLSTATE as the base driver's record. On another statement, the plugin's SELECT 1
    // check, it returns g_probe_result and leaves the record as it is.
    SQLHSTMT g_app_statement = SQL_NULL_HSTMT;
    std::vector<std::pair<SQLRETURN, std::string>> g_app_results;
    int g_app_executions = 0;
    SQLRETURN g_probe_result = SQL_SUCCESS;
    int g_exec_direct_calls = 0;  // the checks

    // Writes text into an ODBC character buffer of buffer_chars characters, terminated, as a driver does.
    void WriteText(SQLTCHAR* buffer, size_t buffer_chars, const std::string& text) {
        if (buffer == nullptr || buffer_chars == 0) {
            return;
        }
#if UNICODE
        const std::vector<uint16_t> utf16 = ConvertUTF8ToUTF16(text);
        const size_t count = std::min(utf16.size() - 1, buffer_chars - 1);
        std::copy_n(utf16.begin(), count, reinterpret_cast<uint16_t*>(buffer));
        reinterpret_cast<uint16_t*>(buffer)[count] = 0;
#else
        const size_t count = std::min(text.size(), buffer_chars - 1);
        std::copy_n(text.begin(), count, reinterpret_cast<char*>(buffer));
        reinterpret_cast<char*>(buffer)[count] = 0;
#endif
    }

    // An ODBC character buffer as UTF-8.
    std::string ToUtf8(SQLTCHAR* text) {
#if UNICODE
        return ConvertUTF16ToUTF8(reinterpret_cast<uint16_t*>(text));
#else
        return reinterpret_cast<const char*>(text);
#endif
    }

    SQLRETURN FakeSQLPrepare(SQLHSTMT /*statement*/, SQLTCHAR* /*text*/, SQLINTEGER /*length*/) {
        return g_prepare_result;
    }

    SQLRETURN FakeSQLGetStmtAttr(SQLHSTMT /*statement*/, SQLINTEGER attribute, SQLPOINTER value,
                                 SQLINTEGER /*buffer_length*/, SQLINTEGER* /*string_length*/) {
        if (attribute == SQL_ATTR_PARAMSET_SIZE && value) {
            *static_cast<SQLULEN*>(value) = g_paramset_size;
        }
        // psqlODBC clears the statement's diagnostics on every call.
        g_base_state.clear();
        g_base_message.clear();
        return SQL_SUCCESS;
    }

    // SQLAllocHandle's result, for the statement the check runs on.
    SQLRETURN g_alloc_result = SQL_SUCCESS;

    SQLRETURN FakeSQLAllocHandle(SQLSMALLINT /*handle_type*/, SQLHANDLE input_handle, SQLHANDLE* output_handle) {
        *output_handle = input_handle;
        return g_alloc_result;
    }

    SQLRETURN FakeSQLExecDirect(SQLHSTMT statement, SQLTCHAR* /*text*/, SQLINTEGER /*length*/) {
        if (statement != g_app_statement) {
            ++g_exec_direct_calls;
            return g_probe_result;
        }
        const auto index = static_cast<size_t>(g_app_executions++);
        const auto [ret, state] = index < g_app_results.size() ? g_app_results[index]
                                                                : std::pair<SQLRETURN, std::string>{SQL_SUCCESS, ""};
        g_base_state = ret == SQL_ERROR ? state : "";
        g_base_message.clear();
        return ret;
    }

    SQLRETURN FakeSQLFreeHandle(SQLSMALLINT /*handle_type*/, SQLHANDLE /*handle*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeSQLEndTran(SQLSMALLINT /*handle_type*/, SQLHANDLE /*handle*/, SQLSMALLINT /*completion_type*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeSQLGetDiagRec(SQLSMALLINT /*handle_type*/, SQLHANDLE /*handle*/, SQLSMALLINT record,
                                SQLTCHAR* state, SQLINTEGER* native_error, SQLTCHAR* message,
                                SQLSMALLINT buffer_length, SQLSMALLINT* text_length) {
        if (record != 1 || g_base_state.empty()) {
            return SQL_NO_DATA;
        }
        WriteText(state, MAX_SQL_STATE_LEN, g_base_state);
        WriteText(message, static_cast<size_t>(buffer_length), g_base_message);
        if (native_error) {
            *native_error = 0;
        }
        if (text_length) {
            *text_length = static_cast<SQLSMALLINT>(g_base_message.size());
        }
        return SQL_SUCCESS;
    }

    // A base driver with only the calls these tests make.
    class FakeBaseDriver : public RdsLibLoader {
    public:
        RdsPlatform::FuncHandle GetFunction(const std::string& function_name) override {
            if (function_name == RdsFuncNames::Prepare) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSQLPrepare);
            }
            if (function_name == RdsFuncNames::GetStmtAttr) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSQLGetStmtAttr);
            }
            if (function_name == RdsFuncNames::GetDiagRec) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSQLGetDiagRec);
            }
            if (function_name == RdsFuncNames::AllocHandle) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSQLAllocHandle);
            }
            if (function_name == RdsFuncNames::ExecDirect) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSQLExecDirect);
            }
            if (function_name == RdsFuncNames::FreeHandle) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSQLFreeHandle);
            }
            if (function_name == RdsFuncNames::EndTran) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSQLEndTran);
            }
            return nullptr;
        }
    };

    // Statement text as the RDS_ helpers and the plugin chain get it: UTF-16 in Unicode builds, bytes in ANSI builds.
    class TestText {
    public:
#if UNICODE
        explicit TestText(const std::string& text) : buffer_(ConvertUTF8ToUTF16(text)) {}
#else
        explicit TestText(const std::string& text) : buffer_(text) {}
#endif
        SQLTCHAR* Get() { return reinterpret_cast<SQLTCHAR*>(buffer_.data()); }

    private:
#if UNICODE
        std::vector<uint16_t> buffer_;
#else
        std::string buffer_;
#endif
    };

    // One scripted result of the rest of the chain, with the base driver's SQLSTATE and message for an SQL_ERROR.
    struct Step {
        SQLRETURN ret;
        std::string state;
        std::string message;
    };

    // The messages Aurora DSQL sends with SQLSTATE 40001 (DSQL user guide, "Concurrency control in Aurora DSQL").
    const std::string OC000_MESSAGE = "ERROR: change conflicts with another transaction (OC000)";
    const std::string UPDATE_STATEMENT = "UPDATE t SET v = v + 1 WHERE id = 1";

    Step Ok() { return {SQL_SUCCESS, "", ""}; }
    Step Occ(const std::string& message) { return {SQL_ERROR, "40001", message}; }

    // The rest of the plugin chain: returns the scripted results in order (the last one repeats) and reports each
    // SQL_ERROR as the base driver's record, which RDS_SQLGetDiagRec reads, as for every psqlODBC error.
    class ScriptedPlugin : public BasePlugin {
    public:
        explicit ScriptedPlugin(std::vector<Step> steps) : BasePlugin(nullptr), steps_(std::move(steps)) {}

        SQLRETURN Execute(SQLHSTMT StatementHandle, SQLTCHAR* StatementText, SQLINTEGER /*TextLength*/) override {
            handles.push_back(StatementHandle);
            texts.push_back(StatementText);
            if (on_execute) {
                on_execute();
            }
            const Step& step = steps_.at(std::min(calls, steps_.size() - 1));
            ++calls;
            g_base_state = step.ret == SQL_ERROR ? step.state : "";
            g_base_message = step.ret == SQL_ERROR ? step.message : "";
            return step.ret;
        }

        size_t calls = 0;
        std::vector<SQLHSTMT> handles;
        std::vector<SQLTCHAR*> texts;
        // Runs at each attempt, for one that takes time.
        std::function<void()> on_execute;

    private:
        std::vector<Step> steps_;
    };
}  // namespace

// A connected statement in autocommit mode with no transaction open, over the fake base driver.
class DsqlOccRetryPluginTest : public testing::Test {
protected:
    ENV* env_ = nullptr;
    DBC* dbc_ = nullptr;
    STMT* stmt_ = nullptr;
    int base_dbc_stand_in_ = 0;
    int base_stmt_stand_in_ = 0;
    std::shared_ptr<FakeBaseDriver> lib_loader_;

    void SetUp() override {
        g_prepare_result = SQL_SUCCESS;
        g_paramset_size = 1;
        g_base_state.clear();
        g_base_message.clear();
        g_app_results.clear();
        g_app_executions = 0;
        g_probe_result = SQL_SUCCESS;
        g_alloc_result = SQL_SUCCESS;
        g_exec_direct_calls = 0;
        lib_loader_ = std::make_shared<FakeBaseDriver>();
        env_ = new ENV();
        env_->driver_lib_loader = lib_loader_;
        dbc_ = new DBC();
        dbc_->env = env_;
        dbc_->wrapped_dbc = static_cast<SQLHDBC>(&base_dbc_stand_in_);
        const auto plugin_service = std::make_shared<testing::NiceMock<MockPluginService>>();
        ON_CALL(*plugin_service, GetOdbcHelper())
            .WillByDefault(testing::Return(std::make_shared<OdbcHelper>(lib_loader_, env_)));
        dbc_->service_container->SetPluginService(plugin_service);
        dbc_->auto_commit = true;
        dbc_->transaction_status = TRANSACTION_CLOSED;
        dbc_->keep_prepared_text = true;  // as DsqlOccRetryPlugin sets it
        stmt_ = new STMT();
        stmt_->dbc = dbc_;
        stmt_->wrapped_stmt = static_cast<SQLHSTMT>(&base_stmt_stand_in_);
        g_app_statement = stmt_->wrapped_stmt;
    }

    void TearDown() override {
        stmt_->wrapped_stmt = SQL_NULL_HSTMT;
        dbc_->wrapped_dbc = SQL_NULL_HDBC;
        delete stmt_;
        delete dbc_;
        delete env_;
    }
};

TEST_F(DsqlOccRetryPluginTest, Prepare_KeepsTheStatementText) {
    TestText text("UPDATE t SET v = v + 1 WHERE id = ?");
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLPrepare(stmt_, text.Get(), SQL_NTS));
    EXPECT_EQ("UPDATE t SET v = v + 1 WHERE id = ?", stmt_->prepared_text);
}

// psqlODBC prepares TextLength characters, so that's what is classified: "COMMITX" cut to 6 is a COMMIT.
TEST_F(DsqlOccRetryPluginTest, Prepare_KeepsOnlyTextLengthCharacters) {
    TestText commit("COMMITX");
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLPrepare(stmt_, commit.Get(), 6));
    EXPECT_EQ("COMMIT", stmt_->prepared_text);
}

TEST_F(DsqlOccRetryPluginTest, Prepare_FailureKeepsNoText) {
    stmt_->prepared_text = "SELECT 1";
    g_prepare_result = SQL_ERROR;
    TestText text("UPDATE t SET v = 1");
    EXPECT_EQ(SQL_ERROR, RDS_SQLPrepare(stmt_, text.Get(), SQL_NTS));
    EXPECT_TRUE(stmt_->prepared_text.empty());
}

// A direct execute replaces the prepared statement on the handle.
TEST_F(DsqlOccRetryPluginTest, ExecDirect_DropsThePreparedText) {
    const auto chain = std::make_shared<ScriptedPlugin>(std::vector<Step>{Ok()});
    dbc_->service_container->SetPluginManager(std::make_shared<PluginManager>(chain));
    stmt_->prepared_text = "UPDATE t SET v = 1";
    TestText text("SELECT 1");
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLExecDirect(stmt_, text.Get(), SQL_NTS));
    EXPECT_TRUE(stmt_->prepared_text.empty());
    dbc_->service_container->SetPluginManager(nullptr);
}

// The message never decides on its own (XX000 can carry "(OC000)" and may have committed).
TEST(DsqlOccRetryRuleTest, OccConflicts_AreMatchedBySqlState) {
    for (const std::string state : {"40001", "OC000", "OC001"}) {
        EXPECT_TRUE(DsqlOccRetryPlugin::IsOccConflict(state)) << state;
    }
    for (const std::string state : {"23505", "40P01", "XX000", ""}) {
        EXPECT_FALSE(DsqlOccRetryPlugin::IsOccConflict(state)) << state;
    }
}

TEST(DsqlOccRetryRuleTest, SingleStatements_AreRetryable) {
    for (const std::string statement : {
             "UPDATE t SET v = v + 1 WHERE id = 1",
             "update t set v = 1;",
             "-- bump the counter\nUPDATE t SET v = v + 1",
             "WITH x AS (SELECT 1) SELECT * FROM x",
             "INSERT INTO commit_log VALUES (1)",
         }) {
        EXPECT_TRUE(DsqlOccRetryPlugin::IsRetryableStatement(statement)) << statement;
    }
}

TEST(DsqlOccRetryRuleTest, TransactionControlAndBatches_AreNot) {
    for (const std::string statement : {
             "",
             "-- only a comment",
             "BEGIN",
             "START TRANSACTION",
             "  commit;",
             "-- done\nCOMMIT",
             "/* done */ROLLBACK",
             "/* outer /* nested */ still a comment */ COMMIT",
             "END",
             "ABORT",
             "SAVEPOINT s1",
             "RELEASE SAVEPOINT s1",
             "PREPARE TRANSACTION 'tx1'",
             "SET search_path TO app",
             "UPDATE a SET v = 1; UPDATE b SET v = 1",
             // A ';' in a literal also counts as a batch, so no batch is ever retried.
             "UPDATE t SET note = 'a;b' WHERE id = 1",
         }) {
        EXPECT_FALSE(DsqlOccRetryPlugin::IsRetryableStatement(statement)) << statement;
    }
}

TEST(DsqlOccRetryBackoffTest, DoublesFromTheBaseUpToTheCap) {
    const OccRetryConfig config;
    const std::vector<int64_t> expected = {100, 200, 400, 800, 1600, 3200, 5000, 5000};
    for (size_t i = 0; i < expected.size(); ++i) {
        const int retry = static_cast<int>(i) + 1;
        EXPECT_EQ(expected[i], DsqlOccRetryPlugin::GetBackoffDelay(config, retry, 0.0).count()) << retry;
    }
}

TEST(DsqlOccRetryBackoffTest, AddsUpToTheJitterFactor) {
    const OccRetryConfig config;
    EXPECT_EQ(124, DsqlOccRetryPlugin::GetBackoffDelay(config, 1, 0.999).count());   // 100 + 24.975
    EXPECT_EQ(6248, DsqlOccRetryPlugin::GetBackoffDelay(config, 7, 0.999).count());  // jitter on the 5000 ms cap
}

// The plugin with a sleep that records each delay, a random number the test sets, and a clock that moves only when the
// plugin sleeps or an attempt's on_execute moves it.
class DsqlOccRetryExecuteTest : public DsqlOccRetryPluginTest {
protected:
    std::vector<int64_t> sleeps_ms_;
    std::chrono::steady_clock::time_point now_;
    double random_ = 0.0;

    std::shared_ptr<DsqlOccRetryPlugin> MakePlugin(const std::shared_ptr<BasePlugin>& next,
                                                   const std::map<std::string, std::string>& options = {}) {
        dbc_->conn_attr = options;
        dbc_->conn_attr.insert_or_assign(KEY_ENABLE_OCC_RETRY, VALUE_BOOL_TRUE);
        return std::make_shared<DsqlOccRetryPlugin>(dbc_, next,
            [this](std::chrono::milliseconds delay) {
                sleeps_ms_.push_back(delay.count());
                now_ += delay;
            },
            [this] { return random_; },
            [this] { return now_; });
    }

    // Runs one statement through a new plugin, starting with clear diagnostics as SQLExecDirect does. The transaction
    // state lives on the DBC, so it carries over from one run to the next.
    SQLRETURN Run(const std::shared_ptr<ScriptedPlugin>& chain, const std::string& statement,
                  const std::map<std::string, std::string>& options = {}) {
        ClearError(stmt_);
        TestText text(statement);
        return MakePlugin(chain, options)->Execute(stmt_, text.Get(), SQL_NTS);
    }

    // The SQLSTATE of the statement's first diagnostic record, as the application reads it.
    std::string FirstState() {
        SQLTCHAR state[MAX_SQL_STATE_LEN * 2] = {0};
        SQLTCHAR message[MAX_MSG_LEN] = {0};
        SQLINTEGER native_error = 0;
        SQLSMALLINT length = 0;
        EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagRec(SQL_HANDLE_STMT, stmt_, 1, state, &native_error, message, MAX_MSG_LEN,
                                                 &length, false));
        return ToUtf8(state);
    }

    // An UPDATE that conflicts once: 2 attempts when the plugin retried it, 1 when it didn't.
    size_t AttemptsForAConflict() {
        const auto chain = std::make_shared<ScriptedPlugin>(std::vector<Step>{Occ(OC000_MESSAGE), Ok()});
        Run(chain, UPDATE_STATEMENT);
        return chain->calls;
    }
};

TEST_F(DsqlOccRetryExecuteTest, ConflictThenSuccess_RunsAgainOnTheSameHandle) {
    const auto chain = std::make_shared<ScriptedPlugin>(std::vector<Step>{Occ(OC000_MESSAGE), Ok()});
    TestText text(UPDATE_STATEMENT);
    random_ = 0.5;
    EXPECT_EQ(SQL_SUCCESS, MakePlugin(chain)->Execute(stmt_, text.Get(), SQL_NTS));
    EXPECT_EQ((std::vector<SQLHSTMT>{stmt_, stmt_}), chain->handles);
    EXPECT_EQ((std::vector<SQLTCHAR*>{text.Get(), text.Get()}), chain->texts);
    EXPECT_EQ((std::vector<int64_t>{112}), sleeps_ms_);  // 100 + 0.5 x 25 of jitter
}

// After the last retry the application reads the last attempt's record, once, as psqlODBC left it.
TEST_F(DsqlOccRetryExecuteTest, ConflictEveryTime_ReturnsTheLastError) {
    const auto chain = std::make_shared<ScriptedPlugin>(std::vector<Step>{
        Occ(OC000_MESSAGE + " 1"), Occ(OC000_MESSAGE + " 2"), Occ(OC000_MESSAGE + " 3"), Occ(OC000_MESSAGE + " 4")});
    EXPECT_EQ(SQL_ERROR, Run(chain, UPDATE_STATEMENT, {{KEY_OCC_MAX_RETRIES, "2"}}));
    EXPECT_EQ(3U, chain->calls);
    EXPECT_EQ((std::vector<int64_t>{100, 200}), sleeps_ms_);
    SQLTCHAR state[MAX_SQL_STATE_LEN * 2] = {0};
    SQLTCHAR message[MAX_MSG_LEN] = {0};
    SQLINTEGER native_error = 0;
    SQLSMALLINT length = 0;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagRec(SQL_HANDLE_STMT, stmt_, 1, state, &native_error, message, MAX_MSG_LEN,
                                             &length, false));
    EXPECT_EQ("40001", ToUtf8(state));
    EXPECT_EQ(OC000_MESSAGE + " 3", ToUtf8(message));
}

// With the defaults, a 1-second first attempt and 150-second attempts after it, a second retry (attempt 2 ends at
// 151.1 s; a 200 ms wait and another attempt as long as the last one) would end at 301.3 s, past the 5-minute limit, so
// the call stops at 151.1 s.
TEST_F(DsqlOccRetryExecuteTest, CallTimeLimit_DefaultsWithSlowAttempts_StopInsideTheLimit) {
    const auto chain = std::make_shared<ScriptedPlugin>(std::vector<Step>{Occ(OC000_MESSAGE)});
    chain->on_execute = [this, &chain] { now_ += std::chrono::seconds(chain->calls == 0 ? 1 : 150); };
    const std::chrono::steady_clock::time_point started_at = now_;
    EXPECT_EQ(SQL_ERROR, Run(chain, UPDATE_STATEMENT));
    EXPECT_EQ(2U, chain->calls);
    EXPECT_EQ((std::vector<int64_t>{100}), sleeps_ms_);
    EXPECT_EQ(std::chrono::milliseconds(151100), now_ - started_at);
}

TEST_F(DsqlOccRetryExecuteTest, OtherError_IsNotRetried) {
    const auto chain = std::make_shared<ScriptedPlugin>(std::vector<Step>{
        {SQL_ERROR, "23505", "duplicate key value violates unique constraint"}, Ok()});
    EXPECT_EQ(SQL_ERROR, Run(chain, UPDATE_STATEMENT));
    EXPECT_EQ(1U, chain->calls);
}

TEST_F(DsqlOccRetryExecuteTest, ManualCommit_IsNotRetried) {
    dbc_->auto_commit = false;
    dbc_->transaction_status = TRANSACTION_CLOSED;
    EXPECT_EQ(1U, AttemptsForAConflict());
}

// A BEGIN run through SQLExecDirect leaves autocommit on with a transaction open: after the conflict, the check's
// SELECT 1 fails in it, and the application reads the conflict.
TEST_F(DsqlOccRetryExecuteTest, OpenTransaction_IsNotRetried) {
    g_probe_result = SQL_ERROR;
    EXPECT_EQ(1U, AttemptsForAConflict());
    EXPECT_EQ(1, g_exec_direct_calls);
    EXPECT_EQ("40001", FirstState());
}

// A check that can't run, here because no statement can be allocated for it, doesn't let the plugin retry.
TEST_F(DsqlOccRetryExecuteTest, CheckCantRun_IsNotRetried) {
    g_alloc_result = SQL_ERROR;
    EXPECT_EQ(1U, AttemptsForAConflict());
    EXPECT_EQ(0, g_exec_direct_calls);
    EXPECT_EQ("40001", FirstState());
}

// In autocommit each parameter set commits on its own, so an array that failed may have committed some.
TEST_F(DsqlOccRetryExecuteTest, ParameterArray_IsNotRetried) {
    g_paramset_size = 10;
    EXPECT_EQ(1U, AttemptsForAConflict());
}

// SQLExecute passes no text: the plugin classifies the text RDS_SQLPrepare kept, and runs the attempts without text.
TEST_F(DsqlOccRetryExecuteTest, PreparedStatement_IsRetriedWithItsKeptText) {
    const auto chain = std::make_shared<ScriptedPlugin>(std::vector<Step>{Occ(OC000_MESSAGE), Ok()});
    stmt_->prepared_text = "UPDATE t SET v = v + 1 WHERE id = ?";
    EXPECT_EQ(SQL_SUCCESS, MakePlugin(chain)->Execute(stmt_, nullptr, SQL_NTS));
    EXPECT_EQ((std::vector<SQLTCHAR*>{nullptr, nullptr}), chain->texts);

    const auto commit = std::make_shared<ScriptedPlugin>(std::vector<Step>{Occ(OC000_MESSAGE), Ok()});
    stmt_->prepared_text = "COMMIT";
    EXPECT_EQ(SQL_ERROR, MakePlugin(commit)->Execute(stmt_, nullptr, SQL_NTS));
    EXPECT_EQ(1U, commit->calls);
}

// DefaultPlugin, reading the SQL text, can take a transaction for closed while it is open: a COMMIT inside a nested
// comment, or a ROLLBACK TO SAVEPOINT. A conflict in it still isn't retried: the check finds the transaction open.
TEST_F(DsqlOccRetryExecuteTest, OpenTransactionThatLooksClosed_IsNotRetried) {
    const std::vector<std::vector<std::string>> sequences = {
        {"BEGIN", "/* outer /* inner */ COMMIT */ SELECT 1"},
        {"BEGIN", "SAVEPOINT s", "ROLLBACK TO SAVEPOINT s"},
    };
    for (const std::vector<std::string>& sequence : sequences) {
        dbc_->transaction_status = TRANSACTION_CLOSED;
        g_app_results.clear();
        g_app_executions = 0;
        g_probe_result = SQL_SUCCESS;
        const std::shared_ptr<DsqlOccRetryPlugin> chain = MakePlugin(std::make_shared<DefaultPlugin>(dbc_));
        for (const std::string& statement : sequence) {
            TestText text(statement);
            ASSERT_EQ(SQL_SUCCESS, chain->Execute(stmt_, text.Get(), SQL_NTS)) << statement;
        }
        EXPECT_EQ(TRANSACTION_CLOSED, dbc_->transaction_status) << sequence.back();

        g_app_results = {{SQL_ERROR, "40001"}};
        g_app_executions = 0;
        g_probe_result = SQL_ERROR;
        ClearError(stmt_);
        TestText update(UPDATE_STATEMENT);
        EXPECT_EQ(SQL_ERROR, chain->Execute(stmt_, update.Get(), SQL_NTS)) << sequence.back();
        EXPECT_EQ(1, g_app_executions) << sequence.back();
    }
}

// A COMMIT that failed with a conflict ended the transaction on the server, though DefaultPlugin still has it open:
// the check succeeds, so the next conflict is retried.
TEST_F(DsqlOccRetryExecuteTest, AfterACommitConflict_IsRetried) {
    dbc_->transaction_status = TRANSACTION_OPEN;
    EXPECT_EQ(2U, AttemptsForAConflict());
    EXPECT_EQ(1, g_exec_direct_calls);
}

// RDS_InitializeConnection up to a working chain: the environment already holds a loader for the driver's path, which
// doesn't load, and a base environment handle.
class DsqlOccRetryChainTest : public testing::Test {
protected:
    const char* const FAKE_DRIVER_PATH = "/nonexistent/occ-retry-test-driver.so";
    ENV* env_ = nullptr;
    int base_env_stand_in_ = 0;
    // Whether the last HeadIs connection kept the text of a statement it prepared.
    bool kept_prepared_text_ = false;

    void SetUp() override {
        env_ = new ENV();
        env_->driver_lib_loader = std::make_shared<RdsLibLoader>(FAKE_DRIVER_PATH);
        env_->wrapped_env = static_cast<SQLHENV>(&base_env_stand_in_);
    }

    void TearDown() override { delete env_; }

    // Whether the outermost plugin RDS_InitializeConnection builds for these settings is a Plugin. Also prepares a
    // statement over the fake base driver and sets kept_prepared_text_.
    template <typename Plugin>
    bool HeadIs(const std::map<std::string, std::string>& settings) {
        DBC dbc;
        dbc.env = env_;
        dbc.conn_attr = settings;
        dbc.conn_attr.insert_or_assign(KEY_BASE_DRIVER, FAKE_DRIVER_PATH);
        EXPECT_EQ(SQL_SUCCESS, RDS_InitializeConnection(&dbc, ""));
        kept_prepared_text_ = KeepsPreparedText(dbc);
        const std::shared_ptr<PluginManager> plugin_manager = dbc.service_container->GetPluginManager();
        return plugin_manager && dynamic_cast<Plugin*>(plugin_manager->GetPluginChain().get()) != nullptr;
    }

    bool KeepsPreparedText(DBC& dbc) {
        const std::shared_ptr<RdsLibLoader> loader = env_->driver_lib_loader;
        env_->driver_lib_loader = std::make_shared<FakeBaseDriver>();
        g_prepare_result = SQL_SUCCESS;
        int base_stmt_stand_in = 0;
        STMT stmt;
        stmt.dbc = &dbc;
        stmt.wrapped_stmt = static_cast<SQLHSTMT>(&base_stmt_stand_in);
        TestText text(UPDATE_STATEMENT);
        EXPECT_EQ(SQL_SUCCESS, RDS_SQLPrepare(&stmt, text.Get(), SQL_NTS));
        stmt.wrapped_stmt = SQL_NULL_HSTMT;
        env_->driver_lib_loader = loader;
        return !stmt.prepared_text.empty();
    }
};

// Outermost, so a retry runs the whole chain below it again; only with ENABLE_OCC_RETRY=1.
TEST_F(DsqlOccRetryChainTest, DsqlRetryOn_PutsThePluginOutermost) {
    EXPECT_TRUE(HeadIs<DsqlOccRetryPlugin>({{KEY_SERVER, DSQL_HOST}, {KEY_ENABLE_OCC_RETRY, VALUE_BOOL_TRUE}}));
    EXPECT_TRUE(kept_prepared_text_);
    EXPECT_FALSE(HeadIs<DsqlOccRetryPlugin>({{KEY_SERVER, DSQL_HOST}, {KEY_ENABLE_OCC_RETRY, VALUE_BOOL_FALSE}}));
}

// Another database keeps the chain it had before the OCC options existed: DefaultPlugin alone, and SQLPrepare keeps no
// text.
TEST_F(DsqlOccRetryChainTest, OtherDatabase_KeepsItsChain) {
    EXPECT_TRUE(HeadIs<DefaultPlugin>({{KEY_SERVER, "localhost"}}));
    EXPECT_FALSE(kept_prepared_text_);
    EXPECT_TRUE(HeadIs<DefaultPlugin>({{KEY_SERVER, "localhost"}, {KEY_ENABLE_OCC_RETRY, VALUE_BOOL_FALSE}}));
    EXPECT_FALSE(kept_prepared_text_);
}
