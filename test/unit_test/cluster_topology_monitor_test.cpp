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

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../driver/host_list_providers/cluster_topology_monitor.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"

namespace {

const HostInfo CACHED_WRITER("cached-writer", 5432, UP, WRITER);
const HostInfo REFRESHED_WRITER("refreshed-writer", 5432, UP, WRITER);

constexpr std::chrono::milliseconds REFRESH_TIMEOUT{1000};
constexpr std::chrono::milliseconds LONG_WINDOW{60000};
constexpr std::chrono::milliseconds SHORT_WINDOW{1};

// Holds the topology cache in memory; no base driver is loaded.
class MonitorTestPluginService : public PluginService {
public:
    MonitorTestPluginService()
        : test_odbc_helper_(std::make_shared<OdbcHelper>(std::make_shared<RdsLibLoader>(), nullptr)) {}

    std::vector<HostInfo> GetHosts() override {
        const std::lock_guard<std::mutex> lock(hosts_mutex_);
        return test_hosts_;
    }
    void SetHosts(const std::vector<HostInfo>& hosts) override {
        const std::lock_guard<std::mutex> lock(hosts_mutex_);
        test_hosts_ = hosts;
    }
    std::shared_ptr<OdbcHelper> GetOdbcHelper() override { return test_odbc_helper_; }
    std::shared_ptr<Dialect> GetDialect() override { return nullptr; }

private:
    std::mutex hosts_mutex_;
    std::vector<HostInfo> test_hosts_;
    std::shared_ptr<OdbcHelper> test_odbc_helper_;
};

// The monitor thread is never started. A topology refresh is recorded instead of waited for,
// and the window is opened the same way the monitor thread does when it verifies a writer.
class TestClusterTopologyMonitor : public ClusterTopologyMonitor {
public:
    TestClusterTopologyMonitor(const std::shared_ptr<PluginService>& plugin_service, const std::chrono::milliseconds ignore_window)
        : ClusterTopologyMonitor(
            plugin_service,
            nullptr,
            {{KEY_IGNORE_TOPOLOGY_REQUEST, std::to_string(ignore_window.count())}},
            "test-cluster",
            HostInfo("test-cluster.cluster-xyz.us-east-2.rds.amazonaws.com", 5432),
            HostInfo("?.xyz.us-east-2.rds.amazonaws.com", 5432)) {}

    using ClusterTopologyMonitor::OnWriterVerified;

    int refresh_count = 0;

protected:
    std::vector<HostInfo> WaitForTopologyUpdate(std::chrono::milliseconds /* timeout_ms */) override {
        ++refresh_count;
        return {REFRESHED_WRITER};
    }
};

// Uses the real WaitForTopologyUpdate so a topology request can be left pending.
class DelayTestClusterTopologyMonitor : public ClusterTopologyMonitor {
public:
    explicit DelayTestClusterTopologyMonitor(const std::shared_ptr<PluginService>& plugin_service)
        : ClusterTopologyMonitor(
            plugin_service,
            nullptr,
            {},
            "test-cluster",
            HostInfo("test-cluster.cluster-xyz.us-east-2.rds.amazonaws.com", 5432),
            HostInfo("?.xyz.us-east-2.rds.amazonaws.com", 5432)) {}

    using ClusterTopologyMonitor::DelayMainThread;
    using ClusterTopologyMonitor::WaitForTopologyUpdate;
};

}  // namespace

class ClusterTopologyMonitorTest : public ::testing::Test {
protected:
    void SetUp() override {
        plugin_service_ = std::make_shared<MonitorTestPluginService>();
        plugin_service_->SetHosts({CACHED_WRITER});
    }

    std::shared_ptr<MonitorTestPluginService> plugin_service_;
};

TEST_F(ClusterTopologyMonitorTest, ForceRefresh_NoWindow_RefreshesTopology) {
    TestClusterTopologyMonitor monitor(plugin_service_, LONG_WINDOW);

    const std::vector<HostInfo> hosts = monitor.ForceRefresh(true, REFRESH_TIMEOUT);

    EXPECT_EQ(1, monitor.refresh_count);
    ASSERT_EQ(1u, hosts.size());
    EXPECT_EQ(REFRESHED_WRITER.GetHost(), hosts[0].GetHost());
    ASSERT_EQ(1u, plugin_service_->GetHosts().size());
    EXPECT_EQ(REFRESHED_WRITER.GetHost(), plugin_service_->GetHosts()[0].GetHost());
}

