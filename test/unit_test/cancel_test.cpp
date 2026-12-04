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

// SQLCancel from another thread while a statement runs, over a fake base driver, with real threads. Every
// cross-thread wait is bounded, so a regression fails instead of hanging.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../driver/util/windows_headers.h"

#include "common_mock_objects.h"

#include "../../driver/dialect/dialect_aurora_postgres.h"
#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/plugin/read_write_splitting/read_write_splitting_plugin.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"

using testing::NiceMock;
using testing::Return;

namespace {
    // The fakes' bound on a blocked call, and the most a test waits for a thread.
    constexpr std::chrono::seconds SAFETY_TIMEOUT(5);
    // What a call that doesn't wait for another one takes, with room for a slow machine.
    constexpr std::chrono::seconds PROMPT(1);

    // The base driver; its handles are ids it never reuses. The next blocked_execs executes wait until SQLCancel on
    // their handle or ReleaseTheExec(); a canceled one returns SQL_ERROR. With block_cancel, SQLCancel stays inside
    // until ReleaseTheCancel(): a PQcancel that can't connect.
    struct FakeBaseDriver {
        std::mutex mutex;
        std::condition_variable cv;
        std::set<std::uintptr_t> live_stmts;
        std::vector<std::string> calls;  // the frees, the disconnects and the cancels' ends, in order
        std::uintptr_t next_handle = 0x1000;
        int blocked_execs = 0;
        SQLHSTMT executing = SQL_NULL_HSTMT;
        bool exec_canceled = false;
        bool exec_released = false;
        bool block_cancel = false;
        bool cancel_released = false;
        std::function<void()> on_driver_connect;
        int execs = 0;
        int cancels = 0;
    };
    std::unique_ptr<FakeBaseDriver> base_driver;

    std::uintptr_t Id(SQLHANDLE handle) {
        return reinterpret_cast<std::uintptr_t>(handle);
    }

    SQLRETURN FakeAllocHandle(SQLSMALLINT type, SQLHANDLE /*input*/, SQLHANDLE* output) {
        const std::lock_guard<std::mutex> lock(base_driver->mutex);
        const std::uintptr_t handle = base_driver->next_handle++;
        if (type == SQL_HANDLE_STMT) {
            base_driver->live_stmts.insert(handle);
        }
        *output = reinterpret_cast<SQLHANDLE>(handle);
        return SQL_SUCCESS;
    }

    SQLRETURN FakeFreeHandle(SQLSMALLINT type, SQLHANDLE handle) {
        const std::lock_guard<std::mutex> lock(base_driver->mutex);
        if (type == SQL_HANDLE_STMT) {
            base_driver->live_stmts.erase(Id(handle));
            base_driver->calls.emplace_back("FreeHandle(STMT)");
        } else if (type == SQL_HANDLE_DBC) {
            base_driver->calls.emplace_back("FreeHandle(DBC)");
        }
        return SQL_SUCCESS;
    }

    SQLRETURN FakeDisconnect(SQLHDBC /*dbc*/) {
        const std::lock_guard<std::mutex> lock(base_driver->mutex);
        base_driver->calls.emplace_back("Disconnect");
        return SQL_SUCCESS;
    }

    SQLRETURN FakeDriverConnect(SQLHDBC /*dbc*/, SQLHWND /*window*/, SQLTCHAR* /*in*/, SQLSMALLINT /*in_length*/,
                                SQLTCHAR* /*out*/, SQLSMALLINT /*buffer_length*/, SQLSMALLINT* /*out_length*/,
                                SQLUSMALLINT /*completion*/) {
        if (base_driver->on_driver_connect) {
            base_driver->on_driver_connect();
        }
        return SQL_SUCCESS;
    }

