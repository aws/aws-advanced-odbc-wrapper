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

#include "connection_lifetime_plugin.h"

#include <chrono>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "../../util/connection_string_keys.h"
#include "../../util/logger_wrapper.h"
#include "../../util/map_utils.h"
#include "../../util/number_utils.h"
#include "../../util/plugin_service.h"
#include "../../util/rds_lib_loader.h"
#include "../../util/rds_strings.h"
#include "../../util/sql_query_analyzer.h"

namespace {
    void SetServerAndPort(std::map<std::string, std::string>& conn_attr, const std::string& server,
                          const std::optional<std::string>& port)
    {
        conn_attr.insert_or_assign(KEY_SERVER, server);
        if (port) {
            conn_attr.insert_or_assign(KEY_PORT, *port);
        } else {
            conn_attr.erase(KEY_PORT);
        }
    }

    std::optional<std::string> GetOptionalValue(const std::map<std::string, std::string>& conn_attr,
                                                const std::string& key)
    {
        const auto it = conn_attr.find(key);
        return it == conn_attr.end() ? std::nullopt : std::optional<std::string>(it->second);
    }
}  // namespace

ConnectionLifetimePlugin::ConnectionLifetimePlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin)
    : ConnectionLifetimePlugin(dbc, std::move(next_plugin), nullptr) {}

ConnectionLifetimePlugin::ConnectionLifetimePlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin,
                                                   std::shared_ptr<ConnectionLifetimeTracker> tracker)
    : BasePlugin(dbc, std::move(next_plugin)), dbc_(dbc)
{
    this->plugin_name_ = "CONNECTION_LIFETIME";
    const std::chrono::milliseconds lifetime = ParseLifetime(dbc->conn_attr);
    this->action_ = ParseAction(dbc->conn_attr);
    this->tracker_ = tracker ? std::move(tracker) : std::make_shared<ConnectionLifetimeTracker>(lifetime);

    // The connection attributes of the handle's first connect, before a plugin replaced SERVER with an instance
    const std::map<std::string, std::string> configured = dbc->plugin_service
        ? dbc->plugin_service->GetOriginalConnAttr()
        : dbc->conn_attr;
    this->configured_server_ = MapUtils::GetStringValue(configured, KEY_SERVER, "");
    this->configured_port_ = GetOptionalValue(configured, KEY_PORT);
    if (dbc->plugin_service) {
        this->odbc_helper_ = dbc->plugin_service->GetOdbcHelper();
    }
}

std::chrono::milliseconds ConnectionLifetimePlugin::ParseLifetime(const std::map<std::string, std::string>& conn_attr)
{
    const auto it = conn_attr.find(KEY_CONNECTION_LIFETIME_MS);
    if (it == conn_attr.end() || it->second.empty()) {
        throw std::runtime_error(std::string(KEY_CONNECTION_LIFETIME_MS) + " is required when "
            + KEY_ENABLE_CONNECTION_LIFETIME + "=1. Set it to the most milliseconds a connection is used for.");
    }
    const std::optional<int> lifetime_ms = NumberUtils::ParseInt(it->second);
    if (!lifetime_ms.has_value() || lifetime_ms.value() <= 0) {
        throw std::runtime_error(std::string(KEY_CONNECTION_LIFETIME_MS) + "=" + it->second
            + " is not valid. Use an integer from 1 to 2147483647.");
    }
    return std::chrono::milliseconds(lifetime_ms.value());
}

ConnectionLifetimeAction ConnectionLifetimePlugin::ParseAction(const std::map<std::string, std::string>& conn_attr)
{
    const auto it = conn_attr.find(KEY_CONNECTION_LIFETIME_ACTION);
    if (it == conn_attr.end() || it->second.empty()) {
        return ConnectionLifetimeAction::RECONNECT;
    }
    const std::string action = RDS_STR_UPPER(it->second);
    if (action == VALUE_CONNECTION_LIFETIME_ACTION_RECONNECT) {
        return ConnectionLifetimeAction::RECONNECT;
    }
    if (action == VALUE_CONNECTION_LIFETIME_ACTION_CLOSE) {
        return ConnectionLifetimeAction::CLOSE;
    }
    throw std::runtime_error(std::string(KEY_CONNECTION_LIFETIME_ACTION) + "=" + it->second + " is not valid. Use "
        + VALUE_CONNECTION_LIFETIME_ACTION_RECONNECT + " or " + VALUE_CONNECTION_LIFETIME_ACTION_CLOSE + ".");
}

