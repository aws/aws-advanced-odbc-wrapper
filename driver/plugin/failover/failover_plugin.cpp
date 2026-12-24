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

#include "failover_plugin.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include "../../odbcapi.h"
#include "../../odbcapi_rds_helper.h"
#include "../base_plugin.h"

#include "../../host_selector/host_selector.h"
#include "../../host_selector/round_robin_host_selector.h"
#include "../../util/cluster_helper.h"
#include "../../util/connection_string_helper.h"
#include "../../util/connection_string_keys.h"
#include "../../util/logger_wrapper.h"
#include "../../util/map_utils.h"
#include "../../util/plugin_service.h"
#include "../../util/rds_lib_loader.h"
#include "../../util/rds_utils.h"

FailoverPlugin::FailoverPlugin(DBC* dbc) : FailoverPlugin(dbc, nullptr) {}

FailoverPlugin::FailoverPlugin(
    DBC* dbc,
    std::shared_ptr<BasePlugin> next_plugin) : BasePlugin(dbc, next_plugin)
{
    this->plugin_name_ = "FAILOVER";
    this->plugin_service_ = dbc->plugin_service;
    this->cluster_id_ = dbc->plugin_service->GetClusterId();
    this->dialect_ = dbc->plugin_service->GetDialect();
    this->host_selector_ = dbc->plugin_service->GetHostSelector();
    this->odbc_helper_ = dbc->plugin_service->GetOdbcHelper();

    std::map<std::string, std::string> &conn_info = dbc->conn_attr;
    this->failover_timeout_ms_ = MapUtils::GetMillisecondsValue(conn_info, KEY_FAILOVER_TIMEOUT, DEFAULT_FAILOVER_TIMEOUT_MS);
    this->failover_mode_ = InitFailoverMode(conn_info);
}

SQLRETURN FailoverPlugin::Connect(
    SQLHDBC        ConnectionHandle,
    SQLHWND        WindowHandle,
    SQLTCHAR *     OutConnectionString,
    SQLSMALLINT    BufferLength,
    SQLSMALLINT *  StringLengthPtr,
    SQLUSMALLINT   DriverCompletion)
{
    LOG(INFO) << "Entering Connect";
    return ConnectNext(
        ConnectionHandle,
        WindowHandle,
        OutConnectionString,
        BufferLength,
        StringLengthPtr,
        DriverCompletion
    );
}

SQLRETURN FailoverPlugin::Execute(
    SQLHSTMT       StatementHandle,
    SQLTCHAR *     StatementText,
    SQLINTEGER     TextLength)
{
    LOG(INFO) << "Entering Execute";
    STMT* stmt = static_cast<STMT*>(StatementHandle);
    DBC* dbc = stmt->dbc;
    const SQLRETURN ret = ExecuteNext(StatementHandle, StatementText, TextLength);

    if (SQL_SUCCEEDED(ret)) {
        return ret;
    }

    SQLSMALLINT stmt_length;
    SQLINTEGER native_error;
    SQLTCHAR sql_state[MAX_SQL_STATE_LEN] = { 0 };
    SQLTCHAR message[MAX_MSG_LEN] = { 0 };
    RDS_SQLError(nullptr, nullptr, stmt, sql_state, &native_error, message, MAX_MSG_LEN, &stmt_length, true);
    if (!CheckShouldFailover(AS_UTF8_CSTR(sql_state))) {
        return ret;
    }

    {
        const std::lock_guard<std::recursive_mutex> lock_guard_dbc(dbc->lock);
        // Invalidate statements, but don't fully clean up
        for (STMT* stmt : dbc->stmt_list) {
            const std::lock_guard<std::recursive_mutex> lock_guard_stmt(stmt->lock);
            stmt->wrapped_stmt = nullptr;
            OdbcHelper::InvalidateImplicitDescriptors(stmt);
            ClearError(stmt);
            stmt->err = std::make_unique<ErrInfo>("Failed to switch to a new connection.", ERR_FAILOVER_FAILED);
        }
        // and descriptors
        for (DESC* desc : dbc->desc_list) {
            const std::lock_guard<std::recursive_mutex> lock_guard_desc(desc->lock);
            desc->wrapped_desc = nullptr;
            ClearError(desc);
            desc->err = std::make_unique<ErrInfo>("Failed to switch to a new connection.", ERR_FAILOVER_FAILED);
        }
    }

    bool failover_result = false;
    const TRANSACTION_STATUS original_transaction_status = dbc->transaction_status;
    if (failover_mode_ == STRICT_WRITER) {
        failover_result = FailoverWriter(dbc);
    } else {
        failover_result = FailoverReader(dbc);
    }

    if (failover_result) {
        LOG(INFO) << "Successfully triggered failover";
        const ErrInfo err_info = TRANSACTION_OPEN == original_transaction_status
            ? ErrInfo("Transaction resolution unknown. Please re-configure session state if required and try restarting the transaction.", ERR_FAILOVER_UNKNOWN_TRANSACTION_STATE)
            : ErrInfo("The active connection has changed due to a connection failure. Please re-configure session state if required.", ERR_FAILOVER_SUCCESS);
        {
            const std::lock_guard<std::recursive_mutex> lock_guard_dbc(dbc->lock);
            // Set failover error messages for all related statements
            for (STMT* stmt : dbc->stmt_list) {
                const std::lock_guard<std::recursive_mutex> lock_guard_stmt(stmt->lock);
                ClearError(stmt);
                stmt->err = std::make_unique<ErrInfo>(err_info);
            }
            // and descriptors
            for (DESC* desc : dbc->desc_list) {
                const std::lock_guard<std::recursive_mutex> lock_guard_desc(desc->lock);
                ClearError(desc);
                desc->err = std::make_unique<ErrInfo>(err_info);
            }
        }
    }

    return ret;
}

