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

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../../driver/host_info.h"
#include "../../driver/plugin/custom_endpoint/custom_endpoint_monitor.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/plugin_service.h"

namespace {
    class TestCustomEndpointMonitor : public CustomEndpointMonitor {
    public:
        using CustomEndpointMonitor::PublishHostFilter;
    };
}  // namespace

class CustomEndpointMonitorTest : public testing::Test {
protected:
    std::shared_ptr<PluginService> plugin_service_;
    std::vector<HostInfo> all_hosts_;
    HostInfo host_a_ = HostInfo("host_a.region.com", 1234, UP, READER, 0);
    HostInfo host_b_ = HostInfo("host_b.region.com", 1234, UP, READER, 0);

    void SetUp() override {
        all_hosts_ = {host_a_, host_b_};
        // Topology, host filters and the monitor's last seen filters are process wide, use keys no other test shares
        const std::map<std::string, std::string> conn_attr = {
            {KEY_CLUSTER_ID, TEST_CLUSTER_ID},
            {KEY_SERVER, TEST_ENDPOINT},
        };
        plugin_service_ = std::make_shared<PluginService>(nullptr, nullptr, conn_attr, "");
        plugin_service_->SetHosts(all_hosts_);
    }

    void TearDown() override {
        plugin_service_->SetHosts({});
        PluginService::SetEndpointHostFilter(TEST_ENDPOINT, {});
    }

    HostFilter AllowOnly(const HostInfo& host) const {
        HostFilter filter;
        filter.allowed_host_ids.insert(host.GetHostId());
        return filter;
    }

    static inline const std::string TEST_CLUSTER_ID = "custom-endpoint-monitor-test-cluster";
    static inline const std::string TEST_ENDPOINT = "monitor-test.cluster-custom-xyz.us-east-1.rds.amazonaws.com";
};

TEST_F(CustomEndpointMonitorTest, PublishHostFilter_ReportsChange) {
    EXPECT_TRUE(TestCustomEndpointMonitor::PublishHostFilter(TEST_ENDPOINT, AllowOnly(host_a_)));
    EXPECT_EQ(std::vector<HostInfo>{host_a_}, plugin_service_->GetFilteredHosts());

    EXPECT_FALSE(TestCustomEndpointMonitor::PublishHostFilter(TEST_ENDPOINT, AllowOnly(host_a_)));

    EXPECT_TRUE(TestCustomEndpointMonitor::PublishHostFilter(TEST_ENDPOINT, AllowOnly(host_b_)));
    EXPECT_EQ(std::vector<HostInfo>{host_b_}, plugin_service_->GetFilteredHosts());
}

// The published filter expires once no connection has read it for a while. The next refresh publishes it
// again even though the custom endpoint did not change, otherwise failover could select any host.
TEST_F(CustomEndpointMonitorTest, PublishHostFilter_RepublishesUnchangedFilter) {
    TestCustomEndpointMonitor::PublishHostFilter(TEST_ENDPOINT, AllowOnly(host_a_));

    // Stands in for the expired entry, an absent filter and an empty one both allow every host
    PluginService::SetEndpointHostFilter(TEST_ENDPOINT, {});
    EXPECT_EQ(all_hosts_, plugin_service_->GetFilteredHosts());

    EXPECT_FALSE(TestCustomEndpointMonitor::PublishHostFilter(TEST_ENDPOINT, AllowOnly(host_a_)));
    EXPECT_EQ(std::vector<HostInfo>{host_a_}, plugin_service_->GetFilteredHosts());
}