ConnectionLifetimeAction ConnectionLifetimePlugin::GetAction() const
{
    return action_;
}

std::chrono::milliseconds ConnectionLifetimePlugin::GetLifetime() const
{
    return tracker_->GetMaxLifetime();
}

bool ConnectionLifetimePlugin::IsClosed() const
{
    return closed_;
}

SQLRETURN ConnectionLifetimePlugin::Connect(
    SQLHDBC        ConnectionHandle,
    SQLHWND        WindowHandle,
    SQLTCHAR *     OutConnectionString,
    SQLSMALLINT    BufferLength,
    SQLSMALLINT *  StringLengthPtr,
    SQLUSMALLINT   DriverCompletion)
{
    const DBC* dbc = static_cast<DBC*>(ConnectionHandle);
    const bool application_handle = dbc == dbc_;
    // The driver's own connections (topology and other monitors) are never retired. The application's handle always
    // is: a connect routing can mark it as a monitoring connection only to skip other plugins.
    if (!application_handle && dbc->conn_attr.contains(KEY_MONITORING_CONN_UUID)) {
        return ConnectNext(ConnectionHandle, WindowHandle, OutConnectionString, BufferLength, StringLengthPtr,
                           DriverCompletion);
    }

    // Taken before connecting: the server counts the connection's age from when it accepted it.
    const ConnectionLifetimeTracker::Instant opened_at = tracker_->Now();
    const SQLRETURN ret = ConnectNext(ConnectionHandle, WindowHandle, OutConnectionString, BufferLength,
                                      StringLengthPtr, DriverCompletion);
    if (SQL_SUCCEEDED(ret) && dbc->wrapped_dbc) {
        tracker_->Start(dbc->wrapped_dbc, opened_at);
        if (application_handle) {
            closed_ = false;
            statement_since_transaction_end_ = false;
        }
    }
    return ret;
}

SQLRETURN ConnectionLifetimePlugin::Execute(
    SQLHSTMT       StatementHandle,
    SQLTCHAR *     StatementText,
    SQLINTEGER     TextLength)
{
    STMT* stmt = static_cast<STMT*>(StatementHandle);
    DBC* dbc = stmt->dbc;

    if (closed_) {
        ClearError(stmt);
        stmt->err = std::make_unique<ErrInfo>("The connection was closed because it reached its maximum lifetime ("
            + LifetimeSetting() + "). Disconnect, then connect again to open a new connection.", ERR_CONNECTION_NOT_OPEN);
        return SQL_ERROR;
    }

    if (dbc->wrapped_dbc && tracker_->IsExpired(dbc->wrapped_dbc)) {
        if (!InTransaction(dbc)) {
            return action_ == ConnectionLifetimeAction::CLOSE ? CloseConnection(dbc, stmt) : Reconnect(dbc, stmt);
        }
        if (deferral_logged_for_ != dbc->wrapped_dbc) {
            deferral_logged_for_ = dbc->wrapped_dbc;
            LOG(INFO) << "The connection reached its maximum lifetime (" << LifetimeSetting()
                      << ") in a transaction. It is kept until the transaction ends.";
        }
    }

    if (dbc->auto_commit) {
        statement_since_transaction_end_ = false;
        return ExecuteNext(StatementHandle, StatementText, TextLength);
    }

    // Manual-commit mode: every statement but a successful COMMIT or ROLLBACK leaves a transaction open. Read before
    // the statement runs, while autocommit is as the statement found it.
    const std::string query = StatementText ? AS_UTF8_CSTR(StatementText) : "";
    const bool closes_transaction = !query.empty() && SqlQueryAnalyzer::DoesCloseTransaction(dbc, query);
    const SQLRETURN ret = ExecuteNext(StatementHandle, StatementText, TextLength);
    statement_since_transaction_end_ = !dbc->auto_commit && (!SQL_SUCCEEDED(ret) || !closes_transaction);
    return ret;
}

