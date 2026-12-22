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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "common_mock_objects.h"

#include "../../driver/host_info.h"
#include "../../driver/host_list_providers/aurora_topology_util.h"

using ::testing::_;
using ::testing::DoAll;
using ::testing::NiceMock;
using ::testing::Return;

class TopologyUtilTest : public ::testing::Test {
protected:
    std::shared_ptr<NiceMock<MockOdbcHelper>> mock_odbc_helper_;
    std::shared_ptr<NiceMock<MockDialect>> mock_dialect_;
    std::shared_ptr<AuroraTopologyUtil> topology_util_;
    DBC* dbc_ = nullptr;

    static RdsLibResult Result(const SQLRETURN rc) {
        RdsLibResult res{};
        res.fn_load_success = true;
        res.fn_result = rc;
        return res;
    }

    void SetUp() override {
        mock_odbc_helper_ = std::make_shared<NiceMock<MockOdbcHelper>>();
        mock_dialect_ = std::make_shared<NiceMock<MockDialect>>();
        topology_util_ = std::make_shared<AuroraTopologyUtil>(mock_odbc_helper_, mock_dialect_);
        dbc_ = new DBC();
        dbc_->wrapped_dbc = reinterpret_cast<SQLHDBC>(0x1);
        ON_CALL(*mock_odbc_helper_, BaseAllocStmt(_, _)).WillByDefault(Return(Result(SQL_SUCCESS)));
        ON_CALL(*mock_odbc_helper_, ExecDirect(_, _)).WillByDefault(Return(Result(SQL_SUCCESS)));
        ON_CALL(*mock_odbc_helper_, BindCol(_, _, _, _, _, _)).WillByDefault(Return(Result(SQL_SUCCESS)));
        ON_CALL(*mock_odbc_helper_, Fetch(_)).WillByDefault(Return(Result(SQL_SUCCESS)));
    }

    void TearDown() override {
        delete dbc_;
    }
};

TEST_F(TopologyUtilTest, GetConnectionRole_NullDbc) {
    EXPECT_EQ(UNKNOWN, topology_util_->GetConnectionRole(nullptr));
}

TEST_F(TopologyUtilTest, GetConnectionRole_WriterWhenFetchedAndNotReader) {
    EXPECT_EQ(WRITER, topology_util_->GetConnectionRole(dbc_));
}

TEST_F(TopologyUtilTest, GetConnectionRole_ReaderWhenFlagSet) {
    ON_CALL(*mock_odbc_helper_, BindCol(_, _, _, _, _, _))
        .WillByDefault(testing::Invoke([](const SQLHSTMT*, int, int, void* value, size_t, SQLLEN*) {
            *static_cast<bool*>(value) = true;
            return Result(SQL_SUCCESS);
        }));
    EXPECT_EQ(READER, topology_util_->GetConnectionRole(dbc_));
}

TEST_F(TopologyUtilTest, GetConnectionRole_UnknownWhenAllocFails) {
    ON_CALL(*mock_odbc_helper_, BaseAllocStmt(_, _)).WillByDefault(Return(Result(SQL_ERROR)));
    EXPECT_EQ(UNKNOWN, topology_util_->GetConnectionRole(dbc_));
}

TEST_F(TopologyUtilTest, GetConnectionRole_UnknownWhenExecFails) {
    ON_CALL(*mock_odbc_helper_, ExecDirect(_, _)).WillByDefault(Return(Result(SQL_ERROR)));
    EXPECT_EQ(UNKNOWN, topology_util_->GetConnectionRole(dbc_));
}

TEST_F(TopologyUtilTest, GetConnectionRole_UnknownWhenFetchFails) {
    ON_CALL(*mock_odbc_helper_, Fetch(_)).WillByDefault(Return(Result(SQL_ERROR)));
    EXPECT_EQ(UNKNOWN, topology_util_->GetConnectionRole(dbc_));
}

TEST_F(TopologyUtilTest, GetConnectionRole_UnknownWhenNoData) {
    ON_CALL(*mock_odbc_helper_, Fetch(_)).WillByDefault(Return(Result(SQL_NO_DATA)));
    EXPECT_EQ(UNKNOWN, topology_util_->GetConnectionRole(dbc_));
}

TEST_F(TopologyUtilTest, GetConnectionRole_UnknownWhenBindColFails) {
    ON_CALL(*mock_odbc_helper_, BindCol(_, _, _, _, _, _)).WillByDefault(Return(Result(SQL_ERROR)));
    EXPECT_CALL(*mock_odbc_helper_, Fetch(_)).Times(0);
    EXPECT_EQ(UNKNOWN, topology_util_->GetConnectionRole(dbc_));
}

TEST_F(TopologyUtilTest, GetConnectionRole_FreesStatementOnFailure) {
    ON_CALL(*mock_odbc_helper_, ExecDirect(_, _)).WillByDefault(Return(Result(SQL_ERROR)));
    EXPECT_CALL(*mock_odbc_helper_, BaseFreeStmt(_)).Times(1);
    EXPECT_EQ(UNKNOWN, topology_util_->GetConnectionRole(dbc_));
}
