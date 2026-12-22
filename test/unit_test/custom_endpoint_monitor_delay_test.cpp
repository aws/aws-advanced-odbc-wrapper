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
#include <thread>

#include "custom_endpoint_mocks.h"

namespace {
    // Long delay time that can occur after 401/403 response.
    constexpr auto LONG_DELAY = std::chrono::minutes(5);

    // Short delay used to verify tests finish quickly.
    constexpr auto SHORT_DELAY = std::chrono::seconds(1);

    // Default custom endpoint monitor refresh rate.
    constexpr auto DEFAULT_REFRESH_RATE = std::chrono::seconds(30);
}

class CustomEndpointMonitorDelayTest : public testing::Test {
protected:
    DelayTestCustomEndpointMonitor monitor_{true};
};

TEST_F(CustomEndpointMonitorDelayTest, WakesOnLongDelay) {
    std::thread waiter([&] { monitor_.DelayMonitorThread(LONG_DELAY);});

    // Short sleep to allow monitoring thread to start first.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto start = std::chrono::steady_clock::now();
    monitor_.Stop();
    waiter.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, SHORT_DELAY);
}

TEST_F(CustomEndpointMonitorDelayTest, WaitsFullDurationWithNoStop) {
    const auto start = std::chrono::steady_clock::now();
    monitor_.DelayMonitorThread(SHORT_DELAY);
    EXPECT_GE(std::chrono::steady_clock::now() - start, SHORT_DELAY);
}

TEST_F(CustomEndpointMonitorDelayTest, DelayReturnsImmediatelyAfterStop) {
    monitor_.Stop();
    const auto start = std::chrono::steady_clock::now();
    monitor_.DelayMonitorThread(SHORT_DELAY);
    EXPECT_LT(std::chrono::steady_clock::now() - start, SHORT_DELAY);
}

TEST_F(CustomEndpointMonitorDelayTest, ZeroDurationReturnsImmediately) {
    const auto start = std::chrono::steady_clock::now();
    monitor_.DelayMonitorThread(std::chrono::milliseconds(0));
    EXPECT_LT(std::chrono::steady_clock::now() - start, SHORT_DELAY);
}

// Run() waits out the refresh rate before retrying a MonitorLoop() that threw. Closing the monitor's last
// connection stops and joins the monitor, so that wait must end on Stop() instead of after the refresh rate.
TEST(CustomEndpointMonitorRetryTest, StopWakesRetryWaitAfterMonitorLoopThrows) {
    ThrowingCustomEndpointMonitor monitor(DEFAULT_REFRESH_RATE);
    std::thread runner([&] { monitor.Run(); });

    // Wait for the first MonitorLoop() to throw, then give Run() time to start waiting.
    const auto deadline = std::chrono::steady_clock::now() + SHORT_DELAY;
    while (monitor.attempts.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto start = std::chrono::steady_clock::now();
    monitor.Stop();
    runner.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, SHORT_DELAY);
    EXPECT_EQ(1, monitor.attempts.load());
}
