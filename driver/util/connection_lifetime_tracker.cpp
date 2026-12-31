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

#include "connection_lifetime_tracker.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <utility>

ConnectionLifetimeTracker::ConnectionLifetimeTracker(std::chrono::milliseconds max_lifetime, SteadyClock steady_clock,
                                                     SystemClock system_clock)
    : steady_clock_(steady_clock ? std::move(steady_clock) : SteadyClock([] { return std::chrono::steady_clock::now(); })),
      system_clock_(system_clock ? std::move(system_clock) : SystemClock([] { return std::chrono::system_clock::now(); })),
      max_lifetime_(max_lifetime)
{
}

ConnectionLifetimeTracker::Instant ConnectionLifetimeTracker::Now() const
{
    return {.steady = steady_clock_(), .system = system_clock_()};
}

std::chrono::milliseconds ConnectionLifetimeTracker::GetMaxLifetime() const
{
    return max_lifetime_;
}

void ConnectionLifetimeTracker::Start(const void* connection, Instant opened_at)
{
    if (connection == nullptr) {
        return;
    }
    const std::lock_guard<std::mutex> lock_guard(lock_);
    EvictIfFull(connection);
    connections_.insert_or_assign(connection, Entry{.opened_at = opened_at, .last_used = ++use_count_});
}

bool ConnectionLifetimeTracker::IsExpired(const void* connection)
{
    if (connection == nullptr) {
        return false;
    }
    const std::lock_guard<std::mutex> lock_guard(lock_);
    const auto it = connections_.find(connection);
    if (it == connections_.end()) {
        EvictIfFull(connection);
        connections_.insert_or_assign(connection, Entry{.opened_at = Now(), .last_used = ++use_count_});
        return false;
    }
    it->second.last_used = ++use_count_;
    return AgeOf(it->second.opened_at) >= max_lifetime_;
}

std::chrono::milliseconds ConnectionLifetimeTracker::GetAge(const void* connection) const
{
    const std::lock_guard<std::mutex> lock_guard(lock_);
    const auto it = connections_.find(connection);
    if (it == connections_.end()) {
        return std::chrono::milliseconds(0);
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(AgeOf(it->second.opened_at));
}

bool ConnectionLifetimeTracker::IsTracked(const void* connection) const
{
    const std::lock_guard<std::mutex> lock_guard(lock_);
    return connections_.contains(connection);
}

std::size_t ConnectionLifetimeTracker::Size() const
{
    const std::lock_guard<std::mutex> lock_guard(lock_);
    return connections_.size();
}

void ConnectionLifetimeTracker::Forget(const void* connection)
{
    const std::lock_guard<std::mutex> lock_guard(lock_);
    connections_.erase(connection);
}

void ConnectionLifetimeTracker::Clear()
{
    const std::lock_guard<std::mutex> lock_guard(lock_);
    connections_.clear();
}

std::chrono::steady_clock::duration ConnectionLifetimeTracker::AgeOf(const Instant& opened_at) const
{
    // A system time set back gives a smaller (or negative) system age: the steady one wins.
    return std::max(steady_clock_() - opened_at.steady,
                    std::chrono::duration_cast<std::chrono::steady_clock::duration>(system_clock_() - opened_at.system));
}

void ConnectionLifetimeTracker::EvictIfFull(const void* keep)
{
    if (connections_.size() < MAX_TRACKED_CONNECTIONS || connections_.contains(keep)) {
        return;
    }
    const auto oldest = std::ranges::min_element(connections_, {}, [](const auto& entry) {
        return entry.second.last_used;
    });
    connections_.erase(oldest);
}
