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

#include "abstract_read_write_splitting_plugin.h"

#include <algorithm>
#include <utility>

#include "../../odbcapi_rds_helper.h"
#include "../../util/map_utils.h"
#include "../../util/plugin_service.h"
#include "../../util/sql_query_analyzer.h"

const std::vector<std::string> FAILOVER_ERRORS = {
    "08S01", "08S02", "08007",
};

AbstractReadWriteSplittingPlugin::AbstractReadWriteSplittingPlugin(DBC *dbc) : AbstractReadWriteSplittingPlugin(dbc, nullptr) {}

AbstractReadWriteSplittingPlugin::AbstractReadWriteSplittingPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin) : BasePlugin(dbc, next_plugin) {
    this->plugin_name_ = "ABSTRACT_READ_WRITE_SPLITTING";
    this->plugin_service_ = dbc->plugin_service;
    if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
        this->odbc_helper_ = service->GetOdbcHelper();
        this->connection_attributes_ = service->GetOriginalConnAttr();
    }
    this->next_plugin_ = std::move(next_plugin);
    this->dbc_ = dbc;

    henv_ = dbc_->env;
}

AbstractReadWriteSplittingPlugin::~AbstractReadWriteSplittingPlugin() {
    const std::lock_guard<std::recursive_mutex> lock_guard(lock_);

    if (DBC* reader_conn = this->reader_cache_item_.value; reader_conn && reader_conn != dbc_) {
        reader_conn->wrapped_dbc = nullptr;
        delete reader_conn;
    }
    this->reader_cache_item_ = CacheEntry<DBC*>();

    if (writer_connection_ && writer_connection_ != dbc_) {
        writer_connection_->wrapped_dbc = nullptr;
        delete writer_connection_;
    }
    this->writer_connection_ = nullptr;
}

void AbstractReadWriteSplittingPlugin::ReleaseResources() {
    const std::lock_guard<std::recursive_mutex> lock_guard(lock_);

    DBC* reader_conn = this->reader_cache_item_.value;
    if (reader_conn && reader_conn != dbc_) {
        if (reader_conn->wrapped_dbc && reader_conn->wrapped_dbc != dbc_->wrapped_dbc) {
            DisconnectAndFreeDBC(reader_conn);
        } else {
            reader_conn->wrapped_dbc = nullptr;
            // Leave env->dbc_list before delete, or RDS_FreeEnv double-frees.
            {
                const std::lock_guard<std::recursive_mutex> lock_guard_env(dbc_->env->lock);
                dbc_->env->dbc_list.remove(reader_conn);
            }
            delete reader_conn;
        }
    }
    this->reader_cache_item_ = CacheEntry<DBC*>();
    this->reader_host_info_ = HostInfo{};

    if (writer_connection_ && writer_connection_ != dbc_) {
        if (writer_connection_->wrapped_dbc && writer_connection_->wrapped_dbc != dbc_->wrapped_dbc) {
            DisconnectAndFreeDBC(writer_connection_);
        } else {
            writer_connection_->wrapped_dbc = nullptr;
            {
                const std::lock_guard<std::recursive_mutex> lock_guard_env(dbc_->env->lock);
                dbc_->env->dbc_list.remove(writer_connection_);
            }
            delete writer_connection_;
        }
    }
    this->writer_connection_ = nullptr;
    this->writer_host_info_ = HostInfo{};

    BasePlugin::ReleaseResources();
}

