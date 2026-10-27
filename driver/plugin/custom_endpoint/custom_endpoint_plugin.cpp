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

#include "custom_endpoint_plugin.h"

#include <aws/core/Aws.h>

#include "../../util/auth_provider.h"
#include "../../util/connection_string_keys.h"
#include "../../util/logger_wrapper.h"
#include "../../util/map_utils.h"

#include <memory>
#include <unordered_map>

// Initialize static members
std::mutex CustomEndpointPlugin::endpoint_monitors_mutex_;
std::unordered_map<std::string, std::pair<unsigned int, std::shared_ptr<CustomEndpointMonitor>>> CustomEndpointPlugin::endpoint_monitors_;

CustomEndpointPlugin::CustomEndpointPlugin(DBC* dbc) : CustomEndpointPlugin(dbc, nullptr) {}

CustomEndpointPlugin::CustomEndpointPlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin) : CustomEndpointPlugin(
    dbc,
    next_plugin,
    nullptr,
    nullptr) {}

CustomEndpointPlugin::CustomEndpointPlugin(
    DBC* dbc,
    std::shared_ptr<BasePlugin> next_plugin,
    const std::shared_ptr<PluginService>& plugin_service,
    const std::shared_ptr<CustomEndpointMonitor>& endpoint_monitor) : BasePlugin(dbc, next_plugin)
{
    this->plugin_name_ = "CUSTOM_ENDPOINT";
    this->plugin_service_ = plugin_service ? plugin_service : dbc->service_container->GetPluginService();

    // Monitors are keyed by the custom endpoint, not the cluster ID. Several custom endpoints
    // of one cluster share the cluster ID but each has its own members.
    this->host_ = MapUtils::GetStringValue(dbc->conn_attr, KEY_SERVER, "");
    this->region_ = MapUtils::GetStringValue(dbc->conn_attr, KEY_CUSTOM_ENDPOINT_REGION, RdsUtils::GetRdsRegion(this->host_));
    this->profile_ = MapUtils::GetStringValue(dbc->conn_attr, KEY_AWS_PROFILE, "");
    if (this->region_.empty() && !this->profile_.empty()) {
        this->region_ = AuthProvider::GetRegionForProfile(this->profile_);
    }
    if (this->region_.empty()) {
        throw std::runtime_error("Unable to determine connection region. If you are using a non-standard RDS URL, please set the 'CUSTOM_ENDPOINT_REGION' property");
    }

    this->wait_for_info_ = MapUtils::GetBooleanValue(dbc->conn_attr, KEY_WAIT_FOR_CUSTOM_ENDPOINT_INFO, false);
    this->wait_duration_ms_ = MapUtils::GetMillisecondsValue(
        dbc->conn_attr,
        KEY_WAIT_FOR_CUSTOM_ENDPOINT_INFO_TIMEOUT_MS,
        CustomEndpointPlugin::DEFAULT_WAIT_FOR_INFO_TIMEOUT_MS);
    this->refresh_rate_ms_ = MapUtils::GetMillisecondsValue(
        dbc->conn_attr,
        KEY_CUSTOM_ENDPOINT_INTERVAL_MS,
        CustomEndpointPlugin::DEFAULT_MONITORING_INTERVAL_MS);
    this->max_refresh_rate_ms_ = MapUtils::GetMillisecondsValue(
        dbc->conn_attr,
        KEY_CUSTOM_ENDPOINT_MAX_INTERVAL_MS,
        CustomEndpointPlugin::DEFAULT_MAX_MONITORING_INTERVAL_MS);
    this->exponential_backoff_rate_ = MapUtils::GetIntValue(dbc->conn_attr, KEY_CUSTOM_ENDPOINT_BACKOFF_RATE, DEFAULT_EXPONENTIAL_BACKOFF_RATE);

    this->endpoint_monitor_ = endpoint_monitor ? endpoint_monitor : InitEndpointMonitor();
}

