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

#ifndef CLUSTER_TOPOLOGY_MONITOR_H
#define CLUSTER_TOPOLOGY_MONITOR_H

#include "../util/windows_headers.h"

#include <sql.h>
#include <sqltypes.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "../dialect/dialect.h"
#include "../driver.h"
#include "../host_info.h"
#include "../plugin/default_plugin.h"
#include "../util/logger_wrapper.h"
#include "../util/odbc_helper.h"
#include "../util/plugin_service.h"
#include "../util/rds_strings.h"
#include "../util/sliding_cache_map.h"
#include "topology_util.h"

struct DBC;
struct ENV;

class ClusterTopologyMonitor {
public:
    ClusterTopologyMonitor(const std::shared_ptr<PluginService>& plugin_service,
        const std::shared_ptr<TopologyUtil>& topology_util);
    ClusterTopologyMonitor(const std::shared_ptr<PluginService>& plugin_service,
        const std::shared_ptr<TopologyUtil>& topology_util,
        std::map<std::string, std::string> conn_attr,
        std::string cluster_id,
        const HostInfo& initial_host,
        const HostInfo& template_host
    );
    ~ClusterTopologyMonitor();

    void UpdateDialect(const std::shared_ptr<TopologyUtil>& topology_util, const std::shared_ptr<Dialect>& dialect);

    virtual void SetClusterId(const std::string& cluster_id);
    virtual std::vector<HostInfo> ForceRefresh(bool verify_writer, std::chrono::milliseconds timeout_ms);
    virtual std::vector<HostInfo> ForceRefresh(SQLHDBC hdbc, std::chrono::milliseconds timeout_ms);

    virtual void StartMonitor();

protected:
    void Run();
    void MonitorLoop();
    virtual std::vector<HostInfo> WaitForTopologyUpdate(std::chrono::milliseconds timeout_ms);
    // Opens the ignore-topology-request window, except on the first writer verification.
    void OnWriterVerified();
    void DelayMainThread(bool use_high_refresh_rate);
    std::vector<HostInfo> FetchTopologyUpdateCache(SQLHDBC hdbc);
    void UpdateTopologyCache(const std::vector<HostInfo>& hosts);
    std::string ConnForHost(const std::string& new_host) const;

private:
    class NodeMonitoringThread;
    std::shared_ptr<TopologyUtil> topology_util_;
    mutable std::mutex topology_dialect_mutex_;
    bool InPanicMode() const;
    std::vector<HostInfo> OpenAnyConnGetHosts();
    void CleanUpDbc(std::shared_ptr<SQLHDBC>& dbc);

    bool HandlePanicMode();
    bool HandleRegularMode();
    void HandleIgnoreTopologyTiming();
    void InitNodeMonitors();
    bool GetPossibleWriterConn();

    std::shared_ptr<BasePlugin> plugin_head_;
    std::shared_ptr<OdbcHelper> odbc_helper_;
    std::string cluster_id_;
    HostInfo initial_host_;
    HostInfo template_host_;
    std::map<std::string, std::string> connection_attributes_;

    std::shared_ptr<PluginService> plugin_service_;

    // Track Update Request
    std::atomic<bool> request_update_topology_;
    std::mutex request_update_topology_mutex_;
    std::condition_variable_any request_update_topology_cv_;
    const std::chrono::milliseconds TOPOLOGY_REQUEST_WAIT_MS = std::chrono::milliseconds(50);

    // Track Topology Updated
    std::mutex topology_updated_mutex_;
    std::condition_variable topology_updated_;
    const std::chrono::milliseconds TOPOLOGY_UPDATE_WAIT_MS = std::chrono::milliseconds(1000);
    std::atomic<uint64_t> topology_version_{0};

    static constexpr std::chrono::seconds DEFAULT_IGNORE_TOPOLOGY_REQUEST_S = std::chrono::seconds(30);
    static constexpr std::chrono::milliseconds DEFAULT_HIGH_REFRESH_RATE_MS = std::chrono::milliseconds(100);
    static constexpr std::chrono::seconds DEFAULT_HIGH_REFRESH_AFTER_PANIC_S = std::chrono::seconds(30);
    static constexpr std::chrono::seconds DEFAULT_REFRESH_RATE_S = std::chrono::seconds(30);

