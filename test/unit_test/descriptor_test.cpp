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

#include <chrono>
#include <cstdint>
#include <future>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"

namespace {
    // A base statement, as psqlODBC keeps it: its four implicit descriptors, and its current ARD and APD.
    struct FakeBaseStmt {
        std::map<SQLINTEGER, SQLHDESC> implicit;
        SQLHDESC ard = SQL_NULL_HDESC;
        SQLHDESC apd = SQL_NULL_HDESC;
        std::map<SQLINTEGER, SQLULEN> attrs;  // the other attributes SQLSetStmtAttr set
    };

    // The base driver. Handles are ids it never reuses.
    struct FakeDescBaseDriver {
        std::uintptr_t next_handle = 0x7000;
        std::map<SQLHSTMT, FakeBaseStmt> stmts;
        std::map<SQLHDESC, SQLHDBC> descs;  // live descriptors, the implicit ones too, and their connection
        std::vector<std::pair<SQLINTEGER, SQLPOINTER>> desc_sets;  // SQLSetStmtAttr's ARD and APD values
        std::vector<SQLHDESC> bound;  // the descriptor each SQLBindCol and SQLBindParameter wrote to
        bool fail_desc_allocs = false;
        // The base driver's frees of descriptors ("desc") and its disconnects ("disconnect"), in order.
        std::vector<std::string> order;
        int desc_frees = 0;
        std::map<std::pair<SQLHDESC, SQLSMALLINT>, SQLSMALLINT> types;  // records' types, by descriptor and number
        int record_sets = 0;  // SQLSetDescField and SQLSetDescRec calls
    };
    std::unique_ptr<FakeDescBaseDriver> desc_base_driver;

    SQLHANDLE NextBaseHandle() {
        return reinterpret_cast<SQLHANDLE>(desc_base_driver->next_handle++);
    }