    SQLRETURN FakeGetConnectAttr(SQLHDBC /*dbc*/, SQLINTEGER /*attribute*/, SQLPOINTER /*value*/,
                                 SQLINTEGER /*length*/, SQLINTEGER* /*out_length*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeExecute(SQLHSTMT stmt) {
        std::unique_lock<std::mutex> lock(base_driver->mutex);
        if (!base_driver->live_stmts.contains(Id(stmt))) {
            return SQL_INVALID_HANDLE;
        }
        ++base_driver->execs;
        if (base_driver->blocked_execs == 0) {
            return SQL_SUCCESS;
        }
        --base_driver->blocked_execs;
        base_driver->executing = stmt;
        base_driver->exec_canceled = false;
        base_driver->exec_released = false;
        base_driver->cv.notify_all();
        base_driver->cv.wait_for(lock, SAFETY_TIMEOUT,
            [] { return base_driver->exec_canceled || base_driver->exec_released; });
        base_driver->executing = SQL_NULL_HSTMT;
        return base_driver->exec_canceled ? SQL_ERROR : SQL_SUCCESS;
    }

    SQLRETURN FakeExecDirect(SQLHSTMT stmt, SQLTCHAR* /*text*/, SQLINTEGER /*length*/) {
        return FakeExecute(stmt);
    }

    SQLRETURN FakeCancel(SQLHSTMT stmt) {
        std::unique_lock<std::mutex> lock(base_driver->mutex);
        if (!base_driver->live_stmts.contains(Id(stmt))) {
            return SQL_INVALID_HANDLE;
        }
        ++base_driver->cancels;
        if (base_driver->executing == stmt && !base_driver->block_cancel) {
            base_driver->exec_canceled = true;
        }
        base_driver->cv.notify_all();
        if (base_driver->block_cancel) {
            base_driver->cv.wait_for(lock, SAFETY_TIMEOUT, [] { return base_driver->cancel_released; });
        }
        base_driver->calls.emplace_back("Cancel");
        return SQL_SUCCESS;
    }

    // Waits, with a bound, until the fake base driver reaches a state.
    template <typename Check>
    bool WaitForTheBaseDriver(Check check) {
        std::unique_lock<std::mutex> lock(base_driver->mutex);
        return base_driver->cv.wait_for(lock, SAFETY_TIMEOUT, check);
    }

    bool WaitUntilTheBaseExecutes() {
        return WaitForTheBaseDriver([] { return base_driver->executing != SQL_NULL_HSTMT; });
    }

    void ReleaseTheExec() {
        const std::lock_guard<std::mutex> lock(base_driver->mutex);
        base_driver->exec_released = true;
        base_driver->cv.notify_all();
    }

    void ReleaseTheCancel() {
        const std::lock_guard<std::mutex> lock(base_driver->mutex);
        base_driver->cancel_released = true;
        base_driver->cv.notify_all();
    }

    std::vector<std::string> Calls() {
        const std::lock_guard<std::mutex> lock(base_driver->mutex);
        return base_driver->calls;
    }

    // Calls check until it returns true, or false after SAFETY_TIMEOUT.
    template <typename Check>
    bool SpinUntil(Check check) {
        const auto deadline = std::chrono::steady_clock::now() + SAFETY_TIMEOUT;
        while (!check()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::yield();
        }
        return true;
    }

    template <typename Function>
    RdsPlatform::FuncHandle AsFuncHandle(Function* function) {
        return reinterpret_cast<RdsPlatform::FuncHandle>(function);
    }

    class FakeBaseDriverLoader : public RdsLibLoader {
    public:
        RdsPlatform::FuncHandle GetFunction(const std::string& name) override {
            if (name == RdsFuncNames::AllocHandle) {
                return AsFuncHandle(&FakeAllocHandle);
            }
            if (name == RdsFuncNames::FreeHandle) {
                return AsFuncHandle(&FakeFreeHandle);
            }
            if (name == RdsFuncNames::Disconnect) {
                return AsFuncHandle(&FakeDisconnect);
            }
            if (name == RdsFuncNames::ExecDirect) {
                return AsFuncHandle(&FakeExecDirect);
            }
            if (name == RdsFuncNames::Execute) {
                return AsFuncHandle(&FakeExecute);
            }
            if (name == RdsFuncNames::DriverConnect) {
                return AsFuncHandle(&FakeDriverConnect);
            }
            if (name == RdsFuncNames::GetConnectAttr) {
                return AsFuncHandle(&FakeGetConnectAttr);
            }
            if (name == RdsFuncNames::Cancel) {
                return AsFuncHandle(&FakeCancel);
            }
            return nullptr;
        }
    };

