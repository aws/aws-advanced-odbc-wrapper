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

#ifndef CONNECTION_LIFETIME_TRACKER_H_
#define CONNECTION_LIFETIME_TRACKER_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>

// How old each physical (base driver) connection is, and whether it has reached a maximum lifetime. A connection is
// identified by its base driver connection handle, so its age follows it when a plugin moves it from one wrapper
// handle to another. Thread safe.
class ConnectionLifetimeTracker {
public:
    using SteadyClock = std::function<std::chrono::steady_clock::time_point()>;
    using SystemClock = std::function<std::chrono::system_clock::time_point()>;

    // A moment on both clocks. On some platforms the steady clock stops while the machine sleeps, and the server's
    // clock doesn't; the system clock counts the sleep but jumps when the time is set. The age is the larger of the
    // two, so either clock can only make a connection older (retired early), never younger.
    struct Instant {
        std::chrono::steady_clock::time_point steady;
        std::chrono::system_clock::time_point system;
    };

    // Connections tracked before the least recently used one is dropped. A handle the base driver freed is never
    // looked up again, so it is the one that goes.
    static constexpr std::size_t MAX_TRACKED_CONNECTIONS = 64;

    // Both real clocks, unless a test passes its own.
    explicit ConnectionLifetimeTracker(std::chrono::milliseconds max_lifetime, SteadyClock steady_clock = nullptr,
                                       SystemClock system_clock = nullptr);

    [[nodiscard]] Instant Now() const;
    [[nodiscard]] std::chrono::milliseconds GetMaxLifetime() const;

    // A connect that began at opened_at produced this connection. Replaces what was kept for the same handle, which
    // the base driver may reuse for a new connection.
    void Start(const void* connection, Instant opened_at);

    // True once the connection is at least the maximum lifetime old. A connection seen for the first time, one opened
    // without going through Start, starts now.
    bool IsExpired(const void* connection);

    // How old the connection is, zero when it isn't tracked.
    [[nodiscard]] std::chrono::milliseconds GetAge(const void* connection) const;

    [[nodiscard]] bool IsTracked(const void* connection) const;
    [[nodiscard]] std::size_t Size() const;
    void Forget(const void* connection);
    void Clear();

private:
    struct Entry {
        Instant opened_at;
        std::uint64_t last_used = 0;
    };

    [[nodiscard]] std::chrono::steady_clock::duration AgeOf(const Instant& opened_at) const;
    // Makes room for one more connection, never dropping keep.
    void EvictIfFull(const void* keep);

    SteadyClock steady_clock_;
    SystemClock system_clock_;
    std::chrono::milliseconds max_lifetime_;

    mutable std::mutex lock_;
    std::unordered_map<const void*, Entry> connections_;
    std::uint64_t use_count_ = 0;
};

#endif // CONNECTION_LIFETIME_TRACKER_H_
