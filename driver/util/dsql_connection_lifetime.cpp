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

#include "dsql_connection_lifetime.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "connection_string_keys.h"
#include "logger_wrapper.h"
#include "number_utils.h"

DsqlConnectionLifetime::DsqlConnectionLifetime(SteadyClock steady_clock, SystemClock system_clock)
    : steady_clock_(steady_clock ? std::move(steady_clock) : SteadyClock([] { return std::chrono::steady_clock::now(); })),
      system_clock_(system_clock ? std::move(system_clock) : SystemClock([] { return std::chrono::system_clock::now(); }))
{
}

std::optional<std::chrono::seconds> DsqlConnectionLifetime::ParseMaxLifetime(
    const std::map<std::string, std::string>& conn_attr, std::string& error)
{
    const auto it = conn_attr.find(KEY_MAX_CONNECTION_LIFETIME);
    // A blank value (any ASCII whitespace) is the same as unset.
    if (it == conn_attr.end() || it->second.find_first_not_of(" \t\r\n\v\f") == std::string::npos) {
        return DEFAULT_MAX_LIFETIME;
    }
    const std::optional<int> seconds = NumberUtils::ParseInt(it->second);
    if (seconds.has_value()
        && (seconds.value() == 0
            || (seconds.value() >= MIN_MAX_LIFETIME.count() && seconds.value() <= LARGEST_MAX_LIFETIME.count()))) {
        return std::chrono::seconds(seconds.value());
    }
    error = std::string(KEY_MAX_CONNECTION_LIFETIME) + "=" + it->second + " (use 0 for off, or an integer from "
            + std::to_string(MIN_MAX_LIFETIME.count()) + " to " + std::to_string(LARGEST_MAX_LIFETIME.count()) + ")";
    return std::nullopt;
}

bool DsqlConnectionLifetime::IsSet(const std::map<std::string, std::string>& conn_attr)
{
    const auto it = conn_attr.find(KEY_MAX_CONNECTION_LIFETIME);
    return it != conn_attr.end() && NumberUtils::ParseInt(it->second).value_or(0) != 0;
}

DsqlConnectionLifetime::Instant DsqlConnectionLifetime::Now() const
{
    return {.steady = steady_clock_(), .system = system_clock_()};
}

void DsqlConnectionLifetime::Start(Instant started_at, std::chrono::seconds max_lifetime)
{
    started_at_ = started_at;
    max_lifetime_ = max_lifetime;
    retirement_logged_ = false;
}

bool DsqlConnectionLifetime::IsRetired()
{
    if (!started_at_.has_value() || max_lifetime_.count() == 0) {
        return false;
    }
    // A system time set back gives a smaller (or negative) system age: the steady one wins.
    const std::chrono::steady_clock::duration age = std::max(
        steady_clock_() - started_at_->steady,
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(system_clock_() - started_at_->system));
    if (age < max_lifetime_) {
        return false;
    }
    if (!retirement_logged_) {
        retirement_logged_ = true;
        LOG(INFO) << "[DSQL] Retiring the connection after "
                  << std::chrono::duration_cast<std::chrono::seconds>(age).count() << " seconds ("
                  << KEY_MAX_CONNECTION_LIFETIME << "=" << max_lifetime_.count()
                  << "): SQL_ATTR_CONNECTION_DEAD now reports it dead, so a connection pool replaces it.";
    }
    return true;
}