bool FailoverPlugin::CheckShouldFailover(const char* sql_state)
{
    // Check if the SQL State is related to a communication error
    if (!this->dialect_->IsSqlStateNetworkError(sql_state)) {
        return false;
    }
    // A dialect without a topology query, such as an Aurora DB cluster group routing endpoint's, never has hosts to
    // fail over to. Return the error now instead of after the failover timeout.
    if (this->dialect_->GetTopologyQuery().empty()) {
        LOG(INFO) << "Not failing over after SQL state " << sql_state << ": the dialect has no topology";
        return false;
    }
    return true;
}

void FailoverPlugin::RemoveHostCandidate(const std::string& host, std::vector<HostInfo>& candidates)
{
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
        [host](HostInfo const& h) { return h.GetHost() == host; }),
        candidates.end());
}

bool FailoverPlugin::FailoverReader(DBC* dbc)
{
    auto curr_time = std::chrono::steady_clock::now();
    const auto end = curr_time + failover_timeout_ms_;

    LOG(INFO) << "Starting reader failover procedure";
    // The roles in this list might not be accurate, depending on whether the new topology has become available yet.
    std::vector<HostInfo> hosts;
    if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
        // When we pass a timeout of 0, we inform the plugin service that it should update its topology without waiting
        // for it to get updated, since we do not need updated topology to establish a reader connection.
        service->ForceRefreshHosts(false, std::chrono::milliseconds(0));
        hosts = service->GetFilteredHosts();
    }
    if (hosts.empty()) {
        LOG(INFO) << "No topology available";
        return false;
    }

    std::vector<HostInfo> reader_candidates;
    HostInfo original_writer;

    for (const auto& host : hosts) {
        if (host.IsHostWriter()) {
            original_writer = host;
        } else {
            reader_candidates.push_back(host);
        }
    }

    std::unordered_map<std::string, std::string> properties;
    RoundRobinHostSelector::SetRoundRobinWeight(reader_candidates, properties);

    std::string host_string;
    bool is_original_writer_still_writer = false;
    do {
        std::vector<HostInfo> remaining_readers(reader_candidates);
        while (!remaining_readers.empty() && (curr_time = std::chrono::steady_clock::now()) < end) {
            LOG(INFO) << "Failover for ClusterId: " << cluster_id_ << ". Remaining Hosts: " << remaining_readers.size();
            HostInfo host;
            try {
                host = host_selector_->GetHost(remaining_readers, false, properties);
                host_string = host.GetHost();
                LOG(INFO) << "Selected Host: " << host_string;
            } catch (const std::exception& e) {
                LOG(INFO) << "No hosts in topology for: " << cluster_id_;
                return false;
            }
            const bool is_connected = ConnectToHost(dbc, host_string, odbc_helper_);
            if (!is_connected) {
                LOG(INFO) << "Unable to connect to: " << host_string;
                RemoveHostCandidate(host_string, remaining_readers);
                continue;
            }

            if (const std::shared_ptr<PluginService> service = plugin_service_.lock(); !GetNodeId(dbc, dialect_, odbc_helper_).empty()) {
                const HOST_ROLE role = service->GetHostListProvider()->GetConnectionRole(dbc);
                if (role == UNKNOWN) {
                    // The role query failed, so this connection cannot be trusted. Keep the host as a candidate for the next pass.
                    LOG(WARNING) << "Unable to determine the role of: " << host_string << ". Disconnecting and retrying later";
                    RemoveHostCandidate(host_string, remaining_readers);
                    odbc_helper_->Disconnect(dbc);
                    continue;
                }
                const bool is_reader = role == READER;
                if (is_reader || (this->failover_mode_ != STRICT_READER)) {
                    LOG(INFO) << "Connected to a new reader for: " << host_string;
                    if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
                        service->SetCurrentHostInfo(host);
                    }
                    return true;
                }
                LOG(INFO) << "Strict Reader Mode, not connected to a reader: " << host_string;
            }
            RemoveHostCandidate(host_string, remaining_readers);
            odbc_helper_->Disconnect(dbc);
            LOG(INFO) << "Cleaned up first connection, required a strict reader: " << host_string << ", " << dbc;

            if (host.IsHostWriter()) {
                // The reader candidate is actually a writer, which is not valid when failoverMode is STRICT_READER.
                // We will remove it from the list of reader candidates to avoid retrying it in future iterations.
                RemoveHostCandidate(host_string, reader_candidates);
            }
        }

        // We were not able to connect to any of the original readers. We will try connecting to the original writer,
        // which may have been demoted to a reader.
        if (std::chrono::steady_clock::now() > end) {
            // Timed out.
            continue;
        }

        if (this->failover_mode_ == STRICT_READER && is_original_writer_still_writer) {
            // The original writer has been verified, so it is not valid when in STRICT_READER mode.
            continue;
        }

        // Try the original writer, which may have been demoted to a reader.
        host_string = original_writer.GetHost();
        const bool is_connected = ConnectToHost(dbc, host_string, odbc_helper_);
        if (is_connected) {
            if (GetNodeId(dbc, dialect_, odbc_helper_).empty()) {
                odbc_helper_->Disconnect(dbc);
                LOG(WARNING) << "Reconnection to original writer failed";
                continue;
            }
            if (const std::shared_ptr<PluginService> service = plugin_service_.lock(); service != nullptr) {
                const HOST_ROLE role = service->GetHostListProvider()->GetConnectionRole(dbc);
                if (role == UNKNOWN) {
                    odbc_helper_->Disconnect(dbc);
                    LOG(WARNING) << "Unable to determine the role of original writer: " << host_string << ". Retrying";
                    continue;
                }
                if (role == WRITER) {
                    is_original_writer_still_writer = true;
                    if (STRICT_READER == this->failover_mode_) {
                        LOG(INFO) << "Strict Reader Mode, not connected to a reader: " << host_string;
                        continue;
                    }
                }
            }
            LOG(INFO) << "Reader failover connected to writer instance for: " << host_string;
            if (const std::shared_ptr<PluginService> service = plugin_service_.lock()) {
                service->SetCurrentHostInfo(original_writer);
            }
            return true;
        }
        LOG(INFO) << "Failed to connect to host: " << original_writer;
    } while (std::chrono::steady_clock::now() < end);

    // Timed out.
    odbc_helper_->Disconnect(dbc);
    LOG(INFO) << "The reader failover process was not able to establish a connection before timing out";
    return false;
}