    // Holds the call in the wrapper, before the next plugin, until Release(): as a plugin that waits does.
    class HoldingPlugin : public BasePlugin {
    public:
        HoldingPlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin) : BasePlugin(dbc, std::move(next_plugin)) {}

        SQLRETURN Execute(SQLHSTMT StatementHandle, SQLTCHAR* StatementText, SQLINTEGER TextLength) override {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ++calls_;
                holding_ = true;
                cv_.notify_all();
                cv_.wait_for(lock, SAFETY_TIMEOUT, [this] { return released_; });
                holding_ = false;
            }
            return ExecuteNext(StatementHandle, StatementText, TextLength);
        }

        bool WaitUntilHolding() {
            std::unique_lock<std::mutex> lock(mutex_);
            return cv_.wait_for(lock, SAFETY_TIMEOUT, [this] { return holding_; });
        }

        // Lets the held call, and every later one, go on.
        void Release() {
            const std::lock_guard<std::mutex> lock(mutex_);
            released_ = true;
            cv_.notify_all();
        }

        int Calls() {
            const std::lock_guard<std::mutex> lock(mutex_);
            return calls_;
        }

    private:
        std::mutex mutex_;
        std::condition_variable cv_;
        int calls_ = 0;
        bool holding_ = false;
        bool released_ = false;
    };

    constexpr int TEST_PORT = 5432;
    const HostInfo WRITER_HOST{"writer-host", TEST_PORT, UP, WRITER};
    const HostInfo READER_HOST{"reader-host", TEST_PORT, UP, READER};

    // The read/write splitting plugin, with its connection as the one the statement uses.
    class TestReadWriteSplittingPlugin : public ReadWriteSplittingPlugin {
    public:
        using ReadWriteSplittingPlugin::ReadWriteSplittingPlugin;
        void SetCurrentConnection(SQLHDBC conn) { this->current_connection_ = conn; }
    };
}  // namespace

// A cancel stops the call running when SQLCancel is called, not one waiting behind it (two threads can share a
// statement).
TEST(CancelStateTest, RequestCancelsOnlyTheRunningCall) {
    CancelState state;
    std::optional<CancelState::Scope> running(std::in_place, state);
    EXPECT_FALSE(running->Enter());
    std::optional<CancelState::Scope> waiting(std::in_place, state);
    EXPECT_EQ(CancelState::Target::WRAPPER, state.Request());
    EXPECT_TRUE(state.IsCanceled());
    running.reset();
    EXPECT_FALSE(waiting->Enter());
    EXPECT_FALSE(state.IsCanceled());
}

// With no call running, the cancel is for the first call waiting to run (another statement's call holds the
// connection), not a call issued after SQLCancel, nor the other waiting ones.
TEST(CancelStateTest, RequestWithOnlyWaitingCallsCancelsTheFirstToRun) {
    CancelState state;
    std::optional<CancelState::Scope> waiting(std::in_place, state);
    std::optional<CancelState::Scope> other(std::in_place, state);
    EXPECT_EQ(CancelState::Target::WRAPPER, state.Request());
    std::optional<CancelState::Scope> later(std::in_place, state);
    EXPECT_FALSE(later->Enter());
    later.reset();
    EXPECT_TRUE(waiting->Enter());
    waiting.reset();
    EXPECT_FALSE(other->Enter());
}