SQLRETURN AbstractReadWriteSplittingPlugin::Execute(SQLHSTMT StatementHandle, SQLTCHAR *StatementText, SQLINTEGER TextLength) {
    LOG(INFO) << "Entering Execute";
    const std::string query = StatementText ? AS_UTF8_CSTR(StatementText) : "";
    std::optional<bool> read_only;
    HostInfo curr_host;
    if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
        read_only = SqlQueryAnalyzer::DoesSetReadOnly(query, service->GetDialect());
        curr_host = service->GetCurrentHostInfo();
    }

    const STMT* stmt = static_cast<STMT*>(StatementHandle);
    const DBC* dbc = stmt->dbc;

    if (!this->plugin_head_) {
        this->plugin_head_ = dbc->plugin_head;
    }
    this->current_connection_ = dbc->wrapped_dbc;

    SQLRETURN ret = SQL_SUCCESS;
    if (read_only.has_value()) {
        {
            const std::lock_guard<std::recursive_mutex> lock_guard(lock_);
            ret = SwitchConnectionIfRequired(read_only.value(), curr_host);
        }
    }

    if (!SQL_SUCCEEDED(ret)) {
        return ret;
    }

    ret = ExecuteNext(StatementHandle, StatementText, TextLength);

    if (SQL_SUCCEEDED(ret)) {
        return ret;
    }

    std::string state = this->odbc_helper_->GetSqlStateAndLogMessage(nullptr);
    const bool failover_err = std::ranges::any_of(FAILOVER_ERRORS, [&state](const std::string &prefix) {
        return state.starts_with(prefix);
    });
    if (failover_err) {
        LOG(INFO) << "Detected a failover exception while executing a command: '" << query << "'";
        {
            const std::lock_guard<std::recursive_mutex> lock_guard(lock_);
            CloseIdleConnections();
            UpdateInternalConnectionInfo();
        }
    } else {
        LOG(INFO) << "Detected an exception while executing a command: '" << query << "'";
    }

    return ret;
}

SQLRETURN AbstractReadWriteSplittingPlugin::SetConnectAttr(
    SQLHDBC        ConnectionHandle,
    SQLINTEGER     Attribute,
    SQLPOINTER     ValuePtr,
    SQLINTEGER     StringLength)
{
    const SQLRETURN ret = SetConnectAttrNext(ConnectionHandle, Attribute, ValuePtr, StringLength);
    if (Attribute != SQL_ATTR_ACCESS_MODE || !SQL_SUCCEEDED(ret)) {
        return ret;
    }

    // Only the access mode values defined by ODBC are meaningful
    const auto mode = static_cast<SQLUINTEGER>(reinterpret_cast<uintptr_t>(ValuePtr));
    if (mode != SQL_MODE_READ_ONLY && mode != SQL_MODE_READ_WRITE) {
        return ret;
    }
    const bool read_only = mode == SQL_MODE_READ_ONLY;

    HostInfo curr_host;
    if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
        curr_host = service->GetCurrentHostInfo();
    }
    if (!this->plugin_head_) {
        this->plugin_head_ = dbc_->plugin_head;
    }
    this->current_connection_ = dbc_->wrapped_dbc;
    if (!this->current_connection_ || dbc_->conn_status != CONN_CONNECTED) {
        // Not connected, the attribute is tracked and applied on the next connect
        return ret;
    }

    const std::lock_guard<std::recursive_mutex> lock_guard(lock_);
    last_switch_error_.reset();
    annotate_statements_ = false;
    const SQLRETURN switch_ret = SwitchConnectionIfRequired(read_only, curr_host);
    annotate_statements_ = true;
    if (!SQL_SUCCEEDED(switch_ret)) {
        ClearError(dbc_);
        if (last_switch_error_) {
            dbc_->err = std::make_unique<ErrInfo>(last_switch_error_->first, last_switch_error_->second);
        } else {
            dbc_->err = std::make_unique<ErrInfo>("Unable to switch connection for SQL_ATTR_ACCESS_MODE",
                read_only ? ERR_RW_READER_SWITCH_FAILED : ERR_RW_WRITER_SWITCH_FAILED);
        }
        return SQL_ERROR;
    }
    return ret;
}

