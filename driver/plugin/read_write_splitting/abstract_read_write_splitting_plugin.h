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

#ifndef ABSTRACT_READ_WRITE_SPLITTING_PLUGIN_H
#define ABSTRACT_READ_WRITE_SPLITTING_PLUGIN_H

#include "../../host_info.h"
#include "../../util/odbc_helper.h"
#include "../../util/sliding_cache_map.h"
#include "../base_plugin.h"

#include <optional>
#include <string>
#include <utility>

class AbstractReadWriteSplittingPlugin : public BasePlugin {
public:
    explicit AbstractReadWriteSplittingPlugin(DBC* dbc);
    AbstractReadWriteSplittingPlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin);
    ~AbstractReadWriteSplittingPlugin() override;

    SQLRETURN Execute(
        SQLHSTMT       StatementHandle,
        SQLTCHAR *     StatementText = nullptr,
        SQLINTEGER     TextLength = -1) override;

    SQLRETURN SetConnectAttr(
        SQLHDBC        ConnectionHandle,
        SQLINTEGER     Attribute,
        SQLPOINTER     ValuePtr,
        SQLINTEGER     StringLength) override;

    void ReleaseResources() override;

    void UpdateInternalConnectionInfo();

    void SetWriterConnection(DBC *conn, const HostInfo &host);

    void SetReaderConnection(DBC *conn, const HostInfo &host);

    SQLRETURN SwitchConnectionIfRequired(bool read_only, const HostInfo &current_host);

    // Fails, leaving the current connection in place, if the handle's attributes can't be applied to the new one.
    SQLRETURN SwitchCurrentConnectionTo(DBC *new_conn, const HostInfo &new_host);

    SQLRETURN SwitchToWriterConnection(const HostInfo &current_host);

    SQLRETURN SwitchToReaderConnection(const HostInfo &current_host);

    std::pair<std::chrono::steady_clock::time_point, std::chrono::milliseconds> GetKeepAliveTimeout(
    );

    void CloseIdleConnections();

    void CloseReaderConnectionIfIdle();

    void CloseWriterConnectionIfIdle();

    void DisconnectAndFreeDBC(DBC *dbc, bool keep_dbc = false);

    void CloseReaderIfExpired();

    DBC *GetCurrentReaderConn();

    void SetStmtError(const std::string &msg, SQL_STATE_CODE state);

    // Re-applies the attributes the application set on its handle to a connection a switch moves to.
    SQLRETURN ApplyHandleAttributes(SQLHDBC wrapped);

    virtual bool ShouldUpdateWriterConnection(const HostInfo &current_host) = 0;

    virtual bool ShouldUpdateReaderConnection(const HostInfo &current_host) = 0;

    virtual void CloseReaderIfNecessary() = 0;

    virtual SQLRETURN RefreshAndStoreTopology() = 0;

    virtual SQLRETURN InitializeWriterConnection() = 0;

    virtual SQLRETURN InitializeReaderConnection() = 0;

protected:
    // State shared with the read/write splitting plugins, which read / reassign while routing statements
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
    std::shared_ptr<OdbcHelper> odbc_helper_;
    BasePlugin* plugin_head_ = nullptr;
    DBC* writer_connection_ = nullptr;
    std::weak_ptr<PluginService> plugin_service_;
    HostInfo writer_host_info_;
    HostInfo reader_host_info_;
    std::map<std::string, std::string> connection_attributes_;
    SQLHENV henv_;
    SQLHDBC current_connection_ = nullptr;
    DBC* dbc_ = nullptr;
    // NOLINTEND(misc-non-private-member-variables-in-classes)

private:
    CacheEntry<DBC*> reader_cache_item_ = CacheEntry<DBC*>();
    const std::chrono::milliseconds default_keep_alive_timeout_ = std::chrono::milliseconds(0);
    std::recursive_mutex lock_;
    // The last error SetStmtError recorded, so an attribute change can report the cause on the connection
    std::optional<std::pair<std::string, SQL_STATE_CODE>> last_switch_error_;
    // False while an attribute change switches connections: its failure goes on the connection, and the
    // application's open statements are left as they are.
    bool annotate_statements_ = true;
};

#endif // ABSTRACT_READ_WRITE_SPLITTING_PLUGIN_H
