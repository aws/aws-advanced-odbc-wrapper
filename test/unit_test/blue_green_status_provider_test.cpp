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

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../driver/plugin/blue_green/blue_green_interim_status.h"
#include "../../driver/plugin/blue_green/blue_green_phase.h"
#include "../../driver/plugin/blue_green/blue_green_role.h"
#include "../../driver/plugin/blue_green/blue_green_status.h"
#include "../../driver/plugin/blue_green/blue_green_status_provider.h"
#include "../../driver/util/concurrent_map.h"
#include "common_mock_objects.h"

namespace {
    const std::string BG_ID = "bgd-unit-test";
    const int PORT = 5432;

    const std::string BLUE_HOST = "db-1.xyz.us-west-2.rds.amazonaws.com";
    const std::string BLUE_CLUSTER_HOST = "db.cluster-xyz.us-west-2.rds.amazonaws.com";
    const std::string BLUE_IP = "10.0.0.1";
    const std::string GREEN_HOST = "db-1-green-abc123.xyz.us-west-2.rds.amazonaws.com";
    const std::string GREEN_CLUSTER_HOST = "db-green-abc123.cluster-xyz.us-west-2.rds.amazonaws.com";
    const std::string GREEN_IP = "10.0.0.2";

    // Exposes PrepareStatus, which the monitors call, so tests can replay a sequence of interim statuses.
    class TestBlueGreenStatusProvider : public BlueGreenStatusProvider {
    public:
        using BlueGreenStatusProvider::BlueGreenStatusProvider;
        using BlueGreenStatusProvider::PrepareStatus;
        using BlueGreenStatusProvider::monitor_mutex_;
        using BlueGreenStatusProvider::pending_restart_;
        using BlueGreenStatusProvider::reset_monitoring_thread_;
        using BlueGreenStatusProvider::stopped_;
        using BlueGreenStatusProvider::ResetContext;
        using BlueGreenStatusProvider::monitors_;
    };

    BlueGreenInterimStatus MakeStatus(BlueGreenPhase phase, const std::string& writer_host,
                                      const std::string& cluster_host, const std::string& ip) {
        const std::vector<HostInfo> topology{HostInfo(writer_host, PORT, UP, WRITER)};
        const std::map<std::string, std::optional<std::string>> ips{{writer_host, ip}, {cluster_host, ip}};
        return {phase, "1.0", PORT, topology, topology, ips, ips, {writer_host, cluster_host}, false, false, false};
    }
}  // namespace

class BlueGreenStatusProviderTest : public testing::Test {
protected:
    std::shared_ptr<ConcurrentMap<std::string, BlueGreenStatus>> status_cache_ =
        std::make_shared<ConcurrentMap<std::string, BlueGreenStatus>>();
    TestBlueGreenStatusProvider provider_{nullptr, {}, status_cache_, BG_ID, "db"};

    BlueGreenStatus CachedStatus() {
        const std::optional<BlueGreenStatus> status = status_cache_->Get(BG_ID);
        EXPECT_TRUE(status.has_value());
        return status.value_or(BlueGreenStatus{});
    }

