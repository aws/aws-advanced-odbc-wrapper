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

#include "default_plugin.h"

#include "../driver.h"
#include "../odbcapi.h"
#include "../odbcapi_rds_helper.h"
#include "../util/connection_string_helper.h"
#include "../util/logger_wrapper.h"
#include "../util/odbc_helper.h"
#include "../util/plugin_service.h"
#include "../util/rds_lib_loader.h"
#include "../util/sql_query_analyzer.h"

DefaultPlugin::DefaultPlugin(DBC *dbc) : DefaultPlugin(dbc, nullptr) {}

DefaultPlugin::DefaultPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin) {
    this->plugin_name_ = "DefaultPlugin";
    this->odbc_helper_ = dbc->plugin_service->GetOdbcHelper();
}

SQLRETURN DefaultPlugin::Connect(
    SQLHDBC        ConnectionHandle,
    SQLHWND        WindowHandle,
    SQLTCHAR *     OutConnectionString,
    SQLSMALLINT    BufferLength,
    SQLSMALLINT *  StringLengthPtr,
    SQLUSMALLINT   DriverCompletion)
{
    LOG(INFO) << "Entering Connect";
    SQLRETURN ret = SQL_ERROR;
    bool has_conn_attr_errors = false;
    DBC* dbc = static_cast<DBC*>(ConnectionHandle);
    const ENV* env = dbc->env;

    // TODO - Should a new connect use a new underlying DBC?
    // Create Wrapped DBC if not already allocated
    RdsLibResult res;
    if (!dbc->wrapped_dbc) {
        if (!env->wrapped_env) {
            LOG(ERROR) << "Unable to allocate underlying DBC, underlying ENV nulled";
            ClearError(dbc);
            dbc->err = std::make_unique<ErrInfo>("Unable to allocate underlying DBC, underlying ENV nulled", ERR_UNDERLYING_HANDLE_NULL);
            return SQL_ERROR;
        }
        res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLAllocHandle>(env->driver_lib_loader, RdsFuncNames::AllocHandle,
            SQL_HANDLE_DBC, env->wrapped_env, &dbc->wrapped_dbc
        );
        if (!SQL_SUCCEEDED(res.fn_result) || !dbc->wrapped_dbc) {
            LOG(ERROR) << "Unable to allocate underlying DBC";
            ClearError(dbc);
            dbc->err = std::make_unique<ErrInfo>("Unable to allocate underlying DBC", ERR_SQLALLOCHANDLE_ON_SQL_HANDLE_DBC_FAILED);
            return SQL_ERROR;
        }
    }

    // Apply pre-connect attributes to the wrapped DBC before SQLDriverConnect.
    // Attributes like SQL_ATTR_LOGIN_TIMEOUT must be set before connecting to take effect.
    for (auto const& [key, val] : dbc->attr_map) {
        if (key == SQL_ATTR_LOGIN_TIMEOUT || key == SQL_ATTR_CONNECTION_TIMEOUT) {
            RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetConnectAttr>(env->driver_lib_loader, RdsFuncNames::SetConnectAttr,
                dbc->wrapped_dbc, key, val.first, val.second
            );
        }
    }

    // DSN should be read from the original input
    // and a new connection string should be built without DSN & Driver
    const std::string conn_in = ConnectionStringHelper::BuildMinimumConnectionString(dbc->conn_attr);
    DLOG(INFO) << "Built minimum connection string for underlying driver: " << ConnectionStringHelper::MaskSensitiveInformation(conn_in);
    SQLTCHAR *conn_in_sqltchar;
#if UNICODE
    const std::vector<uint16_t> conn_in_vec = ConvertUTF8ToUTF16(conn_in);
    const uint16_t* conn_in_ushort = conn_in_vec.data();

    conn_in_sqltchar = const_cast<SQLTCHAR *>(reinterpret_cast<const SQLTCHAR *>(conn_in_ushort));
#else
    conn_in_sqltchar = const_cast<SQLTCHAR *>(reinterpret_cast<const SQLTCHAR *>(conn_in.c_str()));
#endif
    res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLDriverConnect>(env->driver_lib_loader, RdsFuncNames::DriverConnect,
        dbc->wrapped_dbc, WindowHandle, conn_in_sqltchar, SQL_NTS, nullptr, 0, nullptr, DriverCompletion
    );

    if (res.fn_load_success) {
        ret = res.fn_result;
        if (!SQL_SUCCEEDED(ret)) {
#if UNICODE
            if (dbc->wrapped_dbc) {
                SQLINTEGER native_error;
                SQLTCHAR state[MAX_SQL_STATE_LEN * 2] = {0};
                SQLTCHAR text[MAX_MSG_LEN * 2] = {0};
                SQLSMALLINT len;

                RdsLibLoader::CallFunctionChecked<RDS_FP_SQLGetDiagRec>(env->driver_lib_loader, RdsFuncNames::GetDiagRec,
                    SQL_HANDLE_DBC, dbc->wrapped_dbc, 1, state, &native_error, text, MAX_MSG_LEN, &len
                );

                const bool was_4_byte = this->odbc_helper_->GetUse4BytesBaseDriver();
                for (int i = MAX_SQL_STATE_LEN; i < MAX_SQL_STATE_LEN * 2; i++) {
                    if (state[i] != '\0') {
                        this->odbc_helper_->SetUse4BytesBaseDriver(true);
                    }
                }
                if (!was_4_byte && this->odbc_helper_->GetUse4BytesBaseDriver()) {
                    // Shared by every helper on this driver, including the topology monitor's.
                    LOG(INFO) << "Detected a 4-byte base driver, retrying the connection with 4-byte strings";
                }

                if (this->odbc_helper_->GetUse4BytesBaseDriver()) {
                    // Try connecting again with 4-byte characters
                    const std::wstring wide_conn = ConvertUTF8ToWString(conn_in);
                    conn_in_sqltchar = const_cast<SQLTCHAR *>(reinterpret_cast<const SQLTCHAR *>(wide_conn.c_str()));
                    res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLDriverConnect>(env->driver_lib_loader, RdsFuncNames::DriverConnect,
                        dbc->wrapped_dbc, WindowHandle, conn_in_sqltchar, SQL_NTS, nullptr, 0, nullptr, DriverCompletion
                    );
                    ret = res.fn_result;
                }
            }
            if (!SQL_SUCCEEDED(ret)) {
                return ret;
            }
#else
            return ret;
#endif
        }
    }

    // Apply Tracked Connection Attributes
    for (auto const& [key, val] : dbc->attr_map) {
        if (key == SQL_ATTR_LOGIN_TIMEOUT || key == SQL_ATTR_CONNECTION_TIMEOUT) {
            continue;
        }
#if UNICODE
        // A string value is the app's, as SQLSetConnectAttr got it: the base driver gets its own characters.
        if (this->odbc_helper_->NeedsConversion() && val.first && OdbcHelper::IsStringConnectAttr(key)
            && (val.second == SQL_NTS || val.second > 0)) {
            // The length counts bytes; ConvertInput takes the app's characters.
            const SQLINTEGER value_chars = val.second > 0
                ? val.second / static_cast<SQLINTEGER>(this->odbc_helper_->GetTargetByteCount(false, 1))
                : val.second;
            const auto value_converted = this->odbc_helper_->ConvertInput(static_cast<SQLTCHAR*>(val.first), value_chars);
            res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetConnectAttr>(env->driver_lib_loader, RdsFuncNames::SetConnectAttr,
                dbc->wrapped_dbc, key, value_converted.tchar_ptr, value_converted.BaseLength(val.second)
            );
        } else
#endif
        {
            res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetConnectAttr>(env->driver_lib_loader, RdsFuncNames::SetConnectAttr,
                dbc->wrapped_dbc, key, val.first, val.second
            );
        }
        if (!SQL_SUCCEEDED(res.fn_result)) {
            LOG(WARNING) << "Error setting connection attribute: " << key;
            has_conn_attr_errors  = true;
        }
    }
    dbc->transaction_status = dbc->auto_commit ? TRANSACTION_CLOSED : TRANSACTION_OPEN;

    // TODO - Error Handling for ConnAttr, IsConnected
    // Successful Connection, but bad environment and/or connection attribute setting
    if (SQL_SUCCEEDED(ret)) {
        dbc->conn_status = CONN_CONNECTED;
        if (has_conn_attr_errors) {
            ret = SQL_SUCCESS_WITH_INFO;
        }

        if (!dbc->conn_attr.contains(KEY_MONITORING_CONN_UUID)) {
            dbc->plugin_service->UpdateDialect(dbc);
        }
    }
    return ret;
}