    SQLRETURN FakeAllocHandle(SQLSMALLINT type, SQLHANDLE input, SQLHANDLE* output) {
        if (type == SQL_HANDLE_DESC && desc_base_driver->fail_desc_allocs) {
            return SQL_ERROR;
        }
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

    // Freeing a descriptor leaves the statements that use it on it, as psqlODBC did before 18.00.0002.
    SQLRETURN FakeFreeHandle(SQLSMALLINT type, SQLHANDLE handle) {
        if (type == SQL_HANDLE_DESC) {
            ++desc_base_driver->desc_frees;
            desc_base_driver->order.emplace_back("desc");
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
        desc_base_driver->order.emplace_back("disconnect");
        return SQL_SUCCESS;
    }

    SQLRETURN FakeGetStmtAttr(SQLHSTMT stmt, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER /*length*/,
                              SQLINTEGER* /*out_length*/) {
        const FakeBaseStmt& base_stmt = desc_base_driver->stmts.at(stmt);
        if (attribute == SQL_ATTR_APP_ROW_DESC || attribute == SQL_ATTR_APP_PARAM_DESC) {
            *static_cast<SQLHDESC*>(value) = attribute == SQL_ATTR_APP_ROW_DESC ? base_stmt.ard : base_stmt.apd;
        } else if (base_stmt.implicit.contains(attribute)) {
            *static_cast<SQLHDESC*>(value) = base_stmt.implicit.at(attribute);
        } else {
            const auto found = base_stmt.attrs.find(attribute);
            *static_cast<SQLULEN*>(value) = found != base_stmt.attrs.end() ? found->second : 0;
        }
        return SQL_SUCCESS;
    }

    // Like psqlODBC, any value becomes the statement's ARD or APD (NULL its implicit one); psqlODBC crashes later on one
    // that isn't one of its live descriptors.
    SQLRETURN FakeSetStmtAttr(SQLHSTMT stmt, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER /*length*/) {
        FakeBaseStmt& base_stmt = desc_base_driver->stmts.at(stmt);
        if (attribute == SQL_ATTR_APP_ROW_DESC || attribute == SQL_ATTR_APP_PARAM_DESC) {
            desc_base_driver->desc_sets.emplace_back(attribute, value);
            SQLHDESC& current = attribute == SQL_ATTR_APP_ROW_DESC ? base_stmt.ard : base_stmt.apd;
            current = value != nullptr ? value : base_stmt.implicit[attribute];
        } else {
            base_stmt.attrs[attribute] = reinterpret_cast<SQLULEN>(value);
        }
        return SQL_SUCCESS;
    }

    SQLRETURN FakeBindCol(SQLHSTMT stmt, SQLUSMALLINT /*column*/, SQLSMALLINT /*type*/, SQLPOINTER /*value*/,
                          SQLLEN /*length*/, SQLLEN* /*indicator*/) {
        desc_base_driver->bound.push_back(desc_base_driver->stmts.at(stmt).ard);
        return SQL_SUCCESS;
    }

    SQLRETURN FakeBindParameter(SQLHSTMT stmt, SQLUSMALLINT /*number*/, SQLSMALLINT /*io_type*/,
                                SQLSMALLINT /*value_type*/, SQLSMALLINT /*param_type*/, SQLULEN /*size*/,
                                SQLSMALLINT /*digits*/, SQLPOINTER /*value*/, SQLLEN /*length*/, SQLLEN* /*indicator*/) {
        desc_base_driver->bound.push_back(desc_base_driver->stmts.at(stmt).apd);
        return SQL_SUCCESS;
    }

    SQLRETURN FakeExecute(SQLHSTMT /*stmt*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeSetCursorName(SQLHSTMT /*stmt*/, SQLTCHAR* /*name*/, SQLSMALLINT /*length*/) {
        return SQL_SUCCESS;
    }

    SQLRETURN FakeGetDescField(SQLHDESC desc, SQLSMALLINT record, SQLSMALLINT field, SQLPOINTER value,
                               SQLINTEGER /*length*/, SQLINTEGER* /*out_length*/) {
        if (value != nullptr && (field == SQL_DESC_TYPE || field == SQL_DESC_CONCISE_TYPE)) {
            *static_cast<SQLSMALLINT*>(value) = desc_base_driver->types[{desc, record}];
        }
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
        ++desc_base_driver->record_sets;
        return SQL_SUCCESS;
    }

    SQLRETURN FakeSetDescRec(SQLHDESC /*desc*/, SQLSMALLINT /*record*/, SQLSMALLINT /*type*/, SQLSMALLINT /*subtype*/,
                             SQLLEN /*length*/, SQLSMALLINT /*precision*/, SQLSMALLINT /*scale*/, SQLPOINTER /*data*/,
                             SQLLEN* /*string_length*/, SQLLEN* /*indicator*/) {
        ++desc_base_driver->record_sets;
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
                {RdsFuncNames::SetStmtAttr, AsFuncHandle(&FakeSetStmtAttr)},
                {RdsFuncNames::BindCol, AsFuncHandle(&FakeBindCol)},
                {RdsFuncNames::BindParameter, AsFuncHandle(&FakeBindParameter)},
                {RdsFuncNames::Execute, AsFuncHandle(&FakeExecute)},
                {RdsFuncNames::SetCursorName, AsFuncHandle(&FakeSetCursorName)},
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

    STMT* AsStmt(SQLHSTMT handle) {
        return static_cast<STMT*>(handle);
    }
}  // namespace

class DescriptorTest : public testing::Test {
protected:
    ENV env_;
    // The base connection handles; only their addresses are used.
    int base_dbc_ = 0;
    int other_base_dbc_ = 0;
    std::shared_ptr<OdbcHelper> odbc_helper_;
    SQLINTEGER value_ = 0;
    SQLLEN indicator_ = 0;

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

    // The base statement's own implicit descriptor for attribute.
    static SQLHDESC BaseImplicit(SQLHSTMT stmt, SQLINTEGER attribute) {
        return desc_base_driver->stmts.at(AsStmt(stmt)->wrapped_stmt).implicit.at(attribute);
    }

    SQLRETURN BindColumn(SQLHSTMT stmt) {
        return SQLBindCol(stmt, 1, SQL_C_SLONG, &value_, 0, &indicator_);
    }

    SQLRETURN BindParameter(SQLHSTMT stmt) {
        return SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &value_, 0, &indicator_);
    }

#if UNICODE && !defined(_WIN32)
    SQLTCHAR text_[4] = {};

    SQLRETURN BindTextColumn(SQLHSTMT stmt) {
        return SQLBindCol(stmt, 1, SQL_C_TCHAR, text_, sizeof(text_), &indicator_);
    }

    SQLRETURN BindTextParameter(SQLHSTMT stmt) {
        return SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_TCHAR, SQL_WVARCHAR, 3, 0, text_, sizeof(text_),
                                &indicator_);
    }

    static std::string StateOf(const std::unique_ptr<ErrInfo>& err) {
        return err != nullptr ? err->sqlstate : "no record";
    }
#endif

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

// SQLCopyDesc changes only the target's fields. It moved the target into the source connection's list and onto that
// connection: a statement's implicit descriptor was then freed again by that connection's teardown after its statement
// freed it, and an explicit one by a connection other than its own.
TEST_F(DescriptorTest, CopyLeavesTheTargetOnItsOwnConnection) {
    DBC* source_dbc = Connect(&base_dbc_);
    DBC* target_dbc = Connect(&other_base_dbc_);
    SQLHSTMT source_stmt = AllocStmt(source_dbc);
    SQLHSTMT target_stmt = AllocStmt(target_dbc);
    SQLHDESC source = GetDesc(source_stmt, SQL_ATTR_APP_ROW_DESC);
    SQLHDESC implicit_target = GetDesc(target_stmt, SQL_ATTR_APP_ROW_DESC);
    SQLHDESC explicit_target = AllocDesc(target_dbc);

    EXPECT_EQ(SQL_SUCCESS, SQLCopyDesc(source, implicit_target));
    EXPECT_EQ(SQL_SUCCESS, SQLCopyDesc(source, explicit_target));

    ASSERT_TRUE(source_dbc->desc_list.empty());
    ASSERT_EQ(std::list<DESC*>{AsDesc(explicit_target)}, target_dbc->desc_list);
    EXPECT_EQ(target_dbc, AsDesc(implicit_target)->dbc);
    EXPECT_EQ(target_dbc, AsDesc(explicit_target)->dbc);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, source_stmt));
    Disconnect(source_dbc);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, target_stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, explicit_target));
    Disconnect(target_dbc);
}