// A teardown runs at once with no base driver call pinned, else when the last pin ends, also one that comes while
// handed-over ones run: one at a time, in the order they came, and not while a new pin is held.
TEST(BaseHandleGuardTest, TeardownsRunInOrderAfterTheLastPin) {
    BaseHandleGuard guard;
    int base_stmt = 0;
    WrappedStmt wrapped_stmt;
    guard.Store(wrapped_stmt, &base_stmt);
    std::vector<std::string> order;
    std::optional<BaseHandleGuard::PinnedStatement> late_cancel;
    guard.RunOrDefer([&order] { order.emplace_back("unpinned"); });
    {
        const BaseHandleGuard::PinnedStatement pinned(guard, wrapped_stmt);
        {
            const BaseHandleGuard::PinnedStatement other_cancel(guard, wrapped_stmt);
            guard.RunOrDefer([&] {
                order.emplace_back("free");
                EXPECT_TRUE(guard.Busy());
                guard.RunOrDefer([&order] { order.emplace_back("disconnect"); });
                late_cancel.emplace(guard, wrapped_stmt);
                order.emplace_back("free done");
            });
        }
        EXPECT_EQ(std::vector<std::string>{"unpinned"}, order);
    }
    EXPECT_EQ((std::vector<std::string>{"unpinned", "free", "free done"}), order);
    late_cancel.reset();
    EXPECT_EQ((std::vector<std::string>{"unpinned", "free", "free done", "disconnect"}), order);
}

// A handed-over teardown that throws is logged when the last pin ends; the ones after it still run.
TEST(BaseHandleGuardTest, ThrowingTeardownDoesNotStopTheOthers) {
    BaseHandleGuard guard;
    int base_stmt = 0;
    WrappedStmt wrapped_stmt;
    guard.Store(wrapped_stmt, &base_stmt);
    bool freed = false;
    {
        const BaseHandleGuard::PinnedStatement pinned(guard, wrapped_stmt);
        guard.RunOrDefer([] { throw std::runtime_error("base driver failure"); });
        guard.RunOrDefer([&freed] { freed = true; });
    }
    EXPECT_TRUE(freed);
    EXPECT_FALSE(guard.Busy());
}

// A connected statement over the fake base driver, with only the default plugin.
class CancelTest : public testing::Test {
protected:
    ENV env_;
    DBC dbc_{};
    STMT* stmt_ = nullptr;
    int base_env_ = 0;  // the base handles; only their addresses are used
    int base_dbc_ = 0;
    std::shared_ptr<OdbcHelper> odbc_helper_;
    std::shared_ptr<NiceMock<MockPluginService>> plugin_service_ = std::make_shared<NiceMock<MockPluginService>>();
    std::shared_ptr<BasePlugin> plugin_chain_;

    void SetUp() override {
        base_driver = std::make_unique<FakeBaseDriver>();
        env_.driver_lib_loader = std::make_shared<FakeBaseDriverLoader>();
        env_.wrapped_env = &base_env_;
        odbc_helper_ = std::make_shared<OdbcHelper>(env_.driver_lib_loader, &env_);
        // A writer and a reader for the read/write splitting plugin; its connections skip the dialect check
        ON_CALL(*plugin_service_, GetOdbcHelper()).WillByDefault(Return(odbc_helper_));
        ON_CALL(*plugin_service_, GetDialect()).WillByDefault(Return(std::make_shared<DialectAuroraPostgres>()));
        ON_CALL(*plugin_service_, GetTopologyUtil())
            .WillByDefault(Return(std::make_shared<NiceMock<MockTopologyUtil>>()));
        ON_CALL(*plugin_service_, GetHosts()).WillByDefault(Return(std::vector<HostInfo>{WRITER_HOST, READER_HOST}));
        ON_CALL(*plugin_service_, GetCurrentHostInfo()).WillByDefault(Return(WRITER_HOST));
        ON_CALL(*plugin_service_, GetOriginalConnAttr())
            .WillByDefault(Return(std::map<std::string, std::string>{{KEY_MONITORING_CONN_UUID, "cancel-test"}}));
        dbc_.env = &env_;
        dbc_.wrapped_dbc = &base_dbc_;
        dbc_.conn_status = CONN_CONNECTED;
        dbc_.plugin_service = plugin_service_;
        UsePluginChain(std::make_shared<DefaultPlugin>(&dbc_));
        SQLHSTMT handle = SQL_NULL_HSTMT;
        ASSERT_EQ(SQL_SUCCESS, RDS_AllocStmt(&dbc_, &handle));
        stmt_ = static_cast<STMT*>(handle);
    }