// The initial connection verifies the writer too, but no failover has happened,
// so a writer failover right after connecting must not reuse that topology.
TEST_F(ClusterTopologyMonitorTest, ForceRefresh_AfterInitialWriterVerification_RefreshesTopology) {
    TestClusterTopologyMonitor monitor(plugin_service_, LONG_WINDOW);
    monitor.OnWriterVerified();

    const std::vector<HostInfo> hosts = monitor.ForceRefresh(true, REFRESH_TIMEOUT);

    EXPECT_EQ(1, monitor.refresh_count);
    ASSERT_EQ(1u, hosts.size());
    EXPECT_EQ(REFRESHED_WRITER.GetHost(), hosts[0].GetHost());
}

TEST_F(ClusterTopologyMonitorTest, ForceRefresh_InsideWindow_ReturnsCachedTopology) {
    TestClusterTopologyMonitor monitor(plugin_service_, LONG_WINDOW);
    monitor.OnWriterVerified();  // Initial connection
    monitor.OnWriterVerified();  // After failover

    for (const bool verify_writer : {true, false}) {
        const std::vector<HostInfo> hosts = monitor.ForceRefresh(verify_writer, REFRESH_TIMEOUT);

        EXPECT_EQ(0, monitor.refresh_count) << "verify_writer=" << verify_writer;
        ASSERT_EQ(1u, hosts.size());
        EXPECT_EQ(CACHED_WRITER.GetHost(), hosts[0].GetHost()) << "verify_writer=" << verify_writer;
    }
}

TEST_F(ClusterTopologyMonitorTest, ForceRefresh_InsideWindowWithEmptyCache_RefreshesTopology) {
    plugin_service_->SetHosts({});
    TestClusterTopologyMonitor monitor(plugin_service_, LONG_WINDOW);
    monitor.OnWriterVerified();
    monitor.OnWriterVerified();

    const std::vector<HostInfo> hosts = monitor.ForceRefresh(true, REFRESH_TIMEOUT);

    EXPECT_EQ(1, monitor.refresh_count);
    ASSERT_EQ(1u, hosts.size());
    EXPECT_EQ(REFRESHED_WRITER.GetHost(), hosts[0].GetHost());
}

// The window has ended, but the monitor thread has not cleared it yet. A failover
// starting in that gap must still refresh: the cached writer may now be a reader.
TEST_F(ClusterTopologyMonitorTest, ForceRefresh_AfterWindowExpired_RefreshesTopology) {
    TestClusterTopologyMonitor monitor(plugin_service_, SHORT_WINDOW);
    monitor.OnWriterVerified();
    monitor.OnWriterVerified();
    std::this_thread::sleep_for(SHORT_WINDOW * 20);

    const std::vector<HostInfo> hosts = monitor.ForceRefresh(true, REFRESH_TIMEOUT);

    EXPECT_EQ(1, monitor.refresh_count);
    ASSERT_EQ(1u, hosts.size());
    EXPECT_EQ(REFRESHED_WRITER.GetHost(), hosts[0].GetHost());
}

// While a topology request stays pending, repeated delays must still throttle the main loop
// instead of returning at once.
TEST_F(ClusterTopologyMonitorTest, DelayMainThread_PendingRequest_StillThrottles) {
    DelayTestClusterTopologyMonitor monitor(plugin_service_);
    monitor.WaitForTopologyUpdate(std::chrono::milliseconds(0));  // Leaves a request pending

    for (int i = 0; i < 3; ++i) {
        const auto start = std::chrono::steady_clock::now();
        monitor.DelayMainThread(false);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        EXPECT_GE(elapsed, std::chrono::milliseconds(40)) << "iteration " << i;
        EXPECT_LT(elapsed, std::chrono::seconds(1)) << "iteration " << i;
    }
}
