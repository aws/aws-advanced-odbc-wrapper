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

#ifndef BASE_HANDLE_GUARD_H_
#define BASE_HANDLE_GUARD_H_

#include "windows_headers.h"

#include <sql.h>

#include <functional>
#include <mutex>
#include <utility>
#include <vector>

#include "thread_guard.h"

class BaseHandleGuard;

// STMT::wrapped_stmt: reads as an SQLHSTMT, written only through BaseHandleGuard (SQLCancel reads it from another
// thread), so a plain assignment such as `stmt->wrapped_stmt = nullptr` doesn't compile.
class WrappedStmt {
public:
    WrappedStmt() = default;
    // A copy is a read: RdsLibLoader::CallFunctionChecked takes its arguments by value.
    WrappedStmt(const WrappedStmt&) = default;
    WrappedStmt& operator=(const WrappedStmt&) = delete;
    WrappedStmt& operator=(SQLHSTMT) = delete;
    ~WrappedStmt() = default;

    // Implicit, so that reads stay `stmt->wrapped_stmt` wherever an SQLHSTMT is taken.
    operator SQLHSTMT() const { return handle_; }  // NOLINT(google-explicit-constructor,misc-explicit-constructor)

    [[nodiscard]] SQLHSTMT Get() const { return handle_; }

private:
    friend class BaseHandleGuard;

    SQLHSTMT handle_ = SQL_NULL_HSTMT;
};

// The base handles of one connection (DBC::base_handles) against an SQLCancel from another thread.
// - STMT::wrapped_stmt is stored, nulled and pinned only through this. The mutex is a leaf lock, never held across a
//   base driver call.
// - A teardown the driver makes during a call (failover, a read/write splitting switch, a reconnect: a statement's
//   free, the base disconnect, the base connection's free) that comes while a cancel is pinned in the base driver runs
//   when the last pin ends, in arrival order, instead of waiting for a call that can block.
class BaseHandleGuard {
public:
    using Teardown = std::function<void()>;

    // Pins the statement's base handle for one base call; null, and nothing pinned, if it has none. The last pin to end
    // runs the teardowns handed over meanwhile.
    class PinnedStatement {
    public:
        PinnedStatement(BaseHandleGuard& guard, const WrappedStmt& wrapped_stmt)
            : guard_(guard), handle_(guard.Pin(wrapped_stmt)) {}

        ~PinnedStatement() {
            if (handle_ != SQL_NULL_HSTMT) {
                guard_.Unpin();
            }
        }

        PinnedStatement(const PinnedStatement&) = delete;
        PinnedStatement(PinnedStatement&&) = delete;
        PinnedStatement& operator=(const PinnedStatement&) = delete;
        PinnedStatement& operator=(PinnedStatement&&) = delete;

        [[nodiscard]] SQLHSTMT Handle() const { return handle_; }

    private:
        BaseHandleGuard& guard_;
        const SQLHSTMT handle_;
    };

    BaseHandleGuard() = default;
    BaseHandleGuard(const BaseHandleGuard&) = delete;
    BaseHandleGuard(BaseHandleGuard&&) = delete;
    BaseHandleGuard& operator=(const BaseHandleGuard&) = delete;
    BaseHandleGuard& operator=(BaseHandleGuard&&) = delete;
    ~BaseHandleGuard() = default;

    // Stores a statement's base handle.
    void Store(WrappedStmt& wrapped_stmt, SQLHSTMT handle) {
        const std::lock_guard<std::mutex> lock(mutex_);
        wrapped_stmt.handle_ = handle;
    }

    // Nulls a statement's base handle and returns it; the caller frees it with RunOrDefer.
    [[nodiscard]] SQLHSTMT Detach(WrappedStmt& wrapped_stmt) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const SQLHSTMT handle = wrapped_stmt.handle_;
        wrapped_stmt.handle_ = SQL_NULL_HSTMT;
        return handle;
    }

    // Runs a teardown of handles already detached (Detach, or the connection's base handle taken out of the DBC):
    // now, or when the last pinned call ends.
    void RunOrDefer(Teardown teardown) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (pins_ > 0 || running_deferred_) {
                deferred_.push_back(std::move(teardown));
                return;
            }
        }
        teardown();
    }

    // Whether a base driver call is pinned, or handed-over teardowns run: a teardown now would be handed over. Once
    // none of the connection's statements has a base handle, nothing can pin it, so false stays false.
    [[nodiscard]] bool Busy() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return pins_ > 0 || running_deferred_;
    }

private:
    SQLHSTMT Pin(const WrappedStmt& wrapped_stmt) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (wrapped_stmt.handle_ != SQL_NULL_HSTMT) {
            ++pins_;
        }
        return wrapped_stmt.handle_;
    }

    // The last pin runs the handed-over teardowns, and those handed over while they run, unless a new pin came. One that
    // throws is logged, and the rest still run.
    void Unpin() {
        std::vector<Teardown> teardowns;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (--pins_ > 0 || running_deferred_ || deferred_.empty()) {
                return;
            }
            running_deferred_ = true;
            teardowns.swap(deferred_);
        }
        while (!teardowns.empty()) {
            for (const Teardown& teardown : teardowns) {
                RunGuarded("Base handle teardown", teardown);
            }
            teardowns.clear();
            const std::lock_guard<std::mutex> lock(mutex_);
            if (pins_ > 0 || deferred_.empty()) {
                running_deferred_ = false;
            } else {
                teardowns.swap(deferred_);
            }
        }
    }

    mutable std::mutex mutex_;
    int pins_ = 0;                     // the base driver calls that use the connection's handles
    std::vector<Teardown> deferred_;   // run when pins_ is back to 0
    bool running_deferred_ = false;    // an Unpin() runs handed-over teardowns
};

#endif // BASE_HANDLE_GUARD_H_
