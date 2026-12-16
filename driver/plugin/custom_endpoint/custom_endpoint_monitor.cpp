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

#include "custom_endpoint_monitor.h"

#include <aws/core/auth/AWSCredentialsProviderChain.h>
#include <aws/core/client/ClientConfiguration.h>
#include <aws/rds/RDSClient.h>
#include <aws/rds/RDSErrors.h>
#include <aws/rds/model/DBClusterEndpoint.h>
#include <aws/rds/model/DescribeDBClusterEndpointsRequest.h>

#include "../../util/aws_sdk_helper.h"
#include "../../util/logger_wrapper.h"
#include "../../util/rds_utils.h"
#include "../../util/thread_guard.h"

#include <chrono>
#include <optional>

SlidingCacheMap<std::string, HostFilter> CustomEndpointMonitor::endpoint_cache_;

CustomEndpointMonitor::CustomEndpointMonitor(
    const std::string& endpoint,
    std::string region,
    std::string profile,
    std::chrono::milliseconds refresh_rate_ms,
    std::chrono::milliseconds max_refresh_rate_ms,
    int exponential_backoff_rate)
    : endpoint_{ endpoint },
      endpoint_identifier_{ RdsUtils::GetRdsClusterId(endpoint) },
      region_{ std::move(region) },
      profile_{ std::move(profile) },
      refresh_rate_ms_{ refresh_rate_ms },
      min_refresh_rate_ms_{ refresh_rate_ms },
      max_refresh_rate_ms_{ max_refresh_rate_ms },
      exponential_backoff_rate_{ exponential_backoff_rate }
{
    if (max_refresh_rate_ms_ < refresh_rate_ms_) {
        LOG(WARNING) << "Custom endpoint max refresh rate of " 
                     << max_refresh_rate_ms_.count() << "ms is below the refresh rate of " 
                     << refresh_rate_ms_.count() << "ms. Using refresh rate of " 
                     << refresh_rate_ms_.count() << "ms instead.";
        max_refresh_rate_ms_ = refresh_rate_ms_;
    }
    AwsSdkHelper::Init();
    is_running_.store(true);
    this->monitoring_thread_ = std::make_shared<std::thread>(&CustomEndpointMonitor::Run, this);
}

CustomEndpointMonitor::~CustomEndpointMonitor() {
    Stop();
    if (monitoring_thread_ && monitoring_thread_->joinable()) {
        monitoring_thread_->join();
    }
    monitoring_thread_ = nullptr;
    if (sdk_initialized_) {
        AwsSdkHelper::Shutdown();
    }
}

void CustomEndpointMonitor::Run() {
    // An error must not permanently end endpoint monitoring; rebuild the client and retry after a delay.
    while (is_running_.load()) {
        if (RunGuarded("Custom Endpoint Monitor", [this] { this->MonitorLoop(); })) {
            break;
        }
        std::this_thread::sleep_for(refresh_rate_ms_);
    }
    is_running_.store(false);
}