    void TearDown() override {
        RDS_FreeStmt(stmt_, SQL_DROP);
        dbc_.plugin_head = nullptr;
        plugin_chain_ = nullptr;
        dbc_.plugin_service = nullptr;
        base_driver = nullptr;
    }

    void UsePluginChain(std::shared_ptr<BasePlugin> plugin_chain) {
        plugin_chain_ = std::move(plugin_chain);
        dbc_.plugin_head = plugin_chain_.get();
    }

    // A HoldingPlugin in front of the chain.
    std::shared_ptr<HoldingPlugin> HoldBeforeTheChain() {
        auto holding = std::make_shared<HoldingPlugin>(&dbc_, plugin_chain_);
        UsePluginChain(holding);
        return holding;
    }

    std::future<SQLRETURN> ExecDirectOnAnotherThread(const std::string& text = "SELECT 1") {
        return std::async(std::launch::async,
            [this, text] { return RDS_SQLExecDirect(stmt_, AS_SQLTCHAR(text), SQL_NTS); });
    }

    // An SQLCancel from another thread during an SQLExecute, which stays in the base driver after the execute
    // returned, until ReleaseTheCancel().
    std::future<SQLRETURN> BlockedCancel() {
        base_driver->blocked_execs = 1;
        base_driver->block_cancel = true;
        std::future<SQLRETURN> exec = std::async(std::launch::async, [this] { return SQLExecute(stmt_); });
        EXPECT_TRUE(WaitUntilTheBaseExecutes());
        std::future<SQLRETURN> cancel = std::async(std::launch::async, [this] { return SQLCancel(stmt_); });
        EXPECT_TRUE(WaitForTheBaseDriver([] { return base_driver->cancels > 0; }));
        ReleaseTheExec();
        EXPECT_EQ(SQL_SUCCESS, exec.get());
        return cancel;
    }

    // Runs teardown on another thread while a cancel is blocked in the base driver: it must not wait for the cancel,
    // and the base driver gets expected_calls (after the cancel's) only once the cancel returns.
    void ExpectTeardownAfterTheBlockedCancel(const std::function<void()>& teardown,
                                             const std::vector<std::string>& expected_calls) {
        std::future<SQLRETURN> cancel = BlockedCancel();
        std::future<void> done = std::async(std::launch::async, teardown);
        EXPECT_EQ(std::future_status::ready, done.wait_for(PROMPT));
        ReleaseTheCancel();
        done.get();
        EXPECT_EQ(SQL_SUCCESS, cancel.get());
        std::vector<std::string> calls{"Cancel"};
        calls.insert(calls.end(), expected_calls.begin(), expected_calls.end());
        EXPECT_EQ(calls, Calls());
    }
};

// The cancel no longer waits for the running call: the base driver gets it while its execute runs, and the call
// returns the base driver's answer. The wrapper adds no record.
TEST_F(CancelTest, Cancel_ReachesTheBaseWhileExecDirectRuns) {
    base_driver->blocked_execs = 1;
    std::future<SQLRETURN> exec = ExecDirectOnAnotherThread();
    ASSERT_TRUE(WaitUntilTheBaseExecutes());

    EXPECT_EQ(SQL_SUCCESS, SQLCancel(stmt_));
    EXPECT_EQ(SQL_ERROR, exec.get());
    EXPECT_EQ(nullptr, stmt_->err);
}