    // While steady_clock::now() is before this time, ForceRefresh returns the cached topology. Epoch = no window.
    std::atomic<std::chrono::steady_clock::time_point> ignore_topology_request_end_ms_;
    std::atomic<bool> writer_verified_before_{false};
    std::chrono::milliseconds ignore_topology_request_ms_ = DEFAULT_IGNORE_TOPOLOGY_REQUEST_S;
    std::chrono::steady_clock::time_point high_refresh_end_time_;
    std::chrono::milliseconds high_refresh_rate_ms_ = DEFAULT_HIGH_REFRESH_RATE_MS;
    const std::chrono::seconds high_refresh_rate_after_panic_ = DEFAULT_HIGH_REFRESH_AFTER_PANIC_S;
    std::chrono::milliseconds refresh_rate_ms_ = DEFAULT_REFRESH_RATE_S;
    std::chrono::steady_clock::time_point epoch_;

    // Main Thread
    std::mutex start_mutex_;
    std::stop_source stop_source_;
    std::jthread monitoring_thread_;
    // Children / Node Threads
    std::map<std::string, std::shared_ptr<NodeMonitoringThread>> node_monitoring_threads_;
    std::atomic<bool> node_threads_stop_;

    // Children Thread Connections & Host Info
    std::shared_ptr<SQLHDBC> node_threads_writer_hdbc_;
    std::shared_ptr<HostInfo> node_threads_writer_host_info_;
    std::shared_ptr<SQLHDBC> node_threads_reader_hdbc_;
    std::shared_ptr<std::vector<HostInfo>> node_threads_latest_topology_;

    std::mutex node_threads_writer_hdbc_mutex_;
    std::mutex node_threads_writer_host_info_mutex_;
    std::mutex node_threads_reader_hdbc_mutex_;
    std::mutex node_threads_latest_topology_mutex_;

    // TODO(yuenhcol), review if these can be done without mutex/atomics
    // There should be only at most 1 thread interacting with these
    // Connection Information for main thread
    std::atomic<bool> is_writer_connection_;
    SQLHENV henv_;
    SQLHDBC hdbc_;
    std::mutex hdbc_mutex_;
    std::shared_ptr<SQLHDBC> main_hdbc_;
    std::shared_ptr<HostInfo> main_writer_host_info_;

    std::shared_ptr<Dialect> dialect_;

    static constexpr int DEFAULT_TIMEOUT_SECONDS = 10;
};

class ClusterTopologyMonitor::NodeMonitoringThread {
public:
    NodeMonitoringThread(ClusterTopologyMonitor* monitor, const std::shared_ptr<HostInfo>& host_info,
        const std::shared_ptr<HostInfo>& writer_host_info, const std::shared_ptr<OdbcHelper> &odbc_helper);
    ~NodeMonitoringThread();

private:
    void Run(std::stop_token stop_token);
    void MonitorLoop(std::stop_token stop_token);
    void HandleReconnect();
    void HandleWriterConn();
    void HandleReaderConn();
    void ReaderThreadFetchTopology();

    ClusterTopologyMonitor* main_monitor_;
    std::map<std::string, std::string> conn_info_;
    std::shared_ptr<HostInfo> host_info_;
    std::shared_ptr<HostInfo> writer_host_info_;
    bool writer_changed_ = false;
    SQLHDBC hdbc_ = SQL_NULL_HDBC;
    bool reader_update_topology_ = false;
    std::shared_ptr<OdbcHelper> odbc_helper_;

    const std::chrono::milliseconds THREAD_SLEEP_MS_ = std::chrono::milliseconds(100);
    std::mutex sleep_mutex_;
    std::condition_variable_any sleep_cv_;

    // Declared last so it is joined first, before the members it uses are destroyed.
    std::jthread node_thread_;
};

#endif // CLUSTER_TOPOLOGY_MONITOR_H
