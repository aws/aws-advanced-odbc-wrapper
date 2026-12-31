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

// Regression tests: the SQLFreeStmt SQL_CLOSE / SQL_UNBIND / SQL_RESET_PARAMS branch must hold
// the statement lock.

#include <gtest/gtest.h>

#include <chrono>
#include <future>

#include "../../driver/driver.h"
#include "../../driver/odbcapi_rds_helper.h"

class DisconnectFreeStmtTest : public testing::Test {
protected:
    ENV env_;
    DBC* dbc_ = nullptr;

    void SetUp() override {
        dbc_ = new DBC();
        dbc_->env = &env_;
        env_.dbc_list.push_back(dbc_);
    }

    void TearDown() override {
        env_.dbc_list.clear();
        delete dbc_;
    }

    // The wrapped handle stays NULL so nothing reaches an underlying driver.
    STMT* AddStmt() {
        STMT* stmt = new STMT();
        stmt->dbc = dbc_;
        stmt->app_row_desc = new DESC();
        stmt->app_row_desc->dbc = dbc_;
        stmt->app_param_desc = new DESC();
        stmt->app_param_desc->dbc = dbc_;
        stmt->imp_row_desc = new DESC();
        stmt->imp_row_desc->dbc = dbc_;
        stmt->imp_param_desc = new DESC();
        stmt->imp_param_desc->dbc = dbc_;
        dbc_->stmt_list.push_back(stmt);
        return stmt;
    }
};

namespace {
// Runs RDS_FreeStmt on another thread while the caller holds the statement lock.
// Returns true if the call stayed blocked until the lock was released.
bool BlocksOnStmtLock(STMT* stmt, SQLUSMALLINT option) {
    std::future<SQLRETURN> result;
    {
        const std::lock_guard<std::recursive_mutex> lock_guard(stmt->lock);
        result = std::async(std::launch::async, [stmt, option]() { return RDS_FreeStmt(stmt, option); });
        if (result.wait_for(std::chrono::milliseconds(200)) != std::future_status::timeout) {
            result.wait();
            return false;
        }
    }
    result.wait();
    return true;
}
}  // namespace

TEST_F(DisconnectFreeStmtTest, FreeStmtUnbindWaitsForStmtLock) {
    STMT* stmt = AddStmt();
    EXPECT_TRUE(BlocksOnStmtLock(stmt, SQL_UNBIND));
    RDS_FreeStmt(stmt, SQL_DROP);
}

TEST_F(DisconnectFreeStmtTest, FreeStmtResetParamsWaitsForStmtLock) {
    STMT* stmt = AddStmt();
    EXPECT_TRUE(BlocksOnStmtLock(stmt, SQL_RESET_PARAMS));
    RDS_FreeStmt(stmt, SQL_DROP);
}

TEST_F(DisconnectFreeStmtTest, FreeStmtCloseWaitsForStmtLock) {
    STMT* stmt = AddStmt();
    EXPECT_TRUE(BlocksOnStmtLock(stmt, SQL_CLOSE));
    RDS_FreeStmt(stmt, SQL_DROP);
}

TEST_F(DisconnectFreeStmtTest, FreeStmtUnbindClearsBoundBuffers) {
    STMT* stmt = AddStmt();
    stmt->bound_col_buffers.emplace_back();
    stmt->bound_param_buffers.emplace_back();

    RDS_FreeStmt(stmt, SQL_UNBIND);
    EXPECT_TRUE(stmt->bound_col_buffers.empty());
    EXPECT_FALSE(stmt->bound_param_buffers.empty());

    RDS_FreeStmt(stmt, SQL_RESET_PARAMS);
    EXPECT_TRUE(stmt->bound_param_buffers.empty());

    RDS_FreeStmt(stmt, SQL_DROP);
}
