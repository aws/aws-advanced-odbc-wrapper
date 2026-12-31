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
#include <cstdlib>
#include <string>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/error.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_strings.h"

class ErrorHandlingTest : public testing::Test {
protected:
    ENV* env_ = nullptr;
    DBC* dbc_ = nullptr;
    STMT* stmt_ = nullptr;
    DESC* desc_ = nullptr;

    void SetUp() override {
        env_ = new ENV();
        dbc_ = new DBC();
        dbc_->env = env_;
        stmt_ = new STMT();
        stmt_->dbc = dbc_;
        desc_ = new DESC();
        desc_->dbc = dbc_;
    }

    void TearDown() override {
        delete desc_;
        delete stmt_;
        delete dbc_;
        delete env_;
    }
};

// HasEnvAccess tests

TEST_F(ErrorHandlingTest, HasEnvAccess_NullEnv) {
    EXPECT_FALSE(HasEnvAccess<ENV>(nullptr));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_ValidEnv) {
    EXPECT_TRUE(HasEnvAccess<ENV>(env_));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_NullDbc) {
    EXPECT_FALSE(HasEnvAccess<DBC>(nullptr));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_DbcNullEnv) {
    DBC local_dbc{};
    local_dbc.env = nullptr;
    EXPECT_FALSE(HasEnvAccess<DBC>(&local_dbc));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_ValidDbc) {
    EXPECT_TRUE(HasEnvAccess<DBC>(dbc_));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_NullStmt) {
    EXPECT_FALSE(HasEnvAccess<STMT>(nullptr));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_StmtNullDbc) {
    STMT local_stmt{};
    local_stmt.dbc = nullptr;
    EXPECT_FALSE(HasEnvAccess<STMT>(&local_stmt));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_StmtDbcNullEnv) {
    DBC local_dbc{};
    local_dbc.env = nullptr;
    STMT local_stmt{};
    local_stmt.dbc = &local_dbc;
    EXPECT_FALSE(HasEnvAccess<STMT>(&local_stmt));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_ValidStmt) {
    EXPECT_TRUE(HasEnvAccess<STMT>(stmt_));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_NullDesc) {
    EXPECT_FALSE(HasEnvAccess<DESC>(nullptr));
}

TEST_F(ErrorHandlingTest, HasEnvAccess_ValidDesc) {
    EXPECT_TRUE(HasEnvAccess<DESC>(desc_));
}

// HasWrappedHandle tests

TEST_F(ErrorHandlingTest, HasWrappedHandle_EnvNull) {
    EXPECT_FALSE(HasWrappedHandle(env_));
}

TEST_F(ErrorHandlingTest, HasWrappedHandle_DbcNull) {
    EXPECT_FALSE(HasWrappedHandle(dbc_));
}

TEST_F(ErrorHandlingTest, HasWrappedHandle_StmtNull) {
    EXPECT_FALSE(HasWrappedHandle(stmt_));
}

TEST_F(ErrorHandlingTest, HasWrappedHandle_DescNull) {
    EXPECT_FALSE(HasWrappedHandle(desc_));
}

// ClearError tests

TEST_F(ErrorHandlingTest, ClearError_NullSafe) {
    ClearError(static_cast<ENV*>(nullptr));
    ClearError(static_cast<DBC*>(nullptr));
    ClearError(static_cast<STMT*>(nullptr));
    ClearError(static_cast<DESC*>(nullptr));
}

TEST_F(ErrorHandlingTest, ClearError_ResetsEnv) {
    env_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    env_->sql_error_called = 1;
    ClearError(env_);
    EXPECT_FALSE(env_->err);
    EXPECT_EQ(0, env_->sql_error_called);
}

TEST_F(ErrorHandlingTest, ClearError_ResetsDbc) {
    dbc_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    dbc_->sql_error_called = 1;
    ClearError(dbc_);
    EXPECT_FALSE(dbc_->err);
    EXPECT_EQ(0, dbc_->sql_error_called);
}

TEST_F(ErrorHandlingTest, ClearError_ResetsStmt) {
    stmt_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    stmt_->sql_error_called = 1;
    ClearError(stmt_);
    EXPECT_FALSE(stmt_->err);
    EXPECT_EQ(0, stmt_->sql_error_called);
}

TEST_F(ErrorHandlingTest, ClearError_ResetsDesc) {
    desc_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    desc_->sql_error_called = 1;
    ClearError(desc_);
    EXPECT_FALSE(desc_->err);
    EXPECT_EQ(0, desc_->sql_error_called);
}

TEST_F(ErrorHandlingTest, AllocConnection_ClearsTheEnvRecord) {
    env_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    SQLHDBC dbc = SQL_NULL_HDBC;
    ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_DBC, env_, &dbc));
    EXPECT_FALSE(env_->err);
    EXPECT_EQ(SQL_SUCCESS, RDS_FreeConnect(dbc));

    env_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    ASSERT_EQ(SQL_SUCCESS, SQLAllocConnect(env_, &dbc));
    EXPECT_FALSE(env_->err);
    EXPECT_EQ(SQL_SUCCESS, RDS_FreeConnect(dbc));
}

TEST_F(ErrorHandlingTest, RdsSetEnvAttr_ClearsTheEnvRecord) {
    env_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetEnvAttr(env_, SQL_ATTR_OUTPUT_NTS, reinterpret_cast<SQLPOINTER>(SQL_TRUE), 0));
    EXPECT_FALSE(env_->err);
}

// NextErrorRecord tests

TEST_F(ErrorHandlingTest, NextErrorRecord_NullReturnsZero) {
    EXPECT_EQ(0, NextErrorRecord<ENV>(nullptr));
    EXPECT_EQ(0, NextErrorRecord<DBC>(nullptr));
    EXPECT_EQ(0, NextErrorRecord<STMT>(nullptr));
    EXPECT_EQ(0, NextErrorRecord<DESC>(nullptr));
}

TEST_F(ErrorHandlingTest, NextErrorRecord_FirstCallReturnsOne) {
    env_->sql_error_called = 0;
    EXPECT_EQ(1, NextErrorRecord<ENV>(env_));
    EXPECT_EQ(1, env_->sql_error_called);
}

TEST_F(ErrorHandlingTest, NextErrorRecord_SecondCallReturnsZero) {
    env_->sql_error_called = 0;
    NextErrorRecord<ENV>(env_);
    EXPECT_EQ(0, NextErrorRecord<ENV>(env_));
}