void AbstractReadWriteSplittingPlugin::UpdateInternalConnectionInfo() {
    HostInfo current_host;
    if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
        current_host = service->GetCurrentHostInfo();
    }
    if (current_host == HostInfo{}) {
        return;
    }

    this->current_connection_ = dbc_->wrapped_dbc;

    const bool update_writer = ShouldUpdateWriterConnection(current_host);
    const bool update_reader = ShouldUpdateReaderConnection(current_host);
    if (!update_writer && !update_reader) {
        return;
    }

    DBC* dbc = new DBC();
    dbc->env = dbc_->env;
    dbc->wrapped_dbc = dbc_->wrapped_dbc;
    {
        const std::lock_guard<std::recursive_mutex> lock_guard(dbc_->env->lock);
        dbc_->env->dbc_list.emplace_back(dbc);
    }

    if (update_writer) {
        SetWriterConnection(dbc, current_host);
    } else {
        SetReaderConnection(dbc, current_host);
    }
}

void AbstractReadWriteSplittingPlugin::SetWriterConnection(DBC* conn, const HostInfo &host) {
    if (this->writer_connection_ != nullptr) {
        DBC* old_writer = this->writer_connection_;
        this->writer_connection_ = nullptr;
        bool keep_dbc = false;
        if (old_writer->wrapped_dbc == current_connection_) {
            keep_dbc = true;
        }
        DisconnectAndFreeDBC(old_writer, keep_dbc);
    }
    this->writer_connection_ = conn;
    this->writer_host_info_ = host;
    LOG(INFO) << "Writer connection set to '"<< host.GetHostPortPair() <<"'";
}

void AbstractReadWriteSplittingPlugin::SetReaderConnection(DBC* conn, const HostInfo &host) {
    CloseReaderConnectionIfIdle();
    DBC* reader_conn = GetCurrentReaderConn();
    if (reader_conn != nullptr) {
        reader_cache_item_.value = nullptr;
        bool keep_dbc = false;
        if (reader_conn->wrapped_dbc == current_connection_) {
            keep_dbc = true;
        }
        DisconnectAndFreeDBC(reader_conn, keep_dbc);
    }

    const std::pair<std::chrono::steady_clock::time_point, std::chrono::milliseconds> timeout = GetKeepAliveTimeout();
    this->reader_cache_item_ = CacheEntry{.value=conn, .expiry=timeout.first, .time_to_expire_ms=timeout.second};
    this->reader_host_info_ = host;
    LOG(INFO) << "Reader connection set to '"<< host.GetHostPortPair() <<"'";

}

SQLRETURN AbstractReadWriteSplittingPlugin::SwitchConnectionIfRequired(bool read_only, const HostInfo &current_host) {
    if (current_connection_ != nullptr && odbc_helper_->IsClosed(dbc_)) {
        SetStmtError("Cannot switch connections with a closed connection.", ERR_RW_SWITCH_ON_CLOSED_CONN);
        return SQL_ERROR;
    }

    if (!SQL_SUCCEEDED(RefreshAndStoreTopology())) {
        return SQL_ERROR;
    }

    SQLRETURN ret = SQL_ERROR;
    if (read_only) {
        if (current_host.GetHostRole() == READER) {
            ret = SQL_SUCCESS;
        } else if (dbc_->transaction_status != TRANSACTION_OPEN) {
            ret = SwitchToReaderConnection(current_host);
        }

        if (!SQL_SUCCEEDED(ret)) {
            if (odbc_helper_->IsClosed(dbc_)) {
                SetStmtError("An error occurred while trying to switch to a reader connection.", ERR_RW_READER_SWITCH_FAILED);
                return SQL_ERROR;
            }

            // Failed to switch to a reader. The current connection will be used as a fallback.
            LOG(INFO) << "Failed to switch to reader host. The current connection will be used as a fallback: '" << current_host.GetHost() << "'";
        }
    } else {
        if (current_host.GetHostRole() != WRITER && dbc_->transaction_status == TRANSACTION_OPEN) {
            SetStmtError("Switching to a read-write connection within a transaction. Please complete the transaction before switching connections.", ERR_RW_TX_SWITCH_FAILED);
            return SQL_ERROR;
        }

        if (current_host.GetHostRole() != WRITER) {
            ret = SwitchToWriterConnection(current_host);

            if (!SQL_SUCCEEDED(ret)) {
                SetStmtError("An error occurred while trying to switch to a writer connection.", ERR_RW_WRITER_SWITCH_FAILED);
                return SQL_ERROR;
            }
        }
    }

    return SQL_SUCCESS;
}