bool FailoverPlugin::FailoverWriter(DBC *dbc)
{
    const auto end = std::chrono::steady_clock::now() + failover_timeout_ms_;
    const std::shared_ptr<PluginService> service = plugin_service_.lock();
    if (!service) {
        return false;
    }

    LOG(INFO) << "Starting writer failover procedure";
    service->ForceRefreshHosts(true, failover_timeout_ms_);

    // The topology can still name the old writer, for example while the monitor has not seen the failover yet.
    // Keep reading the topology the monitor maintains and retry until a writer is verified or the timeout expires.
    while (true) {
        if (TryConnectToWriter(dbc, service)) {
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= end) {
            break;
        }
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(WRITER_RETRY_DELAY_MS, end - now));
    }

    odbc_helper_->Disconnect(dbc);
    LOG(INFO) << "The writer failover process was not able to connect to a writer before timing out for: " << cluster_id_;
    return false;
}

bool FailoverPlugin::TryConnectToWriter(DBC* dbc, const std::shared_ptr<PluginService>& service)
{
    const std::vector<HostInfo> hosts = service->GetFilteredHosts();
    std::unordered_map<std::string, std::string> properties;
    RoundRobinHostSelector::SetRoundRobinWeight(hosts, properties);
    HostInfo host;
    try {
        host = host_selector_->GetHost(hosts, true, properties);
    } catch (const std::exception& e) {
        LOG(INFO) << "No writer in topology for: " << cluster_id_;
        return false;
    }
    const std::string host_string = host.GetHost();
    LOG(INFO) << "Writer failover connection to a new writer: " << host_string;

    if (!ConnectToHost(dbc, host_string, odbc_helper_)) {
        LOG(INFO) << "Writer failover unable to connect to: " << host_string;
        return false;
    }
    if (GetNodeId(dbc, dialect_, odbc_helper_).empty()) {
        LOG(INFO) << "Writer failover unable to query the instance for: " << host_string;
        odbc_helper_->Disconnect(dbc);
        return false;
    }
    if (service->GetHostListProvider()->GetConnectionRole(dbc) != WRITER) {
        // Not left connected: after a failed failover, statements must not run on a reader.
        LOG(WARNING) << "The new writer was identified to be " << host_string << ", but querying the instance for its role returned a reader";
        odbc_helper_->Disconnect(dbc);
        return false;
    }
    LOG(INFO) << "Writer failover connected to a new writer for: " << host_string;
    service->SetCurrentHostInfo(host);
    return true;
}

