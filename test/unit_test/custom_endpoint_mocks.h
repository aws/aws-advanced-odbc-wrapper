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

#ifndef CUSTOM_ENDPOINT_MOCKS_H_
#define CUSTOM_ENDPOINT_MOCKS_H_

#include <aws/rds/RDSClient.h>

#include <atomic>
#include <chrono>
#include <stdexcept>

#include "gmock/gmock.h"

#include "../../driver/plugin/custom_endpoint/custom_endpoint_monitor.h"

class MockCustomEndpointMonitor : public CustomEndpointMonitor {
public:
    MockCustomEndpointMonitor() : CustomEndpointMonitor(false) {};

    MOCK_METHOD(bool, HasInfo, (), ());
    MOCK_METHOD(void, Run, (), ());
};

class DelayTestCustomEndpointMonitor : public CustomEndpointMonitor {
public:
    // Starts in running state to test for delay.
    explicit DelayTestCustomEndpointMonitor(bool is_running) : CustomEndpointMonitor(is_running) {}
    using CustomEndpointMonitor::DelayMonitorThread;
    using CustomEndpointMonitor::Stop;
};

// Every MonitorLoop() call throws, so Run() keeps waiting out the refresh rate before retrying.
class ThrowingCustomEndpointMonitor : public CustomEndpointMonitor {
public:
    explicit ThrowingCustomEndpointMonitor(std::chrono::milliseconds refresh_rate_ms)
        : CustomEndpointMonitor(true, refresh_rate_ms) {}
    using CustomEndpointMonitor::Stop;

    void MonitorLoop() override {
        ++attempts;
        throw std::runtime_error("MonitorLoop failed");
    }

    std::atomic<int> attempts{0};
};

#endif // CUSTOM_ENDPOINT_MOCKS_H_