SQLRETURN AbstractReadWriteSplittingPlugin::SwitchToWriterConnection(const HostInfo &current_host) {
    if (current_host.GetHostRole() == WRITER && !odbc_helper_->IsClosed(dbc_)) {
        // Already connected to the writer.
        return SQL_SUCCESS;
    }

    SQLRETURN ret = SQL_ERROR;
    if (!this->writer_connection_ || odbc_helper_->IsClosed(this->writer_connection_)) {
        ret = InitializeWriterConnection();
    } else {
        ret = SwitchCurrentConnectionTo(this->writer_connection_, this->writer_host_info_);
    }

    if (SQL_SUCCEEDED(ret)) {
        LOG(INFO) << "Switched from a reader to a writer host. New writer host: '" << this->writer_host_info_.GetHost() << "'";
    } else {
        LOG(INFO) << "Failed switching from a reader to a writer host. Attempted switch to writer host: '" << this->writer_host_info_.GetHost() << "'";
    }
    return ret;
}

SQLRETURN AbstractReadWriteSplittingPlugin::SwitchCurrentConnectionTo(DBC* new_conn, const HostInfo &new_host) {
    const SQLHDBC new_conn_wrapped = new_conn->wrapped_dbc;

    if (new_conn->wrapped_dbc == current_connection_) {
        return SQL_SUCCESS;
    }

    // Hold DBC lock across the whole swap so a concurrent Execute never sees the old handle
    const std::lock_guard<std::recursive_mutex> lock_guard_dbc(dbc_->lock);

    // Before anything is torn down, so a failure leaves the application on the connection it has
    if (!SQL_SUCCEEDED(ApplyHandleAttributes(new_conn_wrapped))) {
        return SQL_ERROR;
    }

    if (current_connection_ != nullptr) {
        // Null out underlying statements, they can be reallocated in the default plugin using the new connection.
        for (STMT* stmt : dbc_->stmt_list) {
            {
                const std::lock_guard<std::recursive_mutex> lock_guard_stmt(stmt->lock);
                if (stmt->wrapped_stmt) {
                    RdsLibLoader::CallFunctionChecked<RDS_FP_SQLFreeHandle>(dbc_->env->driver_lib_loader, RdsFuncNames::FreeHandle,
                        SQL_HANDLE_STMT, stmt->wrapped_stmt);
                    stmt->wrapped_stmt = nullptr;
                }
                OdbcHelper::InvalidateImplicitDescriptors(stmt);
            }
        }
        // And explicit descriptors, which would dangle after the old connection
        // is freed (mirrors FailoverPlugin).
        for (DESC* desc : dbc_->desc_list) {
            const std::lock_guard<std::recursive_mutex> lock_guard_desc(desc->lock);
            if (desc->wrapped_desc) {
                RdsLibLoader::CallFunctionChecked<RDS_FP_SQLFreeHandle>(dbc_->env->driver_lib_loader, RdsFuncNames::FreeHandle,
                    SQL_HANDLE_DESC, desc->wrapped_desc);
                desc->wrapped_desc = nullptr;
            }
        }

        // Free the current underlying connection. If reader_cache_item_ or writer_connection_ had the same underlying
        // connection, delete them.
        DBC* reader_conn = GetCurrentReaderConn();
        DBC* writer_conn = writer_connection_;
        const ENV* env = dbc_->env;
        if (const SQLHDBC old_wrapped = dbc_->wrapped_dbc) {
            const RdsLibResult disconnect_res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLDisconnect>(
                env->driver_lib_loader, RdsFuncNames::Disconnect, old_wrapped);
            if (SQL_SUCCEEDED(disconnect_res.fn_result)) {
                RdsLibLoader::CallFunctionChecked<RDS_FP_SQLFreeHandle>(
                    env->driver_lib_loader, RdsFuncNames::FreeHandle, SQL_HANDLE_DBC, old_wrapped);
            }
            dbc_->wrapped_dbc = nullptr;

            if (writer_conn && writer_conn->wrapped_dbc == old_wrapped) {
                writer_conn->wrapped_dbc = nullptr;
                {
                    const std::lock_guard<std::recursive_mutex> lock_guard_env(dbc_->env->lock);
                    dbc_->env->dbc_list.remove(writer_conn);
                }
                delete this->writer_connection_;
                this->writer_connection_ = nullptr;
            }
            if (reader_conn && reader_conn->wrapped_dbc == old_wrapped) {
                reader_conn->wrapped_dbc = nullptr;
                {
                    const std::lock_guard<std::recursive_mutex> lock_guard_env(dbc_->env->lock);
                    dbc_->env->dbc_list.remove(reader_conn);
                }
                delete this->reader_cache_item_.value;
                this->reader_cache_item_ = CacheEntry<DBC*>();
            }
        }
    }

    this->current_connection_ = new_conn_wrapped;
    this->dbc_->wrapped_dbc = new_conn_wrapped;
    if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
        service->SetCurrentHostInfo(new_host);
    }
    LOG(INFO) << "Switched underlying connection.";
    return SQL_SUCCESS;
}

