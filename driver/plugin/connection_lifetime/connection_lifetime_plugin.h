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

#ifndef CONNECTION_LIFETIME_PLUGIN_H_
#define CONNECTION_LIFETIME_PLUGIN_H_

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "../../driver.h"
#include "../../util/connection_lifetime_tracker.h"
#include "../../util/odbc_helper.h"
#include "../base_plugin.h"

enum class ConnectionLifetimeAction : std::uint8_t { RECONNECT, CLOSE };

// Limits how long the driver keeps using one physical (base driver) connection. Before a statement runs on a
// connection that is CONNECTION_LIFETIME_MS old, the plugin either replaces the connection with a new one to the
// host the application configured (RECONNECT) or closes it (CLOSE). Either way the statement is not run and fails, so
// the application can restore its session state and run it again. Nothing happens while a transaction is open: the
// first statement after it ends acts instead.
//
// Only SQLExecute and SQLExecDirect go through the plugin chain, so only they are checked. Other calls keep using the
// expired connection until one of them runs.
class ConnectionLifetimePlugin : public BasePlugin {
public:
    ConnectionLifetimePlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin);
    // A test passes its own tracker, with clocks it controls.
    ConnectionLifetimePlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin,
                             std::shared_ptr<ConnectionLifetimeTracker> tracker);

    SQLRETURN Connect(
        SQLHDBC        ConnectionHandle,
        SQLHWND        WindowHandle,
        SQLTCHAR *     OutConnectionString,
        SQLSMALLINT    BufferLength,
        SQLSMALLINT *  StringLengthPtr,
        SQLUSMALLINT   DriverCompletion) override;

    SQLRETURN Execute(
        SQLHSTMT       StatementHandle,
        SQLTCHAR *     StatementText = nullptr,
        SQLINTEGER     TextLength = -1) override;

    void ReleaseResources() override;

    std::optional<SQLRETURN> TryEndTran(
        SQLHDBC        ConnectionHandle,
        SQLSMALLINT    CompletionType) override;

    // CONNECTION_LIFETIME_MS from upper-cased connection attributes. Throws when it is missing or not an integer from
    // 1 to 2147483647.
    static std::chrono::milliseconds ParseLifetime(const std::map<std::string, std::string>& conn_attr);
    // CONNECTION_LIFETIME_ACTION, in any case, RECONNECT when it isn't set. Throws on any other value.
    static ConnectionLifetimeAction ParseAction(const std::map<std::string, std::string>& conn_attr);

    [[nodiscard]] ConnectionLifetimeAction GetAction() const;
    [[nodiscard]] std::chrono::milliseconds GetLifetime() const;
    // True after CLOSE, until the application disconnects the handle.
    [[nodiscard]] bool IsClosed() const;

private:
    // A transaction is open, or, in manual-commit mode, a statement ran since the last one ended.
    [[nodiscard]] bool InTransaction(const DBC* dbc) const;
    SQLRETURN CloseConnection(DBC* dbc, STMT* stmt);
    SQLRETURN Reconnect(DBC* dbc, STMT* stmt);
    // Lets the plugins that keep connections of their own (read/write splitting) drop the ones that share the
    // expired connection, as they do when the application disconnects.
    void ReleaseInternalConnections(DBC* dbc);
    // Disconnects (when asked) and frees a base driver connection handle that is no longer installed in a DBC.
    static void FreeBaseConnection(const ENV* env, SQLHDBC connection, bool disconnect);
    static void SetErrorOnHandles(DBC* dbc, const ErrInfo& err);
    [[nodiscard]] std::string LifetimeSetting() const;

    DBC* dbc_;
    std::shared_ptr<OdbcHelper> odbc_helper_;
    std::shared_ptr<ConnectionLifetimeTracker> tracker_;
    ConnectionLifetimeAction action_ = ConnectionLifetimeAction::RECONNECT;
    // The host the application configured, which RECONNECT connects to instead of the one in use
    std::string configured_server_;
    std::optional<std::string> configured_port_;

    bool closed_ = false;
    // Manual-commit mode only: a statement ran since the last SQLEndTran, COMMIT or ROLLBACK, so a transaction may be
    // open while transaction_status says it is closed.
    bool statement_since_transaction_end_ = false;
    bool releasing_internal_connections_ = false;
    const void* deferral_logged_for_ = nullptr;
};

#endif // CONNECTION_LIFETIME_PLUGIN_H_
