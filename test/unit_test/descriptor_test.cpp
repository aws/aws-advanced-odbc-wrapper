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

// Descriptors over a fake base driver, through the driver's entry points in the order a driver manager calls them.

#include "../../driver/util/windows_headers.h"

#include <sql.h>
#include <sqlext.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"

namespace {
    // A base statement, as psqlODBC keeps it: its four implicit descriptors, and its current ARD and APD.
    struct FakeBaseStmt {
        std::map<SQLINTEGER, SQLHDESC> implicit;
        SQLHDESC ard = SQL_NULL_HDESC;
        SQLHDESC apd = SQL_NULL_HDESC;
    };

    // The base driver. Handles are ids it never reuses.
    struct FakeDescBaseDriver {
        std::uintptr_t next_handle = 0x7000;
        std::map<SQLHSTMT, FakeBaseStmt> stmts;
        std::map<SQLHDESC, SQLHDBC> descs;  // live descriptors, the implicit ones too, and their connection
        int desc_frees = 0;
    };
    std::unique_ptr<FakeDescBaseDriver> desc_base_driver;

    SQLHANDLE NextBaseHandle() {
        return reinterpret_cast<SQLHANDLE>(desc_base_driver->next_handle++);
    }

    SQLRETURN FakeAllocHandle(SQLSMALLINT type, SQLHANDLE input, SQLHANDLE* output) {
        *output = NextBaseHandle();
        if (type == SQL_HANDLE_DESC) {
            desc_base_driver->descs[*output] = input;
        } else if (type == SQL_HANDLE_STMT) {
            FakeBaseStmt& stmt = desc_base_driver->stmts[*output];
            for (const SQLINTEGER attribute : {SQL_ATTR_APP_ROW_DESC, SQL_ATTR_APP_PARAM_DESC, SQL_ATTR_IMP_ROW_DESC,
                                               SQL_ATTR_IMP_PARAM_DESC}) {
                stmt.implicit[attribute] = NextBaseHandle();
                desc_base_driver->descs[stmt.implicit[attribute]] = input;
            }
            stmt.ard = stmt.implicit[SQL_ATTR_APP_ROW_DESC];
            stmt.apd = stmt.implicit[SQL_ATTR_APP_PARAM_DESC];
        }
        return SQL_SUCCESS;
    }

    SQLRETURN FakeFreeHandle(SQLSMALLINT type, SQLHANDLE handle) {
        if (type == SQL_HANDLE_DESC) {
            ++desc_base_driver->desc_frees;
            desc_base_driver->descs.erase(handle);
        } else if (type == SQL_HANDLE_STMT && desc_base_driver->stmts.contains(handle)) {
            for (const auto& [attribute, desc] : desc_base_driver->stmts[handle].implicit) {
                desc_base_driver->descs.erase(desc);
            }
            desc_base_driver->stmts.erase(handle);
        }
        return SQL_SUCCESS;
    }

    SQLRETURN FakeDisconnect(SQLHDBC /*dbc*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeGetStmtAttr(SQLHSTMT stmt, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER /*length*/,
                              SQLINTEGER* /*out_length*/) {
        const FakeBaseStmt& base_stmt = desc_base_driver->stmts.at(stmt);
        if (attribute == SQL_ATTR_APP_ROW_DESC || attribute == SQL_ATTR_APP_PARAM_DESC) {
            *static_cast<SQLHDESC*>(value) = attribute == SQL_ATTR_APP_ROW_DESC ? base_stmt.ard : base_stmt.apd;
        } else {
            *static_cast<SQLHDESC*>(value) = base_stmt.implicit.at(attribute);
        }
        return SQL_SUCCESS;
    }