// Invalid handle return tests

TEST_F(ErrorHandlingTest, RdsAllocDbc_NullEnvReturnsInvalidHandle) {
    SQLHDBC out = nullptr;
    EXPECT_EQ(SQL_INVALID_HANDLE, RDS_AllocDbc(nullptr, &out));
}

TEST_F(ErrorHandlingTest, RdsFreeEnv_NullReturnsInvalidHandle) {
    EXPECT_EQ(SQL_INVALID_HANDLE, RDS_FreeEnv(nullptr));
}

// ERR_INFO unique_ptr ownership tests

TEST_F(ErrorHandlingTest, UniquePtr_OwnershipTransfer) {
    auto err = std::make_unique<ErrInfo>("original", ERR_GENERAL_ERROR);
    stmt_->err = std::move(err);
    EXPECT_TRUE(stmt_->err);
    EXPECT_EQ("original", stmt_->err->error_msg);
    EXPECT_EQ("HY000", stmt_->err->sqlstate);
}

TEST_F(ErrorHandlingTest, UniquePtr_ReassignmentDeletesPrevious) {
    stmt_->err = std::make_unique<ErrInfo>("first", ERR_GENERAL_ERROR);
    stmt_->err = std::make_unique<ErrInfo>("second", ERR_MEMORY_ALLOCATION_ERROR);
    EXPECT_EQ("second", stmt_->err->error_msg);
    EXPECT_EQ("HY001", stmt_->err->sqlstate);
}

TEST_F(ErrorHandlingTest, UniquePtr_ResetCleansUp) {
    stmt_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);
    stmt_->err.reset();
    EXPECT_FALSE(stmt_->err);
}

// SQLGetDiagRec returns correct messages

TEST_F(ErrorHandlingTest, DiagRec_ReturnsErrMessage) {
    dbc_->err = std::make_unique<ErrInfo>("Connection failed", ERR_COMMUNICATION_LINK_FAILURE);

    SQLTCHAR sql_state[MAX_SQL_STATE_LEN] = {0};
    SQLINTEGER native_error = 0;
    SQLTCHAR message[MAX_MSG_LEN] = {0};
    SQLSMALLINT text_length = 0;

    SQLRETURN ret = RDS_SQLGetDiagRec(
        SQL_HANDLE_DBC, dbc_, 1,
        sql_state, &native_error, message, MAX_MSG_LEN, &text_length, false);

    EXPECT_EQ(SQL_SUCCESS, ret);
#ifndef UNICODE
    EXPECT_STREQ("08S01", reinterpret_cast<const char*>(sql_state));
    EXPECT_STREQ("Connection failed", reinterpret_cast<const char*>(message));
#endif
    EXPECT_EQ(static_cast<SQLINTEGER>(ERR_COMMUNICATION_LINK_FAILURE), native_error);
}

// SQLGetDiagField copies the handle's ErrInfo before reading it, so every field
// has to survive a copy. is_odbc3_subclass used to be dropped by a hand-written
// copy constructor, which made SQL_DIAG_SUBCLASS_ORIGIN always report ISO 9075.

TEST_F(ErrorHandlingTest, ErrInfo_CopyPreservesOdbc3Subclass) {
    const ErrInfo source("Connection failed", ERR_COMMUNICATION_LINK_FAILURE);
    ASSERT_TRUE(source.is_odbc3_subclass);

    const ErrInfo copy(source);

    EXPECT_EQ(source.error_msg, copy.error_msg);
    EXPECT_EQ(source.sqlstate, copy.sqlstate);
    EXPECT_EQ(source.native_err, copy.native_err);
    EXPECT_EQ(source.ret_code, copy.ret_code);
    EXPECT_EQ(source.is_odbc3_subclass, copy.is_odbc3_subclass);
}

TEST_F(ErrorHandlingTest, DiagField_SubclassOriginReportsOdbc3ForSubclassState) {
    // 08S01 is an ODBC 3 subclass.
    dbc_->err = std::make_unique<ErrInfo>("Connection failed", ERR_COMMUNICATION_LINK_FAILURE);

    SQLTCHAR origin[MAX_SQL_STATE_LEN * 4] = {0};
    SQLSMALLINT length = 0;
    const SQLRETURN ret = RDS_SQLGetDiagField(
        SQL_HANDLE_DBC, dbc_, 1, SQL_DIAG_SUBCLASS_ORIGIN,
        origin, sizeof(origin), &length);

    EXPECT_EQ(SQL_SUCCESS, ret);
    EXPECT_STREQ("ODBC 3.0", AS_UTF8_CSTR(origin));
}

TEST_F(ErrorHandlingTest, DiagField_SubclassOriginReportsIsoForNonSubclassState) {
    // HY000 is not an ODBC 3 subclass.
    dbc_->err = std::make_unique<ErrInfo>("General error", ERR_GENERAL_ERROR);

    SQLTCHAR origin[MAX_SQL_STATE_LEN * 4] = {0};
    SQLSMALLINT length = 0;
    const SQLRETURN ret = RDS_SQLGetDiagField(
        SQL_HANDLE_DBC, dbc_, 1, SQL_DIAG_SUBCLASS_ORIGIN,
        origin, sizeof(origin), &length);

    EXPECT_EQ(SQL_SUCCESS, ret);
    EXPECT_STREQ("ISO 9075", AS_UTF8_CSTR(origin));
}

TEST_F(ErrorHandlingTest, ErrInfo_NullCStringYieldsEmptyMessage) {
    const char* null_msg = nullptr;
    const ErrInfo err(null_msg, ERR_COMMUNICATION_LINK_FAILURE);

    EXPECT_TRUE(err.error_msg.empty());
    EXPECT_EQ("08S01", err.sqlstate);
    EXPECT_EQ(SQL_ERROR, err.ret_code);
    EXPECT_TRUE(err.is_odbc3_subclass);
}