// SQLCopyDesc takes both descriptors' locks at once, so it doesn't hold the source's while it waits for the target's
// (here the test holds it). Taking the source's, then the target's, SQLCopyDesc(A, B) and SQLCopyDesc(B, A) on two
// threads could deadlock.
TEST_F(DescriptorTest, CopyDoesntHoldTheSourceWhileItWaitsForTheTarget) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHDESC source = AllocDesc(dbc);
    SQLHDESC target = AllocDesc(dbc);
    std::future<SQLRETURN> copied;
    {
        const std::lock_guard<std::recursive_mutex> target_lock(AsDesc(target)->lock);
        copied = std::async(std::launch::async, [source, target] { return SQLCopyDesc(source, target); });
        EXPECT_EQ(std::future_status::timeout, copied.wait_for(std::chrono::milliseconds(100)));
        // Taking both, the copy holds the source's lock only for a moment before it waits.
        bool source_free = false;
        for (int attempt = 0; attempt < 50 && !source_free; ++attempt) {
            const std::unique_lock<std::recursive_mutex> source_lock(AsDesc(source)->lock, std::try_to_lock);
            source_free = source_lock.owns_lock();
            if (!source_free) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        EXPECT_TRUE(source_free);
    }
    EXPECT_EQ(SQL_SUCCESS, copied.get());
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, source));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, target));
    Disconnect(dbc);
}

// An explicit ARD reaches the base driver as the base driver's own descriptor, so SQLBindCol binds in it, and the
// statement's own implicit ARD as NULL: an app sets it back that way, and unixODBC passes it for an app's NULL to a
// driver that has only SQLSetStmtAttrW. The base driver got the wrapper's DESC both times, and psqlODBC crashed in
// SQLBindCol.
TEST_F(DescriptorTest, SetStmtAttrGivesTheBaseDriverItsOwnArd) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHDESC implicit_ard = GetDesc(stmt, SQL_ATTR_APP_ROW_DESC);
    SQLHDESC ard = AllocDesc(dbc);

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, ard, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, BindColumn(stmt));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, implicit_ard, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, BindColumn(stmt));

    EXPECT_EQ((std::vector<SQLHDESC>{AsDesc(ard)->wrapped_desc, BaseImplicit(stmt, SQL_ATTR_APP_ROW_DESC)}),
              desc_base_driver->bound);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, ard));
    Disconnect(dbc);
}