void ConnectionLifetimePlugin::ReleaseResources()
{
    // Called from SQLDisconnect and SQLFreeHandle: the application's connections are gone. Not when this plugin asked
    // the chain to release internal connections, its own state stays then.
    if (!releasing_internal_connections_) {
        tracker_->Clear();
        closed_ = false;
        statement_since_transaction_end_ = false;
        deferral_logged_for_ = nullptr;
    }
    BasePlugin::ReleaseResources();
}

std::optional<SQLRETURN> ConnectionLifetimePlugin::TryEndTran(SQLHDBC ConnectionHandle, SQLSMALLINT CompletionType)
{
    // Either outcome ends the transaction, as RDS_SQLEndTran treats it
    if (static_cast<DBC*>(ConnectionHandle) == dbc_) {
        statement_since_transaction_end_ = false;
    }
    return BasePlugin::TryEndTran(ConnectionHandle, CompletionType);
}

bool ConnectionLifetimePlugin::InTransaction(const DBC* dbc) const
{
    return dbc->transaction_status == TRANSACTION_OPEN || (!dbc->auto_commit && statement_since_transaction_end_);
}

SQLRETURN ConnectionLifetimePlugin::CloseConnection(DBC* dbc, STMT* stmt)
{
    const SQLHDBC expired = dbc->wrapped_dbc;
    LOG(INFO) << "Closing the connection after " << tracker_->GetAge(expired).count() << " ms ("
              << LifetimeSetting() << ").";

    ReleaseInternalConnections(dbc);
    // Frees the statements' and descriptors' base driver handles and disconnects, as a failover does
    if (odbc_helper_) {
        odbc_helper_->Disconnect(dbc);
    }
    FreeBaseConnection(dbc->env, expired, dbc->wrapped_dbc != SQL_NULL_HDBC);
    tracker_->Forget(expired);
    dbc->wrapped_dbc = SQL_NULL_HDBC;
    // Still connected to the application and its driver manager; SQLDisconnect recognizes this state and succeeds.
    dbc->conn_status = CONN_DOWN;
    dbc->transaction_status = TRANSACTION_CLOSED;
    closed_ = true;

    const ErrInfo err("The connection was closed because it reached its maximum lifetime (" + LifetimeSetting()
        + "). The statement was not run. Disconnect, then connect again to open a new connection.", ERR_CONNECTION_NOT_OPEN);
    SetErrorOnHandles(dbc, err);
    ClearError(stmt);
    stmt->err = std::make_unique<ErrInfo>(err);
    return SQL_ERROR;
}