SQLRETURN DefaultPlugin::Execute(
    SQLHSTMT       StatementHandle,
    SQLTCHAR *     StatementText,
    SQLINTEGER     TextLength)
{
    LOG(INFO) << "Entering Execute";
    RdsLibResult res;
    STMT* stmt = static_cast<STMT*>(StatementHandle);
    DBC* dbc = stmt->dbc;
    const ENV* env = dbc->env;
    const std::string query = StatementText ? AS_UTF8_CSTR(StatementText) : "";

    // Allocate wrapped handle if NULL
    if (!stmt->wrapped_stmt) {
        if (dbc->wrapped_dbc) {
            // Stored through dbc->base_handles, as SQLCancel reads it without the statement's lock
            SQLHSTMT wrapped_stmt = SQL_NULL_HSTMT;
            res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLAllocHandle>(env->driver_lib_loader, RdsFuncNames::AllocHandle,
                SQL_HANDLE_STMT, dbc->wrapped_dbc, &wrapped_stmt
            );
            OdbcHelper::SetWrappedStmt(stmt, wrapped_stmt);
            if (!SQL_SUCCEEDED(res.fn_result) || !stmt->wrapped_stmt) {
                LOG(ERROR) << "Unable to allocate underlying STMT";
                ClearError(stmt);
                stmt->err = std::make_unique<ErrInfo>("Unable to allocate underlying STMT", ERR_UNDERLYING_HANDLE_NULL);
                return SQL_ERROR;
            }
        } else {
            LOG(ERROR) << "Unable to use STMT, underlying DBC nulled";
            stmt->err = std::make_unique<ErrInfo>("Unable to use STMT, underlying DBC nulled", ERR_UNDERLYING_HANDLE_NULL);
            return SQL_ERROR;
        }
        // Set statement settings
        for (auto const& [key, val] : stmt->attr_map) {
            res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetStmtAttr>(env->driver_lib_loader, RdsFuncNames::SetStmtAttr,
                stmt->wrapped_stmt, key, val.first, val.second
            );
        }
        // and the explicit ARD and APD, through base descriptors on this base connection
        for (const auto& [attribute, desc] : {
                 std::pair{SQL_ATTR_APP_ROW_DESC, stmt->explicit_row_desc},
                 std::pair{SQL_ATTR_APP_PARAM_DESC, stmt->explicit_param_desc},
             }) {
            if (desc) {
                res = OdbcHelper::SetWrappedAppDesc(env->driver_lib_loader, stmt, attribute, desc);
                if (!SQL_SUCCEEDED(res.fn_result)) {
                    // Not run on the implicit one: drop the base statement, so the next call tries again
                    LOG(ERROR) << "Unable to set the statement's explicit descriptor " << attribute;
                    OdbcHelper::FreeWrappedStmt(env->driver_lib_loader, stmt);
                    ClearError(stmt);
                    stmt->err = std::make_unique<ErrInfo>("Unable to set the statement's explicit descriptor", ERR_UNDERLYING_HANDLE_NULL);
                    return SQL_ERROR;
                }
            }
        }
        // Cursor Name
        const std::string cursor_name = stmt->cursor_name;
#if UNICODE
        // The converted name must outlive the call below
        std::wstring cursor_name_wide;
        std::vector<uint16_t> cursor_name_vector;
        SQLTCHAR* cursor_name_sqltchar = nullptr;
        if (this->odbc_helper_->GetUse4BytesBaseDriver()) {
            // A 4-byte base driver reads 4-byte characters up to a 4-byte terminator
            cursor_name_wide = ConvertUTF8ToWString(cursor_name);
            cursor_name_sqltchar = const_cast<SQLTCHAR *>(reinterpret_cast<const SQLTCHAR *>(cursor_name_wide.c_str()));
        } else {
            cursor_name_vector = ConvertUTF8ToUTF16(cursor_name);
            cursor_name_sqltchar = const_cast<SQLTCHAR *>(reinterpret_cast<const SQLTCHAR *>(cursor_name_vector.data()));
        }
        res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetCursorName>(env->driver_lib_loader, RdsFuncNames::SetCursorName,
            stmt->wrapped_stmt, cursor_name_sqltchar, SQL_NTS
        );
#else
        res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetCursorName>(env->driver_lib_loader, RdsFuncNames::SetCursorName,
            stmt->wrapped_stmt, AS_SQLTCHAR(cursor_name), cursor_name.length()
        );
#endif
    }

    // Canceled before reaching the base driver: don't run it. From here a cancel goes to the base driver.
    if (!stmt->cancel.EnterBaseDriver()) {
        return RDS_StatementCanceled(stmt);
    }

    if (query.empty()) {
        res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLExecute>(env->driver_lib_loader, RdsFuncNames::Execute,
            stmt->wrapped_stmt
        );
    } else {
        const SQLHSTMT wrapped_stmt = stmt->wrapped_stmt;
        res = this->odbc_helper_->ExecDirect(&wrapped_stmt, query);
    }
    stmt->cancel.LeaveBaseDriver();
    NoteStatementResult(dbc, res.fn_result);

    // Supports checking for transaction changes only if it was a direct execute
    if (SQL_SUCCEEDED(res.fn_result) && !query.empty()) {
        if (SqlQueryAnalyzer::DoesOpenTransaction(query)) {
            dbc->transaction_status = TRANSACTION_OPEN;
        } else if (SqlQueryAnalyzer::DoesCloseTransaction(dbc, query)
            || SqlQueryAnalyzer::DoesSwitchAutoCommitFalseTrue(dbc, query)
        ) {
            dbc->transaction_status = TRANSACTION_CLOSED;
            dbc->statement_failed_in_transaction = false;
        }

        // A value it can't read, such as DEFAULT or a variable, leaves autocommit and its tracking as they were
        if (const std::optional<bool> auto_commit = SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement(query)) {
            dbc->auto_commit = *auto_commit;
            RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetConnectAttr>(env->driver_lib_loader, RdsFuncNames::SetConnectAttr,
                dbc->wrapped_dbc, SQL_ATTR_AUTOCOMMIT, reinterpret_cast<SQLPOINTER>(dbc->auto_commit), 0
            );
            dbc->attr_map.insert_or_assign(SQL_ATTR_AUTOCOMMIT, std::make_pair(reinterpret_cast<SQLPOINTER>(dbc->auto_commit), 0));
        }
    }
    return res.fn_result;
}