    SQLRETURN FakeGetDescField(SQLHDESC /*desc*/, SQLSMALLINT /*record*/, SQLSMALLINT /*field*/, SQLPOINTER /*value*/,
                               SQLINTEGER /*length*/, SQLINTEGER* /*out_length*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeGetDescRec(SQLHDESC /*desc*/, SQLSMALLINT /*record*/, SQLTCHAR* /*name*/, SQLSMALLINT /*length*/,
                             SQLSMALLINT* /*out_length*/, SQLSMALLINT* /*type*/, SQLSMALLINT* /*subtype*/,
                             SQLLEN* /*octet_length*/, SQLSMALLINT* /*precision*/, SQLSMALLINT* /*scale*/,
                             SQLSMALLINT* /*nullable*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeSetDescField(SQLHDESC /*desc*/, SQLSMALLINT /*record*/, SQLSMALLINT /*field*/, SQLPOINTER /*value*/,
                               SQLINTEGER /*length*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeSetDescRec(SQLHDESC /*desc*/, SQLSMALLINT /*record*/, SQLSMALLINT /*type*/, SQLSMALLINT /*subtype*/,
                             SQLLEN /*length*/, SQLSMALLINT /*precision*/, SQLSMALLINT /*scale*/, SQLPOINTER /*data*/,
                             SQLLEN* /*string_length*/, SQLLEN* /*indicator*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeCopyDesc(SQLHDESC /*source*/, SQLHDESC /*target*/) {
        return SQL_SUCCESS;
    }

    template <typename Function>
    RdsPlatform::FuncHandle AsFuncHandle(Function* function) {
        return reinterpret_cast<RdsPlatform::FuncHandle>(function);
    }

    class FakeDescBaseDriverLoader : public RdsLibLoader {
    public:
        RdsPlatform::FuncHandle GetFunction(const std::string& name) override {
            static const std::map<std::string_view, RdsPlatform::FuncHandle> FUNCTIONS = {
                {RdsFuncNames::AllocHandle, AsFuncHandle(&FakeAllocHandle)},
                {RdsFuncNames::FreeHandle, AsFuncHandle(&FakeFreeHandle)},
                {RdsFuncNames::Disconnect, AsFuncHandle(&FakeDisconnect)},
                {RdsFuncNames::GetStmtAttr, AsFuncHandle(&FakeGetStmtAttr)},
                {RdsFuncNames::GetDescField, AsFuncHandle(&FakeGetDescField)},
                {RdsFuncNames::GetDescRec, AsFuncHandle(&FakeGetDescRec)},
                {RdsFuncNames::SetDescField, AsFuncHandle(&FakeSetDescField)},
                {RdsFuncNames::SetDescRec, AsFuncHandle(&FakeSetDescRec)},
                {RdsFuncNames::CopyDesc, AsFuncHandle(&FakeCopyDesc)},
            };
            const auto found = FUNCTIONS.find(name);
            return found != FUNCTIONS.end() ? found->second : nullptr;
        }
    };

    // The plugin service of a connected handle, for its OdbcHelper.
    class HelperOnlyPluginService : public PluginService {
    public:
        explicit HelperOnlyPluginService(std::shared_ptr<OdbcHelper> odbc_helper)
            : odbc_helper_(std::move(odbc_helper)) {}

        std::shared_ptr<OdbcHelper> GetOdbcHelper() override { return odbc_helper_; }

    private:
        std::shared_ptr<OdbcHelper> odbc_helper_;
    };

    DESC* AsDesc(SQLHDESC handle) {
        return static_cast<DESC*>(handle);
    }
}  // namespace

class DescriptorTest : public testing::Test {
protected:
    ENV env_;
    // The base connection handle; only its address is used.
    int base_dbc_ = 0;
    std::shared_ptr<OdbcHelper> odbc_helper_;

    void SetUp() override {
        desc_base_driver = std::make_unique<FakeDescBaseDriver>();
        env_.driver_lib_loader = std::make_shared<FakeDescBaseDriverLoader>();
        odbc_helper_ = std::make_shared<OdbcHelper>(env_.driver_lib_loader, &env_);
    }

    void TearDown() override {
        env_.dbc_list.clear();
        desc_base_driver = nullptr;
    }