// After failover, a reconnect or a read/write splitting switch, a valid statement has no base handle until its next
// execute. A cancel with nothing running has no effect, as ODBC 3 says.
TEST_F(CancelTest, Cancel_IdleWithoutABaseHandleReturnsSuccess) {
    odbc_helper_->Disconnect(&dbc_);
    EXPECT_EQ(SQL_SUCCESS, SQLCancel(stmt_));
    EXPECT_EQ(SQL_SUCCESS, SQLCancelHandle(SQL_HANDLE_STMT, stmt_));
    EXPECT_EQ(nullptr, stmt_->err);
}

// With no SQLExecDirect or SQLExecute running, the cancel waits for another thread's call on the statement (SQLFetch,
// a catalog function), as before.
TEST_F(CancelTest, Cancel_DuringAnotherCallOnTheStatementWaitsForIt) {
    std::future<SQLRETURN> cancel;
    bool waited = false;
    {
        const std::lock_guard<std::recursive_mutex> other_call(stmt_->lock);
        cancel = std::async(std::launch::async, [this] { return SQLCancel(stmt_); });
        waited = cancel.wait_for(PROMPT) == std::future_status::timeout;
    }
    EXPECT_TRUE(waited);
    EXPECT_EQ(SQL_SUCCESS, cancel.get());
    EXPECT_EQ(1, base_driver->cancels);
}

// A call canceled in the wrapper, before the base driver, doesn't run the statement: HY008. The next call runs.
TEST_F(CancelTest, Cancel_WhileAPluginRuns_ReturnsHY008WithoutRunning) {
    const auto holding = HoldBeforeTheChain();
    std::future<SQLRETURN> exec = ExecDirectOnAnotherThread();
    EXPECT_TRUE(holding->WaitUntilHolding());

    EXPECT_EQ(SQL_SUCCESS, SQLCancel(stmt_));
    holding->Release();

    EXPECT_EQ(SQL_ERROR, exec.get());
    ASSERT_NE(nullptr, stmt_->err);
    EXPECT_EQ("HY008", stmt_->err->sqlstate);
    EXPECT_EQ(0, base_driver->execs);
    EXPECT_EQ(0, base_driver->cancels);

    EXPECT_EQ(SQL_SUCCESS, SQLExecute(stmt_));
    EXPECT_EQ(1, base_driver->execs);
}

// Also while the call waits for the connection another statement's call holds: it returns before any plugin runs.
TEST_F(CancelTest, Cancel_WhileTheCallWaitsForTheConnection_ReturnsHY008WithoutRunning) {
    const auto holding = HoldBeforeTheChain();
    holding->Release();
    std::future<SQLRETURN> exec;
    bool cancelable = false;
    {
        const std::lock_guard<std::recursive_mutex> other_call(dbc_.lock);
        exec = ExecDirectOnAnotherThread();
        // Until the call is waiting, SQLCancel finds no call and goes to the base driver; then it cancels the call.
        cancelable = SpinUntil([this] {
            const int base_cancels = base_driver->cancels;
            EXPECT_EQ(SQL_SUCCESS, SQLCancel(stmt_));
            return base_driver->cancels == base_cancels;
        });
    }
    ASSERT_TRUE(cancelable);
    EXPECT_EQ(SQL_ERROR, exec.get());
    ASSERT_NE(nullptr, stmt_->err);
    EXPECT_EQ("HY008", stmt_->err->sqlstate);
    EXPECT_EQ(0, holding->Calls());
}

// The read/write splitting plugin, then the default plugin. A SET ... READ ONLY statement switches the statement's
// connection to a new reader connection.
class CancelReadWriteSplittingTest : public CancelTest {
protected:
    std::shared_ptr<TestReadWriteSplittingPlugin> rws_;
    const std::string read_only_ = "SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY";

    void SetUp() override {
        CancelTest::SetUp();
        rws_ = std::make_shared<TestReadWriteSplittingPlugin>(&dbc_, std::make_shared<DefaultPlugin>(&dbc_));
        UsePluginChain(rws_);
    }
};