TEST_F(ErrorHandlingTest, DiagRec_EmptyMessageStillReportsSqlState) {
    dbc_->err = std::make_unique<ErrInfo>("", ERR_COMMUNICATION_LINK_FAILURE);

    SQLTCHAR sql_state[MAX_SQL_STATE_LEN] = {0};
    SQLINTEGER native_error = 0;
    SQLTCHAR message[MAX_MSG_LEN] = {0};
    SQLSMALLINT text_length = 0;

    const SQLRETURN ret = RDS_SQLGetDiagRec(
        SQL_HANDLE_DBC, dbc_, 1,
        sql_state, &native_error, message, MAX_MSG_LEN, &text_length, false);

    EXPECT_EQ(SQL_SUCCESS, ret);
#ifndef UNICODE
    EXPECT_STREQ("08S01", reinterpret_cast<const char*>(sql_state));
#endif
    EXPECT_EQ(static_cast<SQLINTEGER>(ERR_COMMUNICATION_LINK_FAILURE), native_error);
}

TEST_F(ErrorHandlingTest, DiagField_EmptyMessageTextWritesEmptyString) {
    dbc_->err = std::make_unique<ErrInfo>("", ERR_COMMUNICATION_LINK_FAILURE);

    SQLTCHAR message[MAX_MSG_LEN];
    std::fill_n(message, MAX_MSG_LEN, 'X');
    SQLSMALLINT length = -1;

    const SQLRETURN ret = RDS_SQLGetDiagField(
        SQL_HANDLE_DBC, dbc_, 1, SQL_DIAG_MESSAGE_TEXT,
        message, sizeof(message), &length);

    EXPECT_EQ(SQL_SUCCESS, ret);
    EXPECT_STREQ("", AS_UTF8_CSTR(message));
    EXPECT_EQ(0, length);
}

TEST_F(ErrorHandlingTest, DiagField_ConnectionNameWithoutDsnWritesEmptyString) {
    dbc_->err = std::make_unique<ErrInfo>("Connection failed", ERR_COMMUNICATION_LINK_FAILURE);
    ASSERT_FALSE(dbc_->conn_attr.contains(KEY_DSN));

    SQLTCHAR conn_name[MAX_MSG_LEN];
    std::fill_n(conn_name, MAX_MSG_LEN, 'X');
    SQLSMALLINT length = -1;

    const SQLRETURN ret = RDS_SQLGetDiagField(
        SQL_HANDLE_DBC, dbc_, 1, SQL_DIAG_CONNECTION_NAME,
        conn_name, sizeof(conn_name), &length);

    EXPECT_EQ(SQL_SUCCESS, ret);
    EXPECT_STREQ("", AS_UTF8_CSTR(conn_name));
    EXPECT_EQ(0, length);
}

TEST_F(ErrorHandlingTest, DiagField_MessageTextIsReturnedInFull) {
    dbc_->err = std::make_unique<ErrInfo>("Connection failed", ERR_COMMUNICATION_LINK_FAILURE);

    SQLTCHAR message[MAX_MSG_LEN] = {0};
    SQLSMALLINT length = 0;

    const SQLRETURN ret = RDS_SQLGetDiagField(
        SQL_HANDLE_DBC, dbc_, 1, SQL_DIAG_MESSAGE_TEXT,
        message, sizeof(message), &length);

    EXPECT_EQ(SQL_SUCCESS, ret);
    EXPECT_STREQ("Connection failed", AS_UTF8_CSTR(message));
}

TEST_F(ErrorHandlingTest, DiagRec_RecordTwoReturnsNoData) {
    dbc_->err = std::make_unique<ErrInfo>("test", ERR_GENERAL_ERROR);

    SQLTCHAR sql_state[MAX_SQL_STATE_LEN] = {0};
    SQLINTEGER native_error = 0;
    SQLTCHAR message[MAX_MSG_LEN] = {0};
    SQLSMALLINT text_length = 0;

    SQLRETURN ret = RDS_SQLGetDiagRec(
        SQL_HANDLE_DBC, dbc_, 2,
        sql_state, &native_error, message, MAX_MSG_LEN, &text_length, false);

    EXPECT_EQ(SQL_NO_DATA, ret);
}

TEST_F(ErrorHandlingTest, InitializeConnection_UnloadableDriverReturnsErrorDiagnostic) {
    dbc_->conn_attr[KEY_BASE_DRIVER] = "/nonexistent/path/no-such-driver.so";

    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));

    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("IM003", dbc_->err->sqlstate);
    const std::string& message = dbc_->err->error_msg;
    EXPECT_NE(std::string::npos, message.find("/nonexistent/path/no-such-driver.so"));
    EXPECT_FALSE(env_->driver_lib_loader);
}

TEST_F(ErrorHandlingTest, InitializeConnection_UnregisteredDriverNameReturnsErrorDiagnostic) {
    dbc_->conn_attr[KEY_BASE_DRIVER] = "DefinitelyNotARegisteredOdbcDriver123";

    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));

    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("IM003", dbc_->err->sqlstate);
    const std::string& message = dbc_->err->error_msg;
    EXPECT_NE(std::string::npos, message.find("DefinitelyNotARegisteredOdbcDriver123"));
    EXPECT_FALSE(env_->driver_lib_loader);
}

TEST_F(ErrorHandlingTest, InitializeConnection_NoDriverKeepsExistingDiagnostic) {
    EXPECT_EQ(SQL_ERROR, RDS_InitializeConnection(dbc_, ""));

    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ(static_cast<SQLINTEGER>(ERR_NO_UNDER_LYING_DRIVER), dbc_->err->native_err);
}

TEST_F(ErrorHandlingTest, DiagRec_InvalidHandleType) {
    SQLTCHAR sql_state[MAX_SQL_STATE_LEN] = {0};
    SQLINTEGER native_error = 0;
    SQLTCHAR message[MAX_MSG_LEN] = {0};
    SQLSMALLINT text_length = 0;
    
    const SQLSMALLINT invalid_handle_type = 999;
    SQLRETURN ret = RDS_SQLGetDiagRec(invalid_handle_type, dbc_, 1, sql_state, &native_error, message, MAX_MSG_LEN, &text_length, false);

    EXPECT_EQ(SQL_INVALID_HANDLE, ret);
}