CustomEndpointPlugin::~CustomEndpointPlugin()
{
    const std::lock_guard lock_guard(endpoint_monitors_mutex_);
    if (const auto itr = endpoint_monitors_.find(this->host_); itr != endpoint_monitors_.end()) {
        std::pair<unsigned int, std::shared_ptr<CustomEndpointMonitor>>& pair = itr->second;
        if (pair.first == 1) {
            endpoint_monitors_.erase(this->host_);
            LOG(INFO) << "Shut down Endpoint Monitor for: " <<  this->host_;
        } else {
            pair.first--;
            LOG(INFO) << "Decremented Endpoint Monitor usage count for: " << this->host_ << ", to: " << pair.first;
        }
    }
}

SQLRETURN CustomEndpointPlugin::Connect(
    SQLHDBC        ConnectionHandle,
    SQLHWND        WindowHandle,
    SQLTCHAR *     OutConnectionString,
    SQLSMALLINT    BufferLength,
    SQLSMALLINT *  StringLengthPtr,
    SQLUSMALLINT   DriverCompletion)
{
    LOG(INFO) << "Entering Connect";
    const DBC* dbc = static_cast<DBC*>(ConnectionHandle);
    if (dbc->conn_attr.contains(KEY_MONITORING_CONN_UUID)) {
        return ConnectNext(ConnectionHandle, WindowHandle, OutConnectionString, BufferLength, StringLengthPtr, DriverCompletion);
    }

    const std::string host = MapUtils::GetStringValue(dbc->conn_attr, KEY_SERVER, "");

    if (!RdsUtils::IsRdsDns(host)) {
        return ConnectNext(
            ConnectionHandle,
            WindowHandle,
            OutConnectionString,
            BufferLength,
            StringLengthPtr,
            DriverCompletion
        );
    }

    if (this->wait_for_info_) {
        WaitForInfo();
    }

    return ConnectNext(
        ConnectionHandle,
        WindowHandle,
        OutConnectionString,
        BufferLength,
        StringLengthPtr,
        DriverCompletion
    );
}

SQLRETURN CustomEndpointPlugin::Execute(
    SQLHSTMT       StatementHandle,
    SQLTCHAR *     StatementText,
    SQLINTEGER     TextLength)
{
    LOG(INFO) << "Entering Execute";
    if (this->wait_for_info_) {
        WaitForInfo();
    }
    return ExecuteNext(StatementHandle, StatementText, TextLength);
}

std::shared_ptr<CustomEndpointMonitor> CustomEndpointPlugin::InitEndpointMonitor() {
    std::shared_ptr<CustomEndpointMonitor> monitor;
    const std::lock_guard lock_guard(endpoint_monitors_mutex_);
    if (const auto itr = endpoint_monitors_.find(this->host_); itr != endpoint_monitors_.end()) {
        std::pair<unsigned int, std::shared_ptr<CustomEndpointMonitor>>& pair = itr->second;
        pair.first++;
        monitor = pair.second;
        LOG(INFO) << "Incremented Endpoint Monitor usage count for: " << this->host_ << ", to: " << pair.first;
    } else {
        monitor = std::make_shared<CustomEndpointMonitor>(
            this->host_,
            this->region_,
            this->profile_,
            this->refresh_rate_ms_,
            this->max_refresh_rate_ms_,
            this->exponential_backoff_rate_
        );
        const std::pair<unsigned int, std::shared_ptr<CustomEndpointMonitor>> pair = {1, monitor};
        endpoint_monitors_.insert_or_assign(this->host_, pair);
        LOG(INFO) << "Created Endpoint Monitor for: " << this->host_;
    }
    return monitor;
}

bool CustomEndpointPlugin::WaitForInfo() {
    bool has_info = endpoint_monitor_->HasInfo();
    if (has_info) {
        return true;
    }

    LOG(INFO) << "Custom endpoint info for " << this->host_ << " not found. Waiting for " << this->wait_duration_ms_.count() << "ms for monitor to fetch info.";

    const auto wait_for_end = std::chrono::steady_clock::now() + this->wait_duration_ms_;

    while (!has_info && std::chrono::steady_clock::now() < wait_for_end) {
        std::this_thread::sleep_for(WAIT_FOR_INFO_SLEEP_DIR_MS);
        has_info = endpoint_monitor_->HasInfo();
    }

    if (!has_info) {
        LOG(WARNING) << "Custom endpoint timed out after " << this->wait_duration_ms_.count() << "ms while waiting for custom endpoint info for host " << this->host_;
    }
    return has_info;
}