// A descriptor the statement can't use gets HY017 (another implicit descriptor: its IRD, its APD as the ARD, another
// statement's ARD) or HY024 (another connection's), and nothing reaches the base driver.
TEST_F(DescriptorTest, SetStmtAttrRefusesADescriptorTheStatementCantUse) {
    DBC* dbc = Connect(&base_dbc_);
    DBC* other_dbc = Connect(&other_base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHSTMT other_stmt = AllocStmt(dbc);
    SQLHDESC other_dbc_desc = AllocDesc(other_dbc);
    const std::vector<std::tuple<SQLINTEGER, SQLHDESC, std::string>> refused = {
        {SQL_ATTR_APP_ROW_DESC, GetDesc(stmt, SQL_ATTR_IMP_ROW_DESC), "HY017"},
        {SQL_ATTR_APP_ROW_DESC, GetDesc(stmt, SQL_ATTR_APP_PARAM_DESC), "HY017"},
        {SQL_ATTR_APP_ROW_DESC, GetDesc(other_stmt, SQL_ATTR_APP_ROW_DESC), "HY017"},
        {SQL_ATTR_APP_PARAM_DESC, other_dbc_desc, "HY024"},
    };

    for (const auto& [attribute, desc, state] : refused) {
        EXPECT_EQ(SQL_ERROR, RDS_SQLSetStmtAttr(stmt, attribute, desc, SQL_IS_POINTER));
        ASSERT_NE(nullptr, AsStmt(stmt)->err);
        EXPECT_EQ(state, AsStmt(stmt)->err->sqlstate);
    }

    EXPECT_TRUE(desc_base_driver->desc_sets.empty());
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, other_stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, other_dbc_desc));
    Disconnect(other_dbc);
    Disconnect(dbc);
}

// SQLGetStmtAttr returns the descriptor the app set (the driver managers answer it themselves; without one the app got
// the wrong one), and the implicit descriptor keeps its own base handle. It returned the implicit descriptor and put
// the base driver's answer, the explicit one's base descriptor, in it.
TEST_F(DescriptorTest, GetStmtAttrReturnsTheDescriptorTheAppSet) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHDESC implicit_ard = GetDesc(stmt, SQL_ATTR_APP_ROW_DESC);
    SQLHDESC implicit_apd = GetDesc(stmt, SQL_ATTR_APP_PARAM_DESC);
    SQLHDESC ard = AllocDesc(dbc);
    SQLHDESC apd = AllocDesc(dbc);

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, ard, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, apd, SQL_IS_POINTER));
    EXPECT_EQ(ard, GetDesc(stmt, SQL_ATTR_APP_ROW_DESC));
    EXPECT_EQ(apd, GetDesc(stmt, SQL_ATTR_APP_PARAM_DESC));
    EXPECT_EQ(BaseImplicit(stmt, SQL_ATTR_APP_ROW_DESC), AsDesc(implicit_ard)->wrapped_desc);
    EXPECT_EQ(BaseImplicit(stmt, SQL_ATTR_APP_PARAM_DESC), AsDesc(implicit_apd)->wrapped_desc);

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, SQL_NULL_HDESC, SQL_IS_POINTER));
    EXPECT_EQ(implicit_ard, GetDesc(stmt, SQL_ATTR_APP_ROW_DESC));
    EXPECT_EQ(apd, GetDesc(stmt, SQL_ATTR_APP_PARAM_DESC));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, ard));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, apd));
    Disconnect(dbc);
}

// Freeing an explicit descriptor puts the statements that use it back on their implicit descriptors, as ODBC says, in
// the base driver too. Both kept the freed descriptor, and on a base driver that doesn't detach it (psqlODBC before
// 18.00.0002) the base statements kept its freed base descriptor.
TEST_F(DescriptorTest, FreeingAnExplicitDescriptorPutsItsStatementsBackOnTheirImplicitOnes) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT fetch_stmt = AllocStmt(dbc);
    SQLHSTMT insert_stmt = AllocStmt(dbc);
    SQLHDESC implicit_ard = GetDesc(fetch_stmt, SQL_ATTR_APP_ROW_DESC);
    SQLHDESC implicit_apd = GetDesc(insert_stmt, SQL_ATTR_APP_PARAM_DESC);
    SQLHDESC shared = AllocDesc(dbc);
    // One descriptor as one statement's ARD and the other's APD (the ODBC reference's way to copy rows).
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(fetch_stmt, SQL_ATTR_APP_ROW_DESC, shared, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(insert_stmt, SQL_ATTR_APP_PARAM_DESC, shared, SQL_IS_POINTER));

    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, shared));

    EXPECT_EQ(implicit_ard, GetDesc(fetch_stmt, SQL_ATTR_APP_ROW_DESC));
    EXPECT_EQ(implicit_apd, GetDesc(insert_stmt, SQL_ATTR_APP_PARAM_DESC));
    EXPECT_EQ(SQL_SUCCESS, BindColumn(fetch_stmt));
    EXPECT_EQ(SQL_SUCCESS, BindParameter(insert_stmt));
    EXPECT_EQ((std::vector<SQLHDESC>{BaseImplicit(fetch_stmt, SQL_ATTR_APP_ROW_DESC),
                                     BaseImplicit(insert_stmt, SQL_ATTR_APP_PARAM_DESC)}),
              desc_base_driver->bound);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, insert_stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, fetch_stmt));
    Disconnect(dbc);
}