// On Unix the test DSNs come from resources/odbc.ini through ODBCSYSINI. Windows DSNs live in the registry.
#ifndef _WIN32
namespace {
const bool ODBCSYSINI_SET = [] {
    setenv("ODBCSYSINI", AWS_PROFILE_TEST_RESOURCES_DIR, 1);
    return true;
}();

// Text as the app passes it, with NULs after it: the Unicode SQLConnect also reads the DSN name as 4-byte text, and
// the padding keeps that read inside the buffer.
std::vector<SQLTCHAR> AppString(const std::string& text) {
#ifdef UNICODE
    const std::vector<uint16_t> utf16 = ConvertUTF8ToUTF16(text);
    std::vector<SQLTCHAR> out(utf16.begin(), utf16.end());
#else
    std::vector<SQLTCHAR> out(text.begin(), text.end());
#endif
    out.resize(out.size() + 4, 0);
    return out;
}
} // namespace

// An empty user name or password, or a NameLength of 0, is treated as not given: the DSN's UID and PWD stay. A
// non-empty one still replaces them.
TEST_F(ErrorHandlingTest, Connect_EmptyUserAndPassword_KeepTheDsnValues) {
    std::vector<SQLTCHAR> dsn = AppString("dsn-with-uid");
    std::vector<SQLTCHAR> empty = AppString("");
    std::vector<SQLTCHAR> user = AppString("other_user");

    // No base driver to load: the connect fails after reading the arguments.
    EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(dbc_, dsn.data(), SQL_NTS, empty.data(), SQL_NTS, empty.data(), SQL_NTS));
    EXPECT_EQ("app_user", dbc_->conn_attr[KEY_DB_USERNAME]);
    EXPECT_EQ("dsn_password", dbc_->conn_attr[KEY_DB_PASSWORD]);

    EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(dbc_, dsn.data(), SQL_NTS, user.data(), 0, user.data(), 0));
    EXPECT_EQ("app_user", dbc_->conn_attr[KEY_DB_USERNAME]);
    EXPECT_EQ("dsn_password", dbc_->conn_attr[KEY_DB_PASSWORD]);

    EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(dbc_, dsn.data(), SQL_NTS, user.data(), SQL_NTS, user.data(), SQL_NTS));
    EXPECT_EQ("other_user", dbc_->conn_attr[KEY_DB_USERNAME]);
    EXPECT_EQ("other_user", dbc_->conn_attr[KEY_DB_PASSWORD]);
}

#ifdef UNICODE
// NameLength counts characters: a non-ASCII name keeps all of them, though its UTF-8 is longer than NameLength bytes.
TEST_F(ErrorHandlingTest, Connect_KeepsNameLengthCharactersOfANonAsciiName) {
    std::vector<SQLTCHAR> dsn = AppString("no-such-dsn");
    std::vector<SQLTCHAR> user = AppString("J\xC3\xBCrgenX");

    // No base driver to load: the connect fails after reading the names.
    EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(dbc_, dsn.data(), SQL_NTS, user.data(), 6, nullptr, 0));
    EXPECT_EQ("J\xC3\xBCrgen", dbc_->conn_attr[KEY_DB_USERNAME]);
}
#endif // UNICODE

// A reused handle starts from the DSN it is given: a value an earlier connect left, such as a user name or a host a
// plugin wrote, doesn't win over the DSN's or carry over.
TEST_F(ErrorHandlingTest, Connect_ReusedHandle_StartsFromItsArguments) {
    dbc_->conn_attr = {{KEY_DB_USERNAME, "first_user"}, {KEY_SERVER, "first.example.com"}};
    std::vector<SQLTCHAR> dsn = AppString("dsn-with-uid");

    EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(dbc_, dsn.data(), SQL_NTS, nullptr, 0, nullptr, 0));
    EXPECT_EQ("app_user", dbc_->conn_attr[KEY_DB_USERNAME]);
    EXPECT_FALSE(dbc_->conn_attr.contains(KEY_SERVER));
}
#endif // _WIN32

#ifdef UNICODE
TEST_F(ErrorHandlingTest, SetCursorName_KeepsNameLengthCharactersOfANonAsciiName) {
    dbc_->plugin_service = std::make_shared<PluginService>(nullptr, env_, std::map<std::string, std::string>{}, "");
    SQLTCHAR name[] = {'c', 0xFC, 'r', 's', 'o', 'r', 'X', 0};

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetCursorName(stmt_, name, 6));
    EXPECT_EQ("c\xC3\xBCrsor", stmt_->cursor_name);
}
#endif // UNICODE

// A connect on a connected handle fails with 08002 and leaves the connection's attributes as they are.
TEST_F(ErrorHandlingTest, Connect_OnAConnectedHandle_Posts08002) {
    dbc_->conn_status = CONN_CONNECTED;
    dbc_->conn_attr = {{KEY_SERVER, "live.example.com"}};
    SQLTCHAR dsn[] = {'D', 'S', 'N', '=', 'x', 0};  // The SQLDriverConnect string; dsn + 4 is the DSN name

    EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(dbc_, dsn + 4, SQL_NTS, nullptr, 0, nullptr, 0));
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("08002", dbc_->err->sqlstate);

    dbc_->err.reset();
    EXPECT_EQ(SQL_ERROR, RDS_SQLDriverConnect(dbc_, nullptr, dsn, SQL_NTS, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("08002", dbc_->err->sqlstate);
    EXPECT_EQ("live.example.com", dbc_->conn_attr[KEY_SERVER]);
}

namespace {

class ExecuteRecordingPlugin : public BasePlugin {
public:
    bool executed = false;
    std::string text;

    SQLRETURN Execute(SQLHSTMT, SQLTCHAR* StatementText, SQLINTEGER) override {
        executed = true;
        text = AS_UTF8_CSTR(StatementText);
        return SQL_SUCCESS;
    }
};

}  // namespace

TEST_F(ErrorHandlingTest, ExecDirect_ZeroTextLengthReturnsInvalidLength) {
    ExecuteRecordingPlugin plugin;
    dbc_->plugin_service = std::make_shared<PluginService>(nullptr, env_, std::map<std::string, std::string>{}, "");
    dbc_->plugin_head = &plugin;
    SQLTCHAR text[] = {'S', 'E', 'L', 'E', 'C', 'T', ' ', '1', 0};

    EXPECT_EQ(SQL_ERROR, RDS_SQLExecDirect(stmt_, text, 0));

    ASSERT_TRUE(stmt_->err);
    EXPECT_EQ("HY090", stmt_->err->sqlstate);
    EXPECT_FALSE(plugin.executed);
}

// An empty or null text runs nothing: the plugin chain would take an empty text for SQLExecute.
TEST_F(ErrorHandlingTest, ExecDirect_EmptyTextRunsNothing) {
    ExecuteRecordingPlugin plugin;
    dbc_->plugin_service = std::make_shared<PluginService>(nullptr, env_, std::map<std::string, std::string>{}, "");
    dbc_->plugin_head = &plugin;
    SQLTCHAR empty[] = {0};
    SQLTCHAR lead_nul[] = {0, 'x', 0};
    const struct {
        SQLTCHAR* text;
        SQLINTEGER length;
        const char* sqlstate;
    } cases[] = {
        {empty, SQL_NTS, "HY090"},
        {lead_nul, 2, "HY090"},
        {nullptr, SQL_NTS, "HY009"},
    };
    for (const auto& c : cases) {
        EXPECT_EQ(SQL_ERROR, RDS_SQLExecDirect(stmt_, c.text, c.length)) << c.sqlstate;
        ASSERT_TRUE(stmt_->err);
        EXPECT_EQ(c.sqlstate, stmt_->err->sqlstate);
    }
    EXPECT_FALSE(plugin.executed);
}

#ifndef UNICODE
// An ANSI app's lengths count bytes, and the text is read no further: "COMMITX" with a TextLength of 6 is a COMMIT.
TEST_F(ErrorHandlingTest, ExecDirect_AnsiChainGetsTextLengthBytes) {
    ExecuteRecordingPlugin plugin;
    dbc_->plugin_head = &plugin;
    SQLTCHAR text[] = {'C', 'O', 'M', 'M', 'I', 'T', 'X', 0};

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLExecDirect(stmt_, text, 6));
    EXPECT_EQ("COMMIT", plugin.text);
}