SQLRETURN AbstractReadWriteSplittingPlugin::SwitchToReaderConnection(const HostInfo &current_host) {
    if (current_host.GetHostRole() == READER && !odbc_helper_->IsClosed(dbc_)) {
        // Already connected to reader.
        return SQL_SUCCESS;
    }

    CloseReaderIfNecessary();

    DBC* reader_conn = GetCurrentReaderConn();
    SQLRETURN ret = SQL_ERROR;
    if (reader_conn == nullptr || odbc_helper_->IsClosed(reader_conn)) {
        ret = InitializeReaderConnection();
    } else {
        ret = SwitchCurrentConnectionTo(reader_conn, reader_host_info_);
        if (SQL_SUCCEEDED(ret)) {
            LOG(INFO) << "Switched from a writer to a reader host. New reader host: '" << reader_host_info_.GetHost() << "'";
        }
    }

    return ret;
}

std::pair<std::chrono::steady_clock::time_point, std::chrono::milliseconds>
AbstractReadWriteSplittingPlugin::GetKeepAliveTimeout() {
    const std::chrono::milliseconds keep_alive_timeout = MapUtils::GetMillisecondsValue(
        dbc_->conn_attr, KEY_CACHED_READER_KEEP_ALIVE_TIMEOUT_MS, default_keep_alive_timeout_);
    const std::chrono::steady_clock::time_point expiry_time = std::chrono::steady_clock::now() + keep_alive_timeout;
    return std::pair{expiry_time, keep_alive_timeout};
}

void AbstractReadWriteSplittingPlugin::CloseIdleConnections() {
    LOG(INFO) << "Closing all internal connections except for the current one.";
    CloseReaderConnectionIfIdle();
    CloseWriterConnectionIfIdle();
}

void AbstractReadWriteSplittingPlugin::CloseReaderConnectionIfIdle() {
    DBC* reader_conn = GetCurrentReaderConn();
    if (reader_conn != nullptr && reader_conn->wrapped_dbc != current_connection_
        && reader_conn->wrapped_dbc != dbc_->wrapped_dbc && !odbc_helper_->IsClosed(reader_conn)) {
        // reader_conn is open but is not currently in use, so we close it.
        this->reader_cache_item_ = CacheEntry<DBC*>();
        this->reader_host_info_ = HostInfo{};
        DisconnectAndFreeDBC(reader_conn);
    }
}

void AbstractReadWriteSplittingPlugin::CloseWriterConnectionIfIdle() {
    DBC* writer_conn = writer_connection_;
    if (writer_conn != nullptr && writer_conn->wrapped_dbc != current_connection_
        && writer_conn->wrapped_dbc != dbc_->wrapped_dbc && !odbc_helper_->IsClosed(writer_conn)) {
        // writer_conn is open but is not currently in use, so we close it.
        this->writer_connection_ = nullptr;
        this->writer_host_info_ = HostInfo{};
        DisconnectAndFreeDBC(writer_conn);
    }
}