// After failover or a read/write splitting switch, the statement's new base statement gets the explicit ARD and APD as
// base descriptors on the new base connection, also one set while it had no base statement. It got neither (and
// before that, the wrapper's DESC).
TEST_F(DescriptorTest, NewBaseStatementGetsTheExplicitDescriptorsOnTheNewConnection) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHDESC ard = AllocDesc(dbc);
    SQLHDESC apd = AllocDesc(dbc);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, ard, SQL_IS_POINTER));
    // What failover's reconnect does: the connection's base handles go, and it gets a new base connection.
    odbc_helper_->Disconnect(dbc);
    dbc->wrapped_dbc = &other_base_dbc_;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, apd, SQL_IS_POINTER));

    DefaultPlugin plugin(dbc);
    EXPECT_EQ(SQL_SUCCESS, plugin.Execute(stmt, nullptr, 0));

    ASSERT_NE(nullptr, AsStmt(stmt)->wrapped_stmt);
    const FakeBaseStmt& base_stmt = desc_base_driver->stmts.at(AsStmt(stmt)->wrapped_stmt);
    EXPECT_EQ(AsDesc(ard)->wrapped_desc, base_stmt.ard);
    EXPECT_EQ(AsDesc(apd)->wrapped_desc, base_stmt.apd);
    EXPECT_EQ(&other_base_dbc_, desc_base_driver->descs.at(base_stmt.ard));
    EXPECT_EQ(&other_base_dbc_, desc_base_driver->descs.at(base_stmt.apd));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, ard));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, apd));
    Disconnect(dbc);
}

// A new base statement that can't get the explicit ARD fails the call and is dropped, so the next call tries again,
// instead of running with the implicit ARD.
TEST_F(DescriptorTest, NewBaseStatementWithoutItsExplicitDescriptorIsDropped) {
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHDESC ard = AllocDesc(dbc);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, ard, SQL_IS_POINTER));
    odbc_helper_->Disconnect(dbc);
    dbc->wrapped_dbc = &other_base_dbc_;
    DefaultPlugin plugin(dbc);

    desc_base_driver->fail_desc_allocs = true;
    EXPECT_EQ(SQL_ERROR, plugin.Execute(stmt, nullptr, 0));
    EXPECT_EQ(nullptr, AsStmt(stmt)->wrapped_stmt);
    EXPECT_TRUE(desc_base_driver->stmts.empty());

    desc_base_driver->fail_desc_allocs = false;
    EXPECT_EQ(SQL_SUCCESS, plugin.Execute(stmt, nullptr, 0));
    ASSERT_NE(nullptr, AsStmt(stmt)->wrapped_stmt);
    EXPECT_EQ(AsDesc(ard)->wrapped_desc, desc_base_driver->stmts.at(AsStmt(stmt)->wrapped_stmt).ard);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, ard));
    Disconnect(dbc);
}

// SQLAllocHandle adds a statement or a descriptor to the connection's list under the connection's lock, as
// SQLFreeHandle and failover use the lists, so threads sharing a connection don't race on them. While another thread
// holds the lock (here, the test's), the allocation doesn't change the list and doesn't return; it did both.
TEST_F(DescriptorTest, AllocHandleAddsToTheListsUnderTheConnectionsLock) {
    DBC* dbc = Connect(&base_dbc_);
    for (const SQLSMALLINT type : {SQL_HANDLE_STMT, SQL_HANDLE_DESC}) {
        SCOPED_TRACE(type == SQL_HANDLE_STMT ? "statement" : "descriptor");
        std::future<SQLHANDLE> allocated;
        {
            const std::lock_guard<std::recursive_mutex> lock_guard(dbc->lock);
            allocated = std::async(std::launch::async, [dbc, type] {
                SQLHANDLE handle = SQL_NULL_HANDLE;
                SQLAllocHandle(type, dbc, &handle);
                return handle;
            });
            ASSERT_EQ(std::future_status::timeout, allocated.wait_for(std::chrono::milliseconds(100)));
            EXPECT_TRUE(dbc->stmt_list.empty());
            EXPECT_TRUE(dbc->desc_list.empty());
        }
        const SQLHANDLE handle = allocated.get();
        if (type == SQL_HANDLE_STMT) {
            EXPECT_EQ(std::list<STMT*>{AsStmt(handle)}, dbc->stmt_list);
        } else {
            EXPECT_EQ(std::list<DESC*>{AsDesc(handle)}, dbc->desc_list);
        }
        EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(type, handle));
    }
    Disconnect(dbc);
}