TEST_F(ErrorHandlingTest, DriverConnect_AnsiReadsStringLength1Bytes) {
    std::string text = "UID=adminX";

    // No base driver to load: the connect fails after parsing the string.
    EXPECT_EQ(SQL_ERROR, RDS_SQLDriverConnect(dbc_, nullptr, AS_SQLTCHAR(text), 9, nullptr, 0, nullptr,
        SQL_DRIVER_NOPROMPT));
    EXPECT_EQ("admin", dbc_->conn_attr[KEY_DB_USERNAME]);
}
#endif // UNICODE

// SQLGetInfo strings the wrapper answers itself: BufferLength and *StringLengthPtr count bytes of the app's characters.
#ifdef UNICODE
// 11 bytes hold 5 whole characters: a 4-character prefix and its terminator, with nothing written past them.
TEST_F(ErrorHandlingTest, GetInfo_CutValueIsATerminatedPrefixInsideTheBuffer) {
    const std::string name = DRIVER_NAME;
    std::vector<SQLTCHAR> buf(64, 0xABAB);
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLGetInfo(dbc_, SQL_DRIVER_NAME, buf.data(), 11, &length));
    for (size_t i = 0; i < 4; i++) {
        EXPECT_EQ(static_cast<SQLTCHAR>(name[i]), buf[i]);
    }
    EXPECT_EQ(0, buf[4]);
    for (size_t i = 5; i < buf.size(); i++) {
        EXPECT_EQ(0xABAB, buf[i]) << "at " << i;
    }
    EXPECT_EQ(static_cast<SQLSMALLINT>(name.size() * sizeof(SQLTCHAR)), length);
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("01004", dbc_->err->sqlstate);
}

TEST_F(ErrorHandlingTest, GetInfo_FourByteAppGetsFourByteCharacters) {
    env_->use_4_bytes_user_app = true;
    const std::string name = DRIVER_NAME;
    std::vector<uint32_t> buf(64, 0xFFFFFFFF);
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetInfo(dbc_, SQL_DRIVER_NAME, buf.data(),
        static_cast<SQLSMALLINT>(buf.size() * sizeof(uint32_t)), &length));
    for (size_t i = 0; i < name.size(); i++) {
        EXPECT_EQ(static_cast<uint32_t>(name[i]), buf[i]) << "at " << i;
    }
    EXPECT_EQ(0u, buf[name.size()]);
    EXPECT_EQ(static_cast<SQLSMALLINT>(name.size() * sizeof(uint32_t)), length);
}
#else
TEST_F(ErrorHandlingTest, GetInfo_CutValueIsATerminatedPrefixWithARecord) {
    const std::string name = DRIVER_NAME;
    std::vector<char> buf(64, 'X');
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLGetInfo(dbc_, SQL_DRIVER_NAME, buf.data(), 5, &length));
    EXPECT_EQ(name.substr(0, 4), std::string(buf.data()));
    for (size_t i = 5; i < buf.size(); i++) {
        EXPECT_EQ('X', buf[i]) << "at " << i;
    }
    EXPECT_EQ(static_cast<SQLSMALLINT>(name.size()), length);
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("01004", dbc_->err->sqlstate);
}
#endif

// SQL_ASYNC_DBC_FUNCTIONS is an SQLUINTEGER, and the call replaces an earlier record of the wrapper.
TEST_F(ErrorHandlingTest, GetInfo_AsyncDbcFunctionsIsAnSqlUinteger) {
    dbc_->err = std::make_unique<ErrInfo>("An earlier call", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
    SQLUINTEGER value = 0xFFFFFFFF;
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetInfo(dbc_, SQL_ASYNC_DBC_FUNCTIONS, &value, sizeof(value), &length));
    EXPECT_EQ(static_cast<SQLUINTEGER>(SQL_ASYNC_DBC_CAPABLE), value);
    EXPECT_EQ(static_cast<SQLSMALLINT>(sizeof(SQLUINTEGER)), length);
    EXPECT_FALSE(dbc_->err);
}

// A negative BufferLength is an error with nothing written. It was taken as a huge size, which wrote the whole string,
// or a NUL just before the buffer: so each buffer has guard characters on both sides.
namespace {
constexpr SQLTCHAR GUARD = 0x5A;
constexpr size_t GUARD_UNITS = 8;

std::vector<SQLTCHAR> GuardedBuffer() {
    return std::vector<SQLTCHAR>(GUARD_UNITS + 64, GUARD);
}

bool Untouched(const std::vector<SQLTCHAR>& buf) {
    return std::all_of(buf.begin(), buf.end(), [](const SQLTCHAR unit) { return unit == GUARD; });
}
}  // namespace