    static bool HasSubstituteRouteFor(BlueGreenStatus status, const std::string& host, BlueGreenRole role) {
        for (const auto& route : status.GetConnectRoutes()) {
            if (route->IsMatch(host, role) && route->ToString().find("SubstituteConnectRouting") != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

TEST_F(BlueGreenStatusProviderTest, PostRoutesBlueToGreen) {
    provider_.PrepareStatus(BlueGreenRole::SOURCE, MakeStatus(BlueGreenPhase::POST, BLUE_HOST, BLUE_CLUSTER_HOST, BLUE_IP));
    provider_.PrepareStatus(BlueGreenRole::TARGET, MakeStatus(BlueGreenPhase::POST, GREEN_HOST, GREEN_CLUSTER_HOST, GREEN_IP));

    BlueGreenStatus status = CachedStatus();
    EXPECT_EQ(BlueGreenPhase::POST, status.GetCurrentPhase().GetPhase());
    const auto nodes = status.GetCorrespondingNodes();
    ASSERT_TRUE(nodes.contains(BLUE_HOST));
    EXPECT_EQ(GREEN_HOST, nodes.at(BLUE_HOST).second.GetHost());
    EXPECT_TRUE(HasSubstituteRouteFor(status, BLUE_HOST, BlueGreenRole::SOURCE));
}

// The blue monitor reports phase UNKNOWN once its connection to the old blue drops mid-switchover. Its start topology
// is still valid, so blue connections must keep being rerouted to green instead of falling back to DNS (old blue).
TEST_F(BlueGreenStatusProviderTest, PostKeepsRoutingWhenBlueMonitorLosesConnection) {
    provider_.PrepareStatus(BlueGreenRole::SOURCE, MakeStatus(BlueGreenPhase::POST, BLUE_HOST, BLUE_CLUSTER_HOST, BLUE_IP));
    provider_.PrepareStatus(BlueGreenRole::TARGET, MakeStatus(BlueGreenPhase::POST, GREEN_HOST, GREEN_CLUSTER_HOST, GREEN_IP));
    provider_.PrepareStatus(BlueGreenRole::SOURCE, MakeStatus(BlueGreenPhase::UNKNOWN, BLUE_HOST, BLUE_CLUSTER_HOST, BLUE_IP));

    BlueGreenStatus status = CachedStatus();
    EXPECT_EQ(BlueGreenPhase::POST, status.GetCurrentPhase().GetPhase());
    const auto nodes = status.GetCorrespondingNodes();
    ASSERT_TRUE(nodes.contains(BLUE_HOST));
    EXPECT_EQ(GREEN_HOST, nodes.at(BLUE_HOST).second.GetHost());
    EXPECT_TRUE(nodes.contains(BLUE_CLUSTER_HOST));
    EXPECT_TRUE(HasSubstituteRouteFor(status, BLUE_HOST, BlueGreenRole::SOURCE));
}

// Before any monitor has reported for a role there is nothing to map.
TEST_F(BlueGreenStatusProviderTest, NoMappingUntilBothRolesReport) {
    provider_.PrepareStatus(BlueGreenRole::SOURCE, MakeStatus(BlueGreenPhase::POST, BLUE_HOST, BLUE_CLUSTER_HOST, BLUE_IP));

    EXPECT_TRUE(CachedStatus().GetCorrespondingNodes().empty());
}

// A reset thread that is still running needs monitor_mutex_ before it can finish (ResetContext locks it after its
// wait loop). The destructor must not hold that lock while it joins the thread, or SQLFreeHandle never returns.
TEST_F(BlueGreenStatusProviderTest, DestructorReleasesLockBeforeJoiningResetThread) {
    auto provider = std::make_unique<TestBlueGreenStatusProvider>(
        nullptr, std::map<std::string, std::string>{}, status_cache_, BG_ID, "db");
    TestBlueGreenStatusProvider* raw = provider.get();
    std::atomic<bool> got_lock = false;

    // Fake reset thread that tries to grab the lock when destructor is called (pending_restart_ = false).
    raw->pending_restart_ = true;
    raw->reset_monitoring_thread_ = std::make_shared<std::thread>([raw, &got_lock] {
        while (raw->pending_restart_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (std::chrono::steady_clock::now() < deadline) {
            if (raw->monitor_mutex_.try_lock()) {
                // Got the lock, so destructor released it before joining.
                raw->monitor_mutex_.unlock();
                got_lock = true;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    provider.reset();  // Runs the destructor, pending_restart_ is set to false and joins reset thread
    EXPECT_TRUE(got_lock) << "Lock could not get acquired in reset thread.";
}

TEST_F(BlueGreenStatusProviderTest, ResetContext_DoesNotStartThreadsAfterStop) {
    const auto plugin_service = std::make_shared<testing::NiceMock<MockPluginService>>();
    // InitMonitoring calls this before creating a monitor, so throw error if it enters the function.
    EXPECT_CALL(*plugin_service, GetCurrentHostInfo())
        .WillRepeatedly(testing::Throw(std::runtime_error("monitors started after stop")));
    TestBlueGreenStatusProvider provider{plugin_service, {}, status_cache_, BG_ID, "db"};
    provider.pending_restart_ = true;
    provider.stopped_ = true;

    EXPECT_NO_THROW(provider.ResetContext());

    EXPECT_EQ(nullptr, provider.monitors_[BlueGreenRole::SOURCE]);
    EXPECT_EQ(nullptr, provider.monitors_[BlueGreenRole::TARGET]);
}