// A descriptor the app leaves for the disconnect to free loses its base descriptor before the base disconnect, and
// only then. psqlODBC before 18.00.0002 frees it in its disconnect, and freeing the connection freed it again.
TEST_F(DescriptorTest, DisconnectFreesTheAppsDescriptorsBeforeTheBaseDisconnect) {
    DBC* dbc = Connect(&base_dbc_);
    AllocDesc(dbc);

    Disconnect(dbc);

    EXPECT_EQ((std::vector<std::string>{"desc", "disconnect"}), desc_base_driver->order);
}

#if UNICODE && !defined(_WIN32)
namespace {
    // An attribute that has the base driver use a binding for more than one row or parameter set, row-wise or at a
    // bind offset: the value that does, the one that keeps one row by column, and whether it's the ARD's (columns).
    struct MultiRowSetting {
        SQLINTEGER attribute;
        SQLULEN value;
        SQLULEN one_row;
        bool rows;
    };

    std::vector<MultiRowSetting> MultiRowSettings(SQLULEN* offset) {
        const auto offset_value = reinterpret_cast<SQLULEN>(offset);
        return {{SQL_ATTR_ROW_ARRAY_SIZE, 2, 1, true},
                {SQL_ROWSET_SIZE, 2, 1, true},
                {SQL_ATTR_ROW_BIND_TYPE, 16, SQL_BIND_BY_COLUMN, true},
                {SQL_ATTR_ROW_BIND_OFFSET_PTR, offset_value, 0, true},
                {SQL_ATTR_PARAMSET_SIZE, 2, 1, false},
                {SQL_ATTR_PARAM_BIND_TYPE, 16, SQL_PARAM_BIND_BY_COLUMN, false},
                {SQL_ATTR_PARAM_BIND_OFFSET_PTR, offset_value, 0, false}};
    }
}  // namespace

// When the widths differ, the base driver gets one-row copies of the SQL_C_WCHAR bindings. While there are copies, an
// array size above 1, row-wise binding or a bind offset (a statement attribute, an ODBC 2 function, or the ARD's or
// APD's header), and SQLSetPos updates and SQLBulkOperations through the column copies are SQL_ERROR with HYC00, and
// the base driver doesn't get them. It got them, and read and wrote rows past the copies. The parameter is bound for
// data at execution: it gets its copy at an execute where its indicator is a length.
TEST_F(DescriptorTest, MultiRowAndPositionedUseOfWideCharacterCopiesIsRefused) {
    env_.use_4_bytes_user_app = true;
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    EXPECT_EQ(SQL_SUCCESS, BindTextColumn(stmt));
    indicator_ = SQL_DATA_AT_EXEC;
    EXPECT_EQ(SQL_SUCCESS, BindTextParameter(stmt));
    SQLULEN offset = 0;
    SQLULEN processed = 0;

    for (const MultiRowSetting& setting : MultiRowSettings(&offset)) {
        EXPECT_EQ(SQL_ERROR, RDS_SQLSetStmtAttr(stmt, setting.attribute, reinterpret_cast<SQLPOINTER>(setting.value), 0))
            << setting.attribute;
        EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err)) << setting.attribute;
    }
    EXPECT_TRUE(desc_base_driver->stmts.at(AsStmt(stmt)->wrapped_stmt).attrs.empty());
    EXPECT_EQ(SQL_ERROR, SQLSetStmtOption(stmt, SQL_ROWSET_SIZE, 2));
    EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
    EXPECT_EQ(SQL_ERROR, SQLParamOptions(stmt, 2, &processed));
    EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
    EXPECT_EQ(SQL_ERROR, SQLSetScrollOptions(stmt, SQL_CONCUR_READ_ONLY, SQL_SCROLL_STATIC, 2));
    EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
    SQLHDESC ard = GetDesc(stmt, SQL_ATTR_APP_ROW_DESC);
    SQLHDESC apd = GetDesc(stmt, SQL_ATTR_APP_PARAM_DESC);
    EXPECT_EQ(SQL_ERROR, RDS_SQLSetDescField(ard, 0, SQL_DESC_ARRAY_SIZE, reinterpret_cast<SQLPOINTER>(2), 0));
    EXPECT_EQ("HYC00", StateOf(AsDesc(ard)->err));
    EXPECT_EQ(SQL_ERROR, RDS_SQLSetDescField(apd, 0, SQL_DESC_BIND_OFFSET_PTR, &offset, 0));
    EXPECT_EQ("HYC00", StateOf(AsDesc(apd)->err));
    EXPECT_EQ(SQL_ERROR, SQLSetPos(stmt, 1, SQL_UPDATE, SQL_LOCK_NO_CHANGE));
    EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
    EXPECT_EQ(SQL_ERROR, SQLBulkOperations(stmt, SQL_ADD));
    EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));

    // One row by column stays fine.
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE, reinterpret_cast<SQLPOINTER>(1), 0));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    Disconnect(dbc);
}