TEST_F(ErrorHandlingTest, GetInfo_NegativeBufferLengthIsHY090) {
    std::vector<SQLTCHAR> out = GuardedBuffer();
    SQLSMALLINT length = 77;

    EXPECT_EQ(SQL_ERROR, RDS_SQLGetInfo(dbc_, SQL_DRIVER_NAME, out.data() + GUARD_UNITS, -1, &length));
    EXPECT_TRUE(Untouched(out));
    EXPECT_EQ(77, length);
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("HY090", dbc_->err->sqlstate);
}

TEST_F(ErrorHandlingTest, GetCursorName_NegativeBufferLengthIsHY090) {
    std::vector<SQLTCHAR> out = GuardedBuffer();
    SQLSMALLINT length = 77;

    EXPECT_EQ(SQL_ERROR, RDS_SQLGetCursorName(stmt_, out.data() + GUARD_UNITS, -1, &length));
    EXPECT_TRUE(Untouched(out));
    EXPECT_EQ(77, length);
    ASSERT_TRUE(stmt_->err);
    EXPECT_EQ("HY090", stmt_->err->sqlstate);
}

// The diagnostic functions post no record about themselves.
TEST_F(ErrorHandlingTest, DiagRec_NegativeBufferLengthIsAnError) {
    dbc_->err = std::make_unique<ErrInfo>("wrapper message", ERR_GENERAL_ERROR);
    std::vector<SQLTCHAR> state = GuardedBuffer();
    std::vector<SQLTCHAR> message = GuardedBuffer();
    SQLINTEGER native = 77;
    SQLSMALLINT length = 77;

    EXPECT_EQ(SQL_ERROR, RDS_SQLGetDiagRec(SQL_HANDLE_DBC, dbc_, 1, state.data() + GUARD_UNITS, &native,
        message.data() + GUARD_UNITS, -1, &length, false));
    EXPECT_TRUE(Untouched(state));
    EXPECT_TRUE(Untouched(message));
    EXPECT_EQ(77, native);
    EXPECT_EQ(77, length);
}

TEST_F(ErrorHandlingTest, DiagField_NegativeBufferLengthIsAnErrorForAStringField) {
    stmt_->err = std::make_unique<ErrInfo>("SQLExecDirect - Connection not open", ERR_CONNECTION_NOT_OPEN);
    std::vector<SQLTCHAR> message = GuardedBuffer();
    SQLSMALLINT length = 77;

    EXPECT_EQ(SQL_ERROR, RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 1, SQL_DIAG_MESSAGE_TEXT,
        message.data() + GUARD_UNITS, -1, &length));
    EXPECT_TRUE(Untouched(message));
    EXPECT_EQ(77, length);

    SQLINTEGER native = 0;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 1, SQL_DIAG_NATIVE, &native, -1, nullptr));
    EXPECT_EQ(static_cast<SQLINTEGER>(ERR_CONNECTION_NOT_OPEN), native);
}

// SQLGetDiagRecW for the wrapper's own record: the message length counts the app's characters.
#ifdef UNICODE
TEST_F(ErrorHandlingTest, DiagRec_WrapperMessageLengthCountsTheAppCharacters) {
    // 12 UTF-16 units, 13 UTF-8 bytes.
    dbc_->err = std::make_unique<ErrInfo>("caf\xC3\xA9 message", ERR_GENERAL_ERROR);
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLGetDiagRec(SQL_HANDLE_DBC, dbc_, 1, nullptr, nullptr, nullptr, 0, &length,
        false));
    EXPECT_EQ(12, length);

    // U+1F600: 1 code point for a 4-byte SQLWCHAR app.
    env_->use_4_bytes_user_app = true;
    dbc_->err = std::make_unique<ErrInfo>("\xF0\x9F\x98\x80", ERR_GENERAL_ERROR);
    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLGetDiagRec(SQL_HANDLE_DBC, dbc_, 1, nullptr, nullptr, nullptr, 0, &length,
        false));
    EXPECT_EQ(1, length);
}
#endif

// An empty message is written as an empty string.
TEST_F(ErrorHandlingTest, DiagRec_EmptyWrapperMessageIsAnEmptyString) {
    dbc_->err = std::make_unique<ErrInfo>("", ERR_GENERAL_ERROR);
    std::vector<SQLTCHAR> message(8, GUARD);

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagRec(SQL_HANDLE_DBC, dbc_, 1, nullptr, nullptr, message.data(),
        static_cast<SQLSMALLINT>(message.size()), nullptr, false));
    EXPECT_EQ(0, message[0]);
}

#ifdef UNICODE
// With no record, the empty message is terminated in the app's characters: 4 bytes for a 4-byte SQLWCHAR app.
TEST_F(ErrorHandlingTest, DiagRec_NoRecordTerminatesAFourByteMessage) {
    env_->use_4_bytes_user_app = true;
    std::vector<uint32_t> message(8, 0xFFFFFFFF);

    EXPECT_EQ(SQL_NO_DATA, RDS_SQLGetDiagRec(SQL_HANDLE_DBC, dbc_, 1, nullptr, nullptr,
        reinterpret_cast<SQLTCHAR*>(message.data()), static_cast<SQLSMALLINT>(message.size()), nullptr, false));
    EXPECT_EQ(0u, message[0]);
}
#endif

// SQLGetCursorName for a statement without a base statement: the wrapper's own name, whose length counts characters. A
// cut name is a terminated prefix inside BufferLength characters, with a 01004 record.
TEST_F(ErrorHandlingTest, GetCursorName_CutWrapperNameHasA01004Record) {
    stmt_->cursor_name = "MYCURSOR";
    std::vector<SQLTCHAR> buf(32, GUARD);
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLGetCursorName(stmt_, buf.data(), 5, &length));
    for (size_t i = 0; i < 4; i++) {
        EXPECT_EQ(static_cast<SQLTCHAR>("MYCU"[i]), buf[i]) << "at " << i;
    }
    EXPECT_EQ(0, buf[4]);
    for (size_t i = 5; i < buf.size(); i++) {
        EXPECT_EQ(GUARD, buf[i]) << "at " << i;
    }
    EXPECT_EQ(8, length);
    ASSERT_TRUE(stmt_->err);
    EXPECT_EQ("01004", stmt_->err->sqlstate);
}