bool FailoverPlugin::ConnectToHost(DBC* dbc, const std::string& host_string, const std::shared_ptr<OdbcHelper> &odbc_helper)
{
    if (TRANSACTION_OPEN == dbc->transaction_status) {
        // TODO - Need to revisit rolling back internally
        //  Using psqlodbc's rollback causes issues with the underlying driver
        //  where it would encounter a read access violation
        //  potentially a order of operation issue
        // Set transaction to closed internally
        // we are cleaning up the underlying DBC
        dbc->transaction_status = TRANSACTION_CLOSED;
    }

    odbc_helper->Disconnect(dbc);
    LOG(INFO) << "Attempting to connect to host: " << host_string;
    dbc->conn_attr.insert_or_assign(KEY_SERVER, host_string);

    // Update port from the template host if available
    if (const std::shared_ptr<PluginService> service = dbc->plugin_service) {
        const int port = service->GetTemplateHostInfo().GetPort();
        if (port != HostInfo::NO_PORT) {
            dbc->conn_attr.insert_or_assign(KEY_PORT, std::to_string(port));
        }
    }

    return SQL_SUCCEEDED(dbc->plugin_head->Connect(dbc, nullptr, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
}

FailoverMode FailoverPlugin::InitFailoverMode(std::map<std::string, std::string>& conn_info)
{
    FailoverMode mode = UNKNOWN_FAILOVER_MODE;
    if (conn_info.contains(KEY_FAILOVER_MODE)) {
        const std::string local_str = conn_info.at(KEY_FAILOVER_MODE);
        const std::string local_str_upper = RDS_STR_UPPER(local_str);
        if (FAILOVER_MODE_TABLE.contains(local_str_upper)) {
            mode = FAILOVER_MODE_TABLE.at(local_str_upper);
        }
    }

    if (mode == UNKNOWN_FAILOVER_MODE) {
        const std::string host = MapUtils::GetStringValue(conn_info, KEY_SERVER, "");
        mode = RdsUtils::IsRdsReaderClusterDns(host) ? READER_OR_WRITER : STRICT_WRITER;
    }

    return mode;
}