void AbstractReadWriteSplittingPlugin::DisconnectAndFreeDBC(DBC* dbc, bool keep_dbc) {
    if (!dbc) {
        return;
    }

    this->odbc_helper_->Disconnect(dbc);

    if (!keep_dbc) {
        // RDS_FreeConnect handles statements, descriptors, wrapped_dbc,
        // dbc_list removal, error cleanup, and deletes the DBC.
        RDS_FreeConnect(dbc);
    } else {
        // Keep the DBC shell alive but detach the underlying handle.
        dbc->wrapped_dbc = nullptr;
    }
}

void AbstractReadWriteSplittingPlugin::CloseReaderIfExpired() {
    DBC* reader_conn = this->reader_cache_item_.value;
    if (reader_conn != nullptr
        && reader_conn->wrapped_dbc != current_connection_
        && reader_cache_item_.time_to_expire_ms != std::chrono::milliseconds(0)
        && std::chrono::steady_clock::now() > this->reader_cache_item_.expiry)
    {
        this->reader_cache_item_ = CacheEntry<DBC*>();
        this->reader_host_info_ = HostInfo{};
        DisconnectAndFreeDBC(reader_conn);
    }
}

DBC* AbstractReadWriteSplittingPlugin::GetCurrentReaderConn() {
    CloseReaderIfExpired();
    return reader_cache_item_.value;
}

SQLRETURN AbstractReadWriteSplittingPlugin::ApplyHandleAttributes(SQLHDBC wrapped) {
    if (!wrapped) {
        return SQL_SUCCESS;
    }
    // The connection a switch moves to is not the one the application set its attributes on, such as autocommit
    // and the access mode. String values are skipped: the application may have freed them since. The timeouts
    // only matter while connecting.
    for (const auto& [key, val] : dbc_->attr_map) {
        if (OdbcHelper::IsStringConnectAttr(key) || key == SQL_ATTR_LOGIN_TIMEOUT || key == SQL_ATTR_CONNECTION_TIMEOUT) {
            continue;
        }
        const RdsLibResult res = RdsLibLoader::CallFunctionChecked<RDS_FP_SQLSetConnectAttr>(
            dbc_->env->driver_lib_loader, RdsFuncNames::SetConnectAttr, wrapped, key, val.first, val.second);
        if (!SQL_SUCCEEDED(res.fn_result)) {
            // Moving on without it could leave the application in another mode, such as autocommit
            SetStmtError("Unable to apply connection attribute " + std::to_string(key) + " to the new connection.",
                ERR_RW_SWITCH_FAILED);
            return SQL_ERROR;
        }
    }
    return SQL_SUCCESS;
}

void AbstractReadWriteSplittingPlugin::SetStmtError(const std::string &msg, SQL_STATE_CODE state) {
    LOG(ERROR) << msg;
    // The first cause wins: callers add a general message after the specific one
    if (!last_switch_error_) {
        last_switch_error_ = std::make_pair(msg, state);
    }
    if (!annotate_statements_) {
        return;
    }
    const std::lock_guard<std::recursive_mutex> lock_guard_dbc(dbc_->lock);
    for (STMT* stmt : dbc_->stmt_list) {
        const std::lock_guard<std::recursive_mutex> lock_guard_stmt(stmt->lock);
        if (stmt->wrapped_stmt) {
            RdsLibLoader::CallFunctionChecked<RDS_FP_SQLFreeHandle>(dbc_->env->driver_lib_loader, RdsFuncNames::FreeHandle,
                SQL_HANDLE_STMT, stmt->wrapped_stmt);
        }
        stmt->wrapped_stmt = nullptr;
        ClearError(stmt);
        stmt->err = std::make_unique<ErrInfo>(msg, state);
    }
}