#ifdef UNICODE
// A 4-byte SQLWCHAR app's BufferLength counts its 4-byte characters, the terminator's included.
TEST_F(ErrorHandlingTest, GetCursorName_FourByteAppCutNameFitsItsCharacters) {
    env_->use_4_bytes_user_app = true;
    stmt_->cursor_name = "MYCURSOR";
    std::vector<uint32_t> buf(8, 0xFFFFFFFF);
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLGetCursorName(stmt_, reinterpret_cast<SQLTCHAR*>(buf.data()), 5, &length));
    EXPECT_EQ(std::vector<uint32_t>({'M', 'Y', 'C', 'U', 0, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF}), buf);
    EXPECT_EQ(8, length);
}
#endif

// Before a connect, an integer attribute set with an SQL_IS_* length is written back as that type.
TEST_F(ErrorHandlingTest, GetConnectAttr_BeforeConnectIntegerSetWithAnIsLength) {
    SQLUINTEGER timeout = 0;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(dbc_, SQL_ATTR_LOGIN_TIMEOUT, reinterpret_cast<SQLPOINTER>(30),
        SQL_IS_UINTEGER));
    EXPECT_EQ(SQL_SUCCESS, RDS_GetConnectAttr(dbc_, SQL_ATTR_LOGIN_TIMEOUT, &timeout, 0, nullptr));
    EXPECT_EQ(30u, timeout);

    // A driver-defined attribute
    SQLUSMALLINT small = 0;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(dbc_, SQL_DRIVER_CONN_ATTR_BASE, reinterpret_cast<SQLPOINTER>(7),
        SQL_IS_SMALLINT));
    EXPECT_EQ(SQL_SUCCESS, RDS_GetConnectAttr(dbc_, SQL_DRIVER_CONN_ATTR_BASE, &small, 0, nullptr));
    EXPECT_EQ(7, small);

    SQLPOINTER window = nullptr;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(dbc_, SQL_ATTR_QUIET_MODE, &timeout, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, RDS_GetConnectAttr(dbc_, SQL_ATTR_QUIET_MODE, &window, 0, nullptr));
    EXPECT_EQ(static_cast<SQLPOINTER>(&timeout), window);
}

// An ODBC environment attribute set with an SQL_IS_* length is written back as its SQLUINTEGER.
TEST_F(ErrorHandlingTest, GetEnvAttr_ReadsAnAttributeSetWithAnIsLength) {
    SQLUINTEGER version = 0;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetEnvAttr(env_, SQL_ATTR_ODBC_VERSION, reinterpret_cast<SQLPOINTER>(SQL_OV_ODBC3),
        SQL_IS_INTEGER));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetEnvAttr(env_, SQL_ATTR_ODBC_VERSION, &version, 0, nullptr));
    EXPECT_EQ(static_cast<SQLUINTEGER>(SQL_OV_ODBC3), version);
}

// An unset attribute: its ODBC default, HY010 for SQL_ATTR_ODBC_VERSION, which has none, and HY092 for an unknown one.
TEST_F(ErrorHandlingTest, GetEnvAttr_UnsetAttribute) {
    const struct {
        SQLINTEGER attribute;
        SQLUINTEGER value;
    } defaults[] = {
        {SQL_ATTR_CONNECTION_POOLING, SQL_CP_OFF},
        {SQL_ATTR_CP_MATCH, SQL_CP_STRICT_MATCH},
        {SQL_ATTR_OUTPUT_NTS, SQL_TRUE},
    };
    for (const auto& d : defaults) {
        SQLUINTEGER value = 0xFFFFFFFF;
        EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetEnvAttr(env_, d.attribute, &value, 0, nullptr)) << d.attribute;
        EXPECT_EQ(d.value, value) << d.attribute;
    }

    SQLUINTEGER value = 0;
    EXPECT_EQ(SQL_ERROR, RDS_SQLGetEnvAttr(env_, SQL_ATTR_ODBC_VERSION, &value, 0, nullptr));
    ASSERT_TRUE(env_->err);
    EXPECT_EQ("HY010", env_->err->sqlstate);
    EXPECT_EQ(SQL_ERROR, RDS_SQLGetEnvAttr(env_, 12345, &value, 0, nullptr));
    ASSERT_TRUE(env_->err);
    EXPECT_EQ("HY092", env_->err->sqlstate);

    // A later call that succeeds leaves no record.
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetEnvAttr(env_, SQL_ATTR_OUTPUT_NTS, &value, 0, nullptr));
    EXPECT_FALSE(env_->err);
}

// Before a connect, a string attribute is written back in the app's characters, with its length in bytes.
TEST_F(ErrorHandlingTest, GetConnectAttr_BeforeConnectWritesTheStoredString) {
    std::vector<SQLTCHAR> catalog = {'d', 'b', '1', 0};
    std::vector<SQLTCHAR> out(16, GUARD);
    SQLINTEGER length = 0;

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(dbc_, SQL_ATTR_CURRENT_CATALOG, catalog.data(), SQL_NTS));
    EXPECT_EQ(SQL_SUCCESS, RDS_GetConnectAttr(dbc_, SQL_ATTR_CURRENT_CATALOG, out.data(),
        static_cast<SQLINTEGER>(out.size() * sizeof(SQLTCHAR)), &length));
    EXPECT_TRUE(std::equal(catalog.begin(), catalog.end(), out.begin()));
    EXPECT_EQ(static_cast<SQLINTEGER>(3 * sizeof(SQLTCHAR)), length);

#ifdef UNICODE
    // 4 bytes a character for a 4-byte SQLWCHAR app
    env_->use_4_bytes_user_app = true;
    std::vector<uint32_t> catalog4 = {'d', 'b', '2', 0};
    std::vector<uint32_t> out4(8, 0xFFFFFFFF);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(dbc_, SQL_ATTR_CURRENT_CATALOG, catalog4.data(), SQL_NTS));
    EXPECT_EQ(SQL_SUCCESS, RDS_GetConnectAttr(dbc_, SQL_ATTR_CURRENT_CATALOG, out4.data(),
        static_cast<SQLINTEGER>(out4.size() * sizeof(uint32_t)), &length));
    EXPECT_TRUE(std::equal(catalog4.begin(), catalog4.end(), out4.begin()));
    EXPECT_EQ(static_cast<SQLINTEGER>(3 * sizeof(uint32_t)), length);
#endif
}