// The other way round: while one of those is set, a SQL_C_WCHAR binding that would get a copy (here a parameter's for
// data at execution) is SQL_ERROR with HYC00 and doesn't reach the base driver. With matched widths there are no
// copies, and the binding is taken.
TEST_F(DescriptorTest, WideCharacterBindingIsRefusedWhileMultiRowUseIsSet) {
    indicator_ = SQL_DATA_AT_EXEC;
    for (const bool four_byte_app : {false, true}) {
        SCOPED_TRACE(four_byte_app ? "4-byte app" : "matched widths");
        env_.use_4_bytes_user_app = four_byte_app;
        DBC* dbc = Connect(&base_dbc_);
        SQLHSTMT stmt = AllocStmt(dbc);
        SQLULEN offset = 0;

        for (const MultiRowSetting& setting : MultiRowSettings(&offset)) {
            SCOPED_TRACE(setting.attribute);
            EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, setting.attribute, reinterpret_cast<SQLPOINTER>(setting.value),
                                                      0));
            const size_t bound = desc_base_driver->bound.size();
            const SQLRETURN ret = setting.rows ? BindTextColumn(stmt) : BindTextParameter(stmt);
            if (four_byte_app) {
                EXPECT_EQ(SQL_ERROR, ret);
                EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
                EXPECT_EQ(bound, desc_base_driver->bound.size());
            } else {
                EXPECT_EQ(SQL_SUCCESS, ret);
            }
            EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, setting.attribute,
                                                      reinterpret_cast<SQLPOINTER>(setting.one_row), 0));
        }
        EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
        Disconnect(dbc);
    }
}

// When the widths differ, a SQL_C_WCHAR binding's copy is one per statement record, so only the statement's implicit
// ARD or APD may point at it: on an explicit one (which other statements can use, and which outlives the statement)
// the binding is SQL_ERROR with HYC00 and doesn't reach the base driver. A binding without a copy stays fine.
TEST_F(DescriptorTest, WideCharacterBindingOnAnExplicitDescriptorIsRefused) {
    env_.use_4_bytes_user_app = true;
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHDESC desc = AllocDesc(dbc);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, desc, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, desc, SQL_IS_POINTER));

    EXPECT_EQ(SQL_ERROR, BindTextColumn(stmt));
    EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
    EXPECT_EQ(SQL_ERROR, BindTextParameter(stmt));
    EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
    EXPECT_TRUE(desc_base_driver->bound.empty());
    EXPECT_EQ(SQL_SUCCESS, BindColumn(stmt));
    EXPECT_EQ(SQL_SUCCESS, BindParameter(stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, desc));
    Disconnect(dbc);
}

// The other way round: while the statement has copies in its implicit ARD or APD, setting an explicit one of that kind,
// or SQLCopyDesc from it (which would point the target at the copies) or into it (which would leave them stale), is
// SQL_ERROR with HYC00 and doesn't reach the base driver. Setting the implicit one back still works.
TEST_F(DescriptorTest, ExplicitOrCopiedDescriptorOverWideCharacterCopiesIsRefused) {
    env_.use_4_bytes_user_app = true;
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHDESC desc = AllocDesc(dbc);
    EXPECT_EQ(SQL_SUCCESS, BindTextColumn(stmt));
    EXPECT_EQ(SQL_SUCCESS, BindTextParameter(stmt));

    for (const SQLINTEGER attribute : {SQL_ATTR_APP_ROW_DESC, SQL_ATTR_APP_PARAM_DESC}) {
        SCOPED_TRACE(attribute);
        EXPECT_EQ(SQL_ERROR, RDS_SQLSetStmtAttr(stmt, attribute, desc, SQL_IS_POINTER));
        EXPECT_EQ("HYC00", StateOf(AsStmt(stmt)->err));
        EXPECT_EQ(SQL_ERROR, SQLCopyDesc(GetDesc(stmt, attribute), desc));
        EXPECT_EQ("HYC00", StateOf(AsDesc(desc)->err));
        EXPECT_EQ(SQL_ERROR, SQLCopyDesc(desc, GetDesc(stmt, attribute)));
        EXPECT_EQ("HYC00", StateOf(AsDesc(GetDesc(stmt, attribute))->err));
    }
    EXPECT_TRUE(desc_base_driver->desc_sets.empty());
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, nullptr, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, nullptr, SQL_IS_POINTER));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, desc));
    Disconnect(dbc);
}