// A cancel before the switch stops the call with the connection as it was.
TEST_F(CancelReadWriteSplittingTest, Cancel_BeforeTheSwitchLeavesTheConnectionAsItWas) {
    const auto holding = HoldBeforeTheChain();
    std::future<SQLRETURN> exec = ExecDirectOnAnotherThread(read_only_);
    EXPECT_TRUE(holding->WaitUntilHolding());

    EXPECT_EQ(SQL_SUCCESS, SQLCancel(stmt_));
    holding->Release();

    EXPECT_EQ(SQL_ERROR, exec.get());
    ASSERT_NE(nullptr, stmt_->err);
    EXPECT_EQ("HY008", stmt_->err->sqlstate);
    EXPECT_EQ(&base_dbc_, dbc_.wrapped_dbc);
    EXPECT_EQ(0, base_driver->execs);
}

// Once the plugin has switched the connection, the statement runs, also inside the base driver: a cancel would leave
// the connection on the reader while the app thinks the SET didn't run.
TEST_F(CancelReadWriteSplittingTest, Cancel_AfterTheSwitchLetsTheStatementRun) {
    base_driver->on_driver_connect = [this] { EXPECT_EQ(SQL_SUCCESS, SQLCancel(stmt_)); };
    base_driver->blocked_execs = 1;
    std::future<SQLRETURN> exec = ExecDirectOnAnotherThread(read_only_);
    EXPECT_TRUE(WaitUntilTheBaseExecutes());
    EXPECT_EQ(SQL_SUCCESS, SQLCancel(stmt_));
    ReleaseTheExec();

    EXPECT_EQ(SQL_SUCCESS, exec.get());
    EXPECT_NE(&base_dbc_, dbc_.wrapped_dbc);
    EXPECT_EQ(0, base_driver->cancels);
}

// The base driver's SQLCancel can block (psqlODBC's PQcancel connects to the server). A switch meanwhile frees the old
// base connection's statement, and disconnects and frees the connection, once the cancel returns.
TEST_F(CancelReadWriteSplittingTest, Cancel_BlockedInTheBaseDriverDoesNotHoldUpASwitch) {
    int reader_base_dbc = 0;
    DBC reader{};
    reader.env = &env_;
    reader.wrapped_dbc = &reader_base_dbc;
    ExpectTeardownAfterTheBlockedCancel([this, &reader] { rws_->SwitchCurrentConnectionTo(&reader, READER_HOST); },
                                        {"FreeHandle(STMT)", "Disconnect", "FreeHandle(DBC)"});
}

// Nor does the plugin's error path after a failed switch, which frees the statements' base handles.
TEST_F(CancelReadWriteSplittingTest, Cancel_BlockedInTheBaseDriverDoesNotHoldUpTheSwitchErrorPath) {
    ExpectTeardownAfterTheBlockedCancel([this] { rws_->SetStmtError("The switch failed.", ERR_RW_SWITCH_FAILED); },
                                        {"FreeHandle(STMT)"});
}

// Nor do failover's reconnect (OdbcHelper::Disconnect, as Blue/Green's) and then the plugin closing its own writer
// connection, which shared the old base connection, as idle on its next switch.
TEST_F(CancelReadWriteSplittingTest, Cancel_BlockedInTheBaseDriverDoesNotHoldUpAReconnect) {
    SQLHDBC writer = SQL_NULL_HDBC;
    ASSERT_EQ(SQL_SUCCESS, RDS_AllocDbc(&env_, &writer));
    static_cast<DBC*>(writer)->wrapped_dbc = &base_dbc_;
    rws_->SetWriterConnection(static_cast<DBC*>(writer), WRITER_HOST);
    ExpectTeardownAfterTheBlockedCancel(
        [this] {
            odbc_helper_->Disconnect(&dbc_);
            rws_->SetCurrentConnection(SQL_NULL_HDBC);
            rws_->CloseWriterConnectionIfIdle();
        },
        {"FreeHandle(STMT)", "Disconnect", "Disconnect"});
}