// A value that doesn't fit is a terminated prefix inside BufferLength, with a 01004 record. A value set with a length
// is read no further, and is a string also when the length is that of an integer.
TEST_F(ErrorHandlingTest, GetConnectAttr_BeforeConnectCutValueHasA01004Record) {
    std::vector<SQLTCHAR> catalog = {'d', 'b', 'X', 0};
    std::vector<SQLTCHAR> out(16, GUARD);
    SQLINTEGER length = 0;

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(dbc_, SQL_ATTR_CURRENT_CATALOG, catalog.data(),
        static_cast<SQLINTEGER>(2 * sizeof(SQLTCHAR))));
    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_GetConnectAttr(dbc_, SQL_ATTR_CURRENT_CATALOG, out.data(),
        static_cast<SQLINTEGER>(2 * sizeof(SQLTCHAR)), &length));
    EXPECT_EQ('d', out[0]);
    EXPECT_EQ(0, out[1]);
    EXPECT_EQ(GUARD, out[2]);
    EXPECT_EQ(static_cast<SQLINTEGER>(2 * sizeof(SQLTCHAR)), length);
    ASSERT_TRUE(dbc_->err);
    EXPECT_EQ("01004", dbc_->err->sqlstate);
}

// The wrapper's record comes first, as SQLGetDiagRec returns it, also on a handle with a base driver handle.
TEST_F(ErrorHandlingTest, DiagField_WrapperRecordBeforeBaseDriver) {
    dbc_->plugin_service = std::make_shared<PluginService>(nullptr, env_, std::map<std::string, std::string>{}, "");
    int base_handle = 0;  // no base driver: a call to it would replace the record with its own error
    env_->wrapped_env = &base_handle;
    dbc_->wrapped_dbc = &base_handle;
    stmt_->wrapped_stmt = &base_handle;
    desc_->wrapped_desc = &base_handle;
    const struct {
        SQLSMALLINT type;
        SQLHANDLE handle;
        std::unique_ptr<ErrInfo>& err;
    } handles[] = {
        {SQL_HANDLE_ENV, env_, env_->err},
        {SQL_HANDLE_DBC, dbc_, dbc_->err},
        {SQL_HANDLE_STMT, stmt_, stmt_->err},
        {SQL_HANDLE_DESC, desc_, desc_->err},
    };
    for (const auto& h : handles) {
        h.err = std::make_unique<ErrInfo>("wrapper message", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
        SQLTCHAR state[MAX_SQL_STATE_LEN * 2] = {0};
        EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagField(h.type, h.handle, 1, SQL_DIAG_SQLSTATE, state,
            static_cast<SQLSMALLINT>(sizeof(state)), nullptr)) << h.type;
        EXPECT_STREQ("HYC00", AS_UTF8_CSTR(state)) << h.type;
    }
}

#ifdef UNICODE
// A string field is written in the app's characters, a cut one as a terminated prefix; the length counts bytes.
TEST_F(ErrorHandlingTest, DiagField_StringFieldsUseTheAppCharacterType) {
    stmt_->err = std::make_unique<ErrInfo>("wrapper message", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
    std::vector<SQLTCHAR> state(8, GUARD);
    SQLSMALLINT length = 0;

    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 1, SQL_DIAG_SQLSTATE, state.data(),
        static_cast<SQLSMALLINT>(4 * sizeof(SQLTCHAR)), &length));
    EXPECT_STREQ("HYC", AS_UTF8_CSTR(state.data()));
    EXPECT_EQ(GUARD, state[4]);
    EXPECT_EQ(static_cast<SQLSMALLINT>(5 * sizeof(SQLTCHAR)), length);

    // 4 bytes a character for a 4-byte SQLWCHAR app
    env_->use_4_bytes_user_app = true;
    std::vector<uint32_t> state4(8, 0xFFFFFFFF);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 1, SQL_DIAG_SQLSTATE, state4.data(),
        static_cast<SQLSMALLINT>(state4.size() * sizeof(uint32_t)), &length));
    EXPECT_EQ((std::vector<uint32_t>{'H', 'Y', 'C', '0', '0', 0}), std::vector<uint32_t>(state4.begin(), state4.begin() + 6));
    EXPECT_EQ(static_cast<SQLSMALLINT>(5 * sizeof(uint32_t)), length);
}
#endif

// SQL_DIAG_COLUMN_NUMBER is an SQLINTEGER: nothing is written past it.
TEST_F(ErrorHandlingTest, DiagField_ColumnNumberIsAnSqlInteger) {
    stmt_->err = std::make_unique<ErrInfo>("wrapper message", ERR_GENERAL_ERROR);
    SQLINTEGER out[2] = {0, 0x5A5A5A5A};

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 1, SQL_DIAG_COLUMN_NUMBER, out, 0, nullptr));
    EXPECT_EQ(SQL_COLUMN_NUMBER_UNKNOWN, out[0]);
    EXPECT_EQ(0x5A5A5A5A, out[1]);
}

// A statement's header fields with the wrapper's record: no rows and an unknown statement. Other handles have none.
TEST_F(ErrorHandlingTest, DiagField_StatementHeaderFieldsWithAWrapperRecord) {
    stmt_->err = std::make_unique<ErrInfo>("wrapper message", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
    SQLLEN rows = 77;
    SQLINTEGER code = 77;
    SQLTCHAR function[4] = {'x', 'x', 'x', 0};

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 0, SQL_DIAG_ROW_COUNT, &rows, 0, nullptr));
    EXPECT_EQ(0, rows);
    EXPECT_EQ(SQL_SUCCESS,
        RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 0, SQL_DIAG_DYNAMIC_FUNCTION_CODE, &code, 0, nullptr));
    EXPECT_EQ(SQL_DIAG_UNKNOWN_STATEMENT, code);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagField(SQL_HANDLE_STMT, stmt_, 0, SQL_DIAG_DYNAMIC_FUNCTION, function,
        static_cast<SQLSMALLINT>(sizeof(function)), nullptr));
    EXPECT_STREQ("", AS_UTF8_CSTR(function));

    dbc_->err = std::make_unique<ErrInfo>("wrapper message", ERR_OPTIONAL_FEATURE_NOT_IMPLEMENTED);
    EXPECT_EQ(SQL_ERROR, RDS_SQLGetDiagField(SQL_HANDLE_DBC, dbc_, 0, SQL_DIAG_ROW_COUNT, &rows, 0, nullptr));
}
