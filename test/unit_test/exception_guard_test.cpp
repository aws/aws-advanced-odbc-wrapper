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

#include <stdexcept>
#include <thread>

#include "../../driver/driver.h"
#include "../../driver/odbcapi_guard.h"
#include "../../driver/util/thread_guard.h"

TEST(ExceptionGuardTest, ReturnsFunctionResultWhenNothingThrown) {
    EXPECT_EQ(SQL_SUCCESS, odbcapi_guard::GuardedCall<void>("Test", static_cast<SQLHANDLE>(nullptr), []() -> SQLRETURN { return SQL_SUCCESS; }));
}

TEST(ExceptionGuardTest, StdExceptionBecomesSqlError) {
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCall<void>("Test", static_cast<SQLHANDLE>(nullptr), []() -> SQLRETURN { throw std::runtime_error("boom"); }));
}

TEST(ExceptionGuardTest, NonStdExceptionBecomesSqlError) {
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCall<void>("Test", static_cast<SQLHANDLE>(nullptr), []() -> SQLRETURN { throw 42; }));
}

TEST(ExceptionGuardTest, RecordsDiagnosticOnHandle) {
    STMT stmt;
    const SQLRETURN rc = odbcapi_guard::GuardedCall<STMT>("Test", static_cast<SQLHANDLE>(&stmt), []() -> SQLRETURN { throw std::runtime_error("boom"); });
    EXPECT_EQ(SQL_ERROR, rc);
    EXPECT_NE(nullptr, stmt.err);
}

TEST(ExceptionGuardTest, NullHandleDoesNotCrash) {
    STMT* stmt = nullptr;
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCall<STMT>("Test", static_cast<SQLHANDLE>(stmt), []() -> SQLRETURN { throw std::runtime_error("boom"); }));
}

TEST(ThreadGuardTest, ReportsSuccess) {
    bool ran = false;
    EXPECT_TRUE(RunGuarded("Test", [&]() { ran = true; }));
    EXPECT_TRUE(ran);
}

TEST(ThreadGuardTest, SwallowsExceptions) {
    EXPECT_FALSE(RunGuarded("Test", []() { throw std::runtime_error("boom"); }));
    EXPECT_FALSE(RunGuarded("Test", []() { throw 42; }));
}

TEST(ThreadGuardTest, ThreadDoesNotTerminateOnException) {
    std::thread t([]() { RunGuarded("Test", []() { throw std::runtime_error("boom"); }); });
    t.join();
    SUCCEED();
}

TEST(ExceptionGuardTest, ByTypeRecordsDiagnosticOnRuntimeHandleType) {
    ENV env;
    DBC dbc;
    STMT stmt;
    DESC desc;
    auto boom = []() -> SQLRETURN { throw std::runtime_error("boom"); };
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCallByType("Test", SQL_HANDLE_ENV, static_cast<SQLHANDLE>(&env), boom));
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCallByType("Test", SQL_HANDLE_DBC, static_cast<SQLHANDLE>(&dbc), boom));
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCallByType("Test", SQL_HANDLE_STMT, static_cast<SQLHANDLE>(&stmt), boom));
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCallByType("Test", SQL_HANDLE_DESC, static_cast<SQLHANDLE>(&desc), boom));
    EXPECT_NE(nullptr, env.err);
    EXPECT_NE(nullptr, dbc.err);
    EXPECT_NE(nullptr, stmt.err);
    EXPECT_NE(nullptr, desc.err);
}

TEST(ExceptionGuardTest, ByTypeIgnoresUnknownTypeAndNullHandle) {
    auto boom = []() -> SQLRETURN { throw 42; };
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCallByType("Test", 0, static_cast<SQLHANDLE>(nullptr), boom));
    EXPECT_EQ(SQL_ERROR, odbcapi_guard::GuardedCallByType("Test", SQL_HANDLE_STMT, static_cast<SQLHANDLE>(nullptr), boom));
}

TEST(ExceptionGuardTest, ByTypeReturnsFunctionResultWhenNothingThrown) {
    EXPECT_EQ(SQL_SUCCESS, odbcapi_guard::GuardedCallByType("Test", SQL_HANDLE_STMT, static_cast<SQLHANDLE>(nullptr), []() -> SQLRETURN { return SQL_SUCCESS; }));
}