// When the widths differ, an ARD or APD record made SQL_C_WCHAR through SQLSetDescField or SQLSetDescRec, or a
// SQL_C_WCHAR one given a buffer, would have the base driver read and write its own width in the app's buffer, and a
// record SQLBindCol or SQLBindParameter copied would no longer match its copy. These are SQL_ERROR with HYC00 and
// don't reach the base driver. Other types, and the IPD's SQL types, go through.
TEST_F(DescriptorTest, WideRecordsSetThroughAnApplicationDescriptorAreRefused) {
    env_.use_4_bytes_user_app = true;
    DBC* dbc = Connect(&base_dbc_);
    SQLHSTMT stmt = AllocStmt(dbc);
    SQLHDESC ard = GetDesc(stmt, SQL_ATTR_APP_ROW_DESC);
    SQLHDESC apd = GetDesc(stmt, SQL_ATTR_APP_PARAM_DESC);
    SQLHDESC desc = AllocDesc(dbc);
    const auto as_value = [](SQLLEN value) { return reinterpret_cast<SQLPOINTER>(value); };

    for (SQLHDESC app_desc : {ard, apd, desc}) {
        EXPECT_EQ(SQL_ERROR, RDS_SQLSetDescField(app_desc, 2, SQL_DESC_CONCISE_TYPE, as_value(SQL_C_WCHAR), 0));
        EXPECT_EQ("HYC00", StateOf(AsDesc(app_desc)->err));
        EXPECT_EQ(SQL_ERROR, SQLSetDescRec(app_desc, 2, SQL_C_WCHAR, 0, sizeof(text_), 0, 0, text_, &indicator_,
                                           &indicator_));
        EXPECT_EQ("HYC00", StateOf(AsDesc(app_desc)->err));
    }
    // A record the base driver has as SQL_C_WCHAR, as SQLCopyDesc from an IRD can make one.
    desc_base_driver->types[{AsDesc(ard)->wrapped_desc, 3}] = SQL_C_WCHAR;
    EXPECT_EQ(SQL_ERROR, RDS_SQLSetDescField(ard, 3, SQL_DESC_DATA_PTR, text_, 0));
    EXPECT_EQ("HYC00", StateOf(AsDesc(ard)->err));
    EXPECT_EQ(SQL_SUCCESS, BindTextColumn(stmt));
    EXPECT_EQ(SQL_SUCCESS, BindTextParameter(stmt));
    EXPECT_EQ(SQL_ERROR, RDS_SQLSetDescField(ard, 1, SQL_DESC_OCTET_LENGTH, as_value(1024), 0));
    EXPECT_EQ("HYC00", StateOf(AsDesc(ard)->err));
    EXPECT_EQ(SQL_ERROR, SQLSetDescRec(apd, 1, SQL_C_SLONG, 0, 0, 0, 0, &value_, &indicator_, &indicator_));
    EXPECT_EQ("HYC00", StateOf(AsDesc(apd)->err));
    EXPECT_EQ(0, desc_base_driver->record_sets);

    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetDescField(ard, 2, SQL_DESC_CONCISE_TYPE, as_value(SQL_C_SLONG), 0));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetDescField(ard, 2, SQL_DESC_DATA_PTR, &value_, 0));
    EXPECT_EQ(SQL_SUCCESS, SQLSetDescRec(apd, 2, SQL_C_SLONG, 0, 0, 0, 0, &value_, &indicator_, &indicator_));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetDescField(GetDesc(stmt, SQL_ATTR_IMP_PARAM_DESC), 1, SQL_DESC_CONCISE_TYPE,
                                               as_value(SQL_WCHAR), 0));
    EXPECT_EQ(4, desc_base_driver->record_sets);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_DESC, desc));
    Disconnect(dbc);
}
#endif
