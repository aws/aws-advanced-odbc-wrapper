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

#ifndef CUSTOM_ENDPOINT_MONITOR_H_
#define CUSTOM_ENDPOINT_MONITOR_H_

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>

#include "../../util/plugin_service.h"
#include "../../util/sliding_cache_map.h"

class CustomEndpointMonitor {
public:
    CustomEndpointMonitor(
        const std::string& endpoint,
        std::string region,
        std::string profile,
        std::chrono::milliseconds refresh_rate_ms,
        std::chrono::milliseconds max_refresh_rate_ms,
        int exponential_backoff_rate);
    ~CustomEndpointMonitor();

    virtual void Run();
    virtual void MonitorLoop();
    virtual bool HasInfo();

protected:
    // For unit testing & mocks. Does not initialize the AWS SDK or start the monitoring thread.
    // Tests can change the initial running status by passing in true or false, and set the refresh rate
    // Run() waits before retrying a failed MonitorLoop().
    explicit CustomEndpointMonitor(bool is_running, std::chrono::milliseconds refresh_rate_ms = std::chrono::milliseconds(0))
        : sdk_initialized_(false), refresh_rate_ms_(refresh_rate_ms) {
        if (!is_running) {
            stop_source_.request_stop();
        }
    }

    // Requests the monitor to stop and wakes the thread waiting in DelayMonitorThread.
    void Stop();

    // Waits up to `duration`, returning early once the monitor is stopped.
    void DelayMonitorThread(std::chrono::nanoseconds duration);

    // Publishes the endpoint's host filter to its connections, and returns whether it differs
    // from the filter of the previous refresh
    static bool PublishHostFilter(const std::string& endpoint, const HostFilter& filter);

private:
    void IncreaseDelay();
    void DecreaseDelay();

    static SlidingCacheMap<std::string, HostFilter> endpoint_cache_;

    std::stop_source stop_source_;
    std::mutex stop_mutex_;
    std::condition_variable_any stop_cv_;
    bool sdk_initialized_ = true;

    std::string endpoint_;
    std::string endpoint_identifier_;
    std::string region_;
    std::string profile_;

    std::chrono::milliseconds refresh_rate_ms_;
    std::chrono::milliseconds min_refresh_rate_ms_;
    std::chrono::milliseconds max_refresh_rate_ms_;
    int exponential_backoff_rate_;

    const std::chrono::minutes UNAUTHORIZED_SLEEP_DIR = std::chrono::minutes(5);

    // Declared last so it is joined first, before the members it uses are destroyed.
    std::jthread monitoring_thread_;
};

#endif // CUSTOM_ENDPOINT_MONITOR_H_