    // SQLAllocHandle(DBC), and what SQLConnect leaves.
    DBC* Connect(int* base_dbc) {
        SQLHDBC handle = SQL_NULL_HDBC;
        EXPECT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_DBC, &env_, &handle));
        DBC* dbc = static_cast<DBC*>(handle);
        dbc->wrapped_dbc = base_dbc;
        dbc->conn_status = CONN_CONNECTED;
        dbc->plugin_service = std::make_shared<HelperOnlyPluginService>(odbc_helper_);
        return dbc;
    }

    // SQLAllocHandle(STMT) as unixODBC and iODBC run it: right after it, they get the four implicit descriptors.
    static SQLHSTMT AllocStmt(DBC* dbc) {
        SQLHSTMT stmt = SQL_NULL_HSTMT;
        EXPECT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt));
        for (const SQLINTEGER attribute : {SQL_ATTR_APP_ROW_DESC, SQL_ATTR_APP_PARAM_DESC, SQL_ATTR_IMP_ROW_DESC,
                                           SQL_ATTR_IMP_PARAM_DESC}) {
            GetDesc(stmt, attribute);
        }
        return stmt;
    }

    static SQLHDESC GetDesc(SQLHSTMT stmt, SQLINTEGER attribute) {
        SQLHDESC desc = SQL_NULL_HDESC;
        EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetStmtAttr(stmt, attribute, &desc, SQL_IS_POINTER, nullptr));
        return desc;
    }

    static SQLHDESC AllocDesc(DBC* dbc) {
        SQLHDESC desc = SQL_NULL_HDESC;
        EXPECT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_DESC, dbc, &desc));
        return desc;
    }

    static void Disconnect(DBC* dbc) {
        EXPECT_EQ(SQL_SUCCESS, SQLDisconnect(dbc));
        EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DBC, dbc));
    }
};

// SQLFreeHandle on a statement's implicit descriptor returns HY017 and leaves it to its statement. It deleted the
// descriptor, and the statement's own free then deleted it again.
TEST_F(DescriptorTest, FreeHandleOnAnImplicitDescriptorReturnsHY017) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    for (const SQLINTEGER attribute : {SQL_ATTR_APP_ROW_DESC, SQL_ATTR_APP_PARAM_DESC, SQL_ATTR_IMP_ROW_DESC,
                                       SQL_ATTR_IMP_PARAM_DESC}) {
        SQLHDESC desc = GetDesc(stmt, attribute);
        ASSERT_EQ(SQL_ERROR, SQLFreeHandle(SQL_HANDLE_DESC, desc));
        ASSERT_NE(nullptr, AsDesc(desc)->err);
        EXPECT_EQ("HY017", AsDesc(desc)->err->sqlstate);
    }
    EXPECT_EQ(0, desc_base_driver->desc_frees);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    Disconnect(dbc);
}

// Each descriptor function clears the descriptor's record when it starts, as the other handles' functions do, so a
// record the wrapper posted on it earlier (an HY017 from SQLFreeHandle) doesn't stand in for a later call's. Nothing
// cleared it.
TEST_F(DescriptorTest, DescriptorFunctionsClearTheDescriptorsRecord) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHDESC desc = AllocDesc(dbc);
    SQLHDESC target = AllocDesc(dbc);
    SQLINTEGER value = 0;
    const auto post_record = [](SQLHDESC handle) {
        AsDesc(handle)->err = std::make_unique<ErrInfo>("an earlier call's record", ERR_GENERAL_ERROR);
    };

    post_record(desc);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDescField(desc, 1, SQL_DESC_TYPE, &value, 0, nullptr));
    EXPECT_EQ(nullptr, AsDesc(desc)->err);
    post_record(desc);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDescRec(desc, 1, nullptr, 0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                             nullptr));
    EXPECT_EQ(nullptr, AsDesc(desc)->err);
    post_record(desc);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetDescField(desc, 1, SQL_DESC_TYPE, nullptr, 0));
    EXPECT_EQ(nullptr, AsDesc(desc)->err);
    post_record(desc);
    EXPECT_EQ(SQL_SUCCESS, SQLSetDescRec(desc, 1, SQL_C_SLONG, 0, 0, 0, 0, nullptr, nullptr, nullptr));
    EXPECT_EQ(nullptr, AsDesc(desc)->err);
    // SQLCopyDesc's diagnostics go to its target.
    post_record(target);
    EXPECT_EQ(SQL_SUCCESS, SQLCopyDesc(desc, target));
    EXPECT_EQ(nullptr, AsDesc(target)->err);

    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, target));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, desc));
    Disconnect(dbc);
}