void CustomEndpointMonitor::MonitorLoop() {
    {
        Aws::RDS::RDSClientConfiguration client_config;
        if (!region_.empty()) {
            client_config.region = region_;
        }
        Aws::Auth::AWSCredentials credentials;
        if (profile_.empty()) {
            credentials = Aws::Auth::DefaultAWSCredentialsProviderChain().GetAWSCredentials();
        } else {
            // Resolve credentials for profile from static access keys, AWS IAM Identity Center (SSO),
            // assume-role (source_profile/role_arn), and credential_process.
            Aws::Client::ClientConfiguration::CredentialProviderConfiguration credential_config;
            credential_config.profile = profile_;
            credentials = Aws::Auth::DefaultAWSCredentialsProviderChain(credential_config).GetAWSCredentials();
        }
        const Aws::RDS::RDSClient rds_client(
            credentials,
            client_config
        );

        Aws::RDS::Model::DescribeDBClusterEndpointsRequest request;
        request.SetDBClusterEndpointIdentifier(this->endpoint_identifier_);

        while (is_running_.load()) {
            const std::chrono::time_point start = std::chrono::steady_clock::now();
            const auto response = rds_client.DescribeDBClusterEndpoints(request);
            if (response.IsSuccess()) {
                const auto custom_endpoints = response.GetResult().GetDBClusterEndpoints();
                if (custom_endpoints.size() != 1) {
                    LOG(WARNING)  << "Unexpected number of custom endpoints with endpoint identifier " << endpoint_identifier_
                        << " in region " << region_ << ". Expected 1 custom endpoint, but found " << custom_endpoints.size();
                    DelayMonitorThread(refresh_rate_ms_);
                    continue;
                }
                const auto& endpoint_info = custom_endpoints.front();
                HostFilter filter;
                // Both static and excluded flag can be set to true
                // at the same time despite only able to set one group
                if (endpoint_info.StaticMembersHasBeenSet()) {
                    for (const auto& host : endpoint_info.GetStaticMembers()) {
                        filter.allowed_host_ids.insert(host);
                    }
                }
                if (endpoint_info.ExcludedMembersHasBeenSet()) {
                    for (const auto& host : endpoint_info.GetExcludedMembers()) {
                        filter.blocked_host_ids.insert(host);
                    }
                }
                filter.endpoint_type = endpoint_info.GetEndpointType();

                if (PublishHostFilter(endpoint_, filter)) {
                    DecreaseDelay();
                }
            } else {
                const Aws::RDS::RDSError& err = response.GetError();
                LOG(ERROR) << "Custom Endpoint Monitor encountered error with RDS Client Describe DB Endpoints: " << err.GetMessage();
                if (err.ShouldThrottle()) {
                    IncreaseDelay();
                } else if (const auto& http_code = err.GetResponseCode();
                    http_code == Aws::Http::HttpResponseCode::UNAUTHORIZED
                    || http_code == Aws::Http::HttpResponseCode::FORBIDDEN)
                {
                    refresh_rate_ms_ = UNAUTHORIZED_SLEEP_DIR;
                }
            }

            const auto elapsed_time = std::chrono::steady_clock::now() - start;
            const auto sleep_dir = (refresh_rate_ms_ - elapsed_time).count() > 0 ?
                (refresh_rate_ms_ - elapsed_time).count() : 0;
            DelayMonitorThread(std::chrono::nanoseconds(sleep_dir));
        }
    }
}

void CustomEndpointMonitor::Stop() {
    is_running_.store(false);

    // Wake the monitor thread if it is waiting out its refresh interval
    {
        const std::lock_guard<std::mutex> lock(stop_mutex_);
    }
    stop_cv_.notify_all();
}

void CustomEndpointMonitor::DelayMonitorThread(const std::chrono::nanoseconds duration) {
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + duration;
    std::unique_lock<std::mutex> lock(stop_mutex_);
    while (is_running_.load()) {
        const std::chrono::steady_clock::time_point curr_time = std::chrono::steady_clock::now();
        if (curr_time >= end) {
            break;
        }
        stop_cv_.wait_for(lock, STOP_WAIT_MS);
    }
}

bool CustomEndpointMonitor::PublishHostFilter(const std::string& endpoint, const HostFilter& filter) {
    // Published on every refresh, not only when the filter changes: the published filter expires once no
    // connection has read it for a while, for example while no failover selects a host, and an unchanged
    // filter would not be published again. Published under the endpoint, so connections opened later or
    // after the one that created this monitor closes still receive it.
    PluginService::SetEndpointHostFilter(endpoint, filter);

    // Keyed by the full endpoint, the identifier alone is only unique within a cluster
    if (endpoint_cache_.Get(endpoint) == filter) {
        return false;
    }
    LOG(INFO) << "Detected change in custom endpoint info for " << endpoint;
    endpoint_cache_.Put(endpoint, filter);
    return true;
}

bool CustomEndpointMonitor::HasInfo() {
    return endpoint_cache_.Get(endpoint_).has_value();
}

void CustomEndpointMonitor::IncreaseDelay() {
    const std::chrono::milliseconds updated_rate = refresh_rate_ms_ * exponential_backoff_rate_;
    if (updated_rate < max_refresh_rate_ms_) {
        refresh_rate_ms_ = updated_rate;
    }
}

void CustomEndpointMonitor::DecreaseDelay() {
    const std::chrono::milliseconds updated_rate = refresh_rate_ms_ / exponential_backoff_rate_;
    if (updated_rate > min_refresh_rate_ms_) {
        // Clamp back to max refresh rate after unauthorized refresh rate was hit
        refresh_rate_ms_ = updated_rate > max_refresh_rate_ms_ ? max_refresh_rate_ms_ : updated_rate;
    }
}