SQLRETURN ConnectionLifetimePlugin::Reconnect(DBC* dbc, STMT* stmt)
{
    const SQLHDBC expired = dbc->wrapped_dbc;
    LOG(INFO) << "Replacing the connection after " << tracker_->GetAge(expired).count() << " ms ("
              << LifetimeSetting() << ") with a new connection to " << configured_server_ << ".";

    const std::string previous_server = MapUtils::GetStringValue(dbc->conn_attr, KEY_SERVER, "");
    const std::optional<std::string> previous_port = GetOptionalValue(dbc->conn_attr, KEY_PORT);
    const TRANSACTION_STATUS previous_transaction_status = dbc->transaction_status;
    const CONN_STATUS previous_conn_status = dbc->conn_status;

    // The new connection is opened before the expired one is closed, so a failure leaves the application with a
    // working connection. A null handle makes the default plugin allocate a new one, and the whole chain runs, as
    // for a failover: authentication signs a new token or reads the secret again, and connect routing applies.
    SetServerAndPort(dbc->conn_attr, configured_server_, configured_port_);
    dbc->wrapped_dbc = SQL_NULL_HDBC;
    ClearError(dbc);
    SQLRETURN ret = SQL_ERROR;
    std::string exception_message;
    try {
        ret = dbc->plugin_head ? dbc->plugin_head->Connect(dbc, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT)
                               : SQL_ERROR;
    } catch (const std::exception& ex) {
        exception_message = ex.what();
        ret = SQL_ERROR;
    }

    if (!SQL_SUCCEEDED(ret) || dbc->wrapped_dbc == SQL_NULL_HDBC) {
        std::string cause = exception_message;
        if (cause.empty() && odbc_helper_) {
            std::string message;
            const std::string state = odbc_helper_->GetSqlStateAndLogMessage(dbc, message);
            cause = state.empty() ? message : "[" + state + "] " + message;
        }
        if (cause.empty()) {
            cause = "no error was reported";
        }

        FreeBaseConnection(dbc->env, dbc->wrapped_dbc, true);
        dbc->wrapped_dbc = expired;
        SetServerAndPort(dbc->conn_attr, previous_server, previous_port);
        dbc->transaction_status = previous_transaction_status;
        dbc->conn_status = previous_conn_status;
        ClearError(dbc);

        LOG(ERROR) << "Unable to replace the connection that reached its maximum lifetime: " << cause;
        ClearError(stmt);
        stmt->err = std::make_unique<ErrInfo>("The connection reached its maximum lifetime (" + LifetimeSetting()
            + "), and a new connection could not be opened: " + cause + ". The statement was not run. The connection "
            "in use is kept, and the next statement tries again.", ERR_CLIENT_UNABLE_TO_ESTABLISH_CONNECTION);
        return SQL_ERROR;
    }

    // Close the expired connection the way a failover does: its statement and descriptor handles go, and the
    // application's statements allocate new ones on the next execute.
    const SQLHDBC replacement = dbc->wrapped_dbc;
    dbc->wrapped_dbc = expired;
    ReleaseInternalConnections(dbc);
    if (odbc_helper_) {
        odbc_helper_->Disconnect(dbc);
    }
    FreeBaseConnection(dbc->env, expired, dbc->wrapped_dbc != SQL_NULL_HDBC);
    tracker_->Forget(expired);
    dbc->wrapped_dbc = replacement;
    dbc->conn_status = CONN_CONNECTED;
    ClearError(dbc);

    if (const std::shared_ptr<PluginService> service = dbc->plugin_service) {
        if (const std::shared_ptr<HostListProvider> host_list_provider = service->GetHostListProvider()) {
            service->SetCurrentHostInfo(host_list_provider->GetConnectionInfo(dbc));
        }
    }

    const ErrInfo err("The active connection has changed because it reached its maximum lifetime (" + LifetimeSetting()
        + "). The statement was not run. Please re-configure session state if required and run it again.",
        ERR_FAILOVER_SUCCESS);
    SetErrorOnHandles(dbc, err);
    return SQL_ERROR;
}

void ConnectionLifetimePlugin::ReleaseInternalConnections(DBC* dbc)
{
    if (!dbc->plugin_head) {
        return;
    }
    releasing_internal_connections_ = true;
    try {
        dbc->plugin_head->ReleaseResources();
    } catch (const std::exception& ex) {
        LOG(ERROR) << "Exception while releasing internal connections: " << ex.what();
    }
    releasing_internal_connections_ = false;
}

void ConnectionLifetimePlugin::FreeBaseConnection(const ENV* env, SQLHDBC connection, bool disconnect)
{
    if (connection == SQL_NULL_HDBC || env == nullptr) {
        return;
    }
    if (disconnect) {
        RdsLibLoader::CallFunctionChecked<RDS_FP_SQLDisconnect>(env->driver_lib_loader, RdsFuncNames::Disconnect,
            connection);
    }
    RdsLibLoader::CallFunctionChecked<RDS_FP_SQLFreeHandle>(env->driver_lib_loader, RdsFuncNames::FreeHandle,
        SQL_HANDLE_DBC, connection);
}

void ConnectionLifetimePlugin::SetErrorOnHandles(DBC* dbc, const ErrInfo& err)
{
    const std::lock_guard<std::recursive_mutex> lock_guard_dbc(dbc->lock);
    for (STMT* stmt : dbc->stmt_list) {
        const std::lock_guard<std::recursive_mutex> lock_guard_stmt(stmt->lock);
        stmt->wrapped_stmt = SQL_NULL_HSTMT;
        OdbcHelper::InvalidateImplicitDescriptors(stmt);
        ClearError(stmt);
        stmt->err = std::make_unique<ErrInfo>(err);
    }
    for (DESC* desc : dbc->desc_list) {
        const std::lock_guard<std::recursive_mutex> lock_guard_desc(desc->lock);
        desc->wrapped_desc = SQL_NULL_HDESC;
        ClearError(desc);
        desc->err = std::make_unique<ErrInfo>(err);
    }
}

std::string ConnectionLifetimePlugin::LifetimeSetting() const
{
    return std::string(KEY_CONNECTION_LIFETIME_MS) + "=" + std::to_string(tracker_->GetMaxLifetime().count());
}
