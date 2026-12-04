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

// Bound SQL_C_WCHAR columns and parameters when the app's and the base driver's SQLWCHARs differ (an iODBC app's is 4
// bytes), over a fake base driver that reads and writes them in its own width.

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"

#if UNICODE && !defined(_WIN32)
namespace {
    struct BaseBinding {
        SQLSMALLINT type = 0;
        SQLSMALLINT io_type = SQL_PARAM_INPUT;
        SQLPOINTER value = nullptr;
        SQLLEN buffer_length = 0;
        SQLLEN* indicator = nullptr;
    };

    // What the base driver has bound, what it read from the input parameters when the statement last ran (as UTF-8),
    // and the value it writes into the output parameters.
    struct FakeBase {
        bool four_byte = false;
        std::map<SQLUSMALLINT, BaseBinding> columns;
        std::map<SQLUSMALLINT, BaseBinding> params;
        std::map<SQLUSMALLINT, std::string> read;
        std::map<SQLUSMALLINT, SQLLEN> read_indicator;
        std::string output;
    };
    FakeBase g_base;

    size_t BaseCharSize() {
        return g_base.four_byte ? sizeof(SQLTCHAR) * 2 : sizeof(SQLTCHAR);
    }

    // The base driver's text: length bytes of it, or to its NUL for SQL_NTS.
    std::string BaseText(SQLPOINTER text, SQLLEN length) {
        const SQLLEN chars = length == SQL_NTS ? SQL_NTS : length / static_cast<SQLLEN>(BaseCharSize());
        return ConvertUserAppToUTF8(g_base.four_byte, static_cast<SQLTCHAR*>(text), static_cast<SQLINTEGER>(chars));
    }

    // As psqlODBC: as many of its characters as the buffer holds with a NUL, the whole value's length, and
    // SQL_SUCCESS_WITH_INFO when it cut the value.
    SQLRETURN WriteBaseValue(const std::string& utf8, const BaseBinding& binding) {
        const size_t room = binding.buffer_length > 0 ? static_cast<size_t>(binding.buffer_length) / BaseCharSize() : 0;
        const size_t chars = CopyUTF8ToAppChars(utf8, binding.value, room, g_base.four_byte);
        *binding.indicator = static_cast<SQLLEN>(chars * BaseCharSize());
        return chars < room ? SQL_SUCCESS : SQL_SUCCESS_WITH_INFO;
    }

    SQLRETURN RunStatement() {
        g_base.read.clear();
        g_base.read_indicator.clear();
        SQLRETURN ret = SQL_SUCCESS;
        for (const auto& [number, param] : g_base.params) {
            const SQLLEN indicator = param.indicator != nullptr ? *param.indicator : SQL_NTS;
            if (param.type != SQL_C_WCHAR) {
                continue;
            }
            if (param.io_type != SQL_PARAM_OUTPUT) {
                g_base.read_indicator[number] = indicator;
                if (indicator >= 0 || indicator == SQL_NTS) {
                    g_base.read[number] = BaseText(param.value, indicator);
                }
            }
            if (param.io_type != SQL_PARAM_INPUT && !g_base.output.empty()
                && WriteBaseValue(g_base.output, param) != SQL_SUCCESS) {
                ret = SQL_SUCCESS_WITH_INFO;
            }
        }
        return ret;
    }

    SQLRETURN FakeBindCol(SQLHSTMT /*stmt*/, SQLUSMALLINT column, SQLSMALLINT type, SQLPOINTER value, SQLLEN length,
                          SQLLEN* indicator) {
        g_base.columns[column] = {.type = type, .value = value, .buffer_length = length, .indicator = indicator};
        return SQL_SUCCESS;
    }

    SQLRETURN FakeBindParameter(SQLHSTMT /*stmt*/, SQLUSMALLINT number, SQLSMALLINT io_type, SQLSMALLINT type,
                                SQLSMALLINT /*param_type*/, SQLULEN /*size*/, SQLSMALLINT /*digits*/, SQLPOINTER value,
                                SQLLEN length, SQLLEN* indicator) {
        g_base.params[number] = {
            .type = type, .io_type = io_type, .value = value, .buffer_length = length, .indicator = indicator};
        return SQL_SUCCESS;
    }

    SQLRETURN FakeExecute(SQLHSTMT /*stmt*/) {
        return RunStatement();
    }

    SQLRETURN FakeExecDirect(SQLHSTMT /*stmt*/, SQLTCHAR* /*text*/, SQLINTEGER /*length*/) {
        return RunStatement();
    }

    SQLRETURN FakeFetch(SQLHSTMT /*stmt*/) {
        return SQL_SUCCESS;
    }

    template <typename Function>
    RdsPlatform::FuncHandle AsFuncHandle(Function* function) {
        return reinterpret_cast<RdsPlatform::FuncHandle>(function);
    }

    // No path: its SQLWCHAR width is its own, not shared with other tests' loaders.
    class FakeBaseLoader : public RdsLibLoader {
    public:
        RdsPlatform::FuncHandle GetFunction(const std::string& name) override {
            static const std::map<std::string_view, RdsPlatform::FuncHandle> FUNCTIONS = {
                {RdsFuncNames::BindCol, AsFuncHandle(&FakeBindCol)},
                {RdsFuncNames::BindParameter, AsFuncHandle(&FakeBindParameter)},
                {RdsFuncNames::Execute, AsFuncHandle(&FakeExecute)},
                {RdsFuncNames::ExecDirect, AsFuncHandle(&FakeExecDirect)},
                {RdsFuncNames::Fetch, AsFuncHandle(&FakeFetch)},
            };
            const auto found = FUNCTIONS.find(name);
            return found != FUNCTIONS.end() ? found->second : nullptr;
        }
    };

    // The text the wrapper wrote into an app's buffer, to its NUL.
    std::string AppText(void* buffer, bool four_byte_app) {
        return ConvertUserAppToUTF8(four_byte_app, static_cast<SQLTCHAR*>(buffer), SQL_NTS);
    }
}  // namespace

// A connected statement over the fake base driver, through the default plugin.
class WcharBindingTest : public testing::Test {
protected:
    ENV env_;
    DBC dbc_;
    STMT stmt_;
    int base_dbc_ = 0;
    int base_stmt_ = 0;
    std::unique_ptr<DefaultPlugin> chain_;

    void SetUp() override {
        g_base = {};
        env_.driver_lib_loader = std::make_shared<FakeBaseLoader>();
        dbc_.env = &env_;
        dbc_.wrapped_dbc = &base_dbc_;
        dbc_.plugin_service = std::make_shared<PluginService>(env_.driver_lib_loader, &env_,
                                                              std::map<std::string, std::string>{});
        chain_ = std::make_unique<DefaultPlugin>(&dbc_);
        dbc_.plugin_head = chain_.get();
        stmt_.dbc = &dbc_;
        stmt_.wrapped_stmt = &base_stmt_;
    }

    // The app's and the base driver's SQLWCHAR: true for 4 bytes.
    void UseWidths(bool four_byte_app, bool four_byte_base) {
        env_.use_4_bytes_user_app = four_byte_app;
        env_.driver_lib_loader->SetUse4BytesBaseDriver(four_byte_base);
        g_base.four_byte = four_byte_base;
    }
};

// A NULL indicator means a NUL-terminated value (it was length 0, so ''), and SQL_DEFAULT_PARAM and SQL_COLUMN_IGNORE
// reach the base driver as they are (they were sent as SQL_NTS text).
TEST_F(WcharBindingTest, BoundParameter_FourByteApp_NullIndicatorIsNtsAndDefaultOrIgnoreGoThrough) {
    UseWidths(true, false);
    std::u32string value = U"abc";
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0, value.data(),
                                            16, nullptr));
    ASSERT_EQ(SQL_SUCCESS, SQLExecute(&stmt_));
    EXPECT_EQ("abc", g_base.read[1]);
    for (const SQLLEN special : {static_cast<SQLLEN>(SQL_DEFAULT_PARAM), static_cast<SQLLEN>(SQL_COLUMN_IGNORE)}) {
        SQLLEN indicator = special;
        ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0,
                                                value.data(), 16, &indicator));
        ASSERT_EQ(SQL_SUCCESS, SQLExecute(&stmt_));
        EXPECT_EQ(special, g_base.read_indicator[1]);
    }
}

// A BufferLength of 0, common for an input parameter, is converted too: the base driver got the app's UTF-32 buffer
// and read "a".
TEST_F(WcharBindingTest, BoundParameter_FourByteApp_ZeroBufferLengthIsConverted) {
    UseWidths(true, false);
    std::u32string value = U"abc";
    SQLLEN indicator = SQL_NTS;
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0, value.data(),
                                            0, &indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLExecute(&stmt_));
    EXPECT_EQ("abc", g_base.read[1]);
}

// SQLExecDirect converts the bound parameters as SQLExecute does: the base driver read the wrapper's empty copy.
TEST_F(WcharBindingTest, BoundParameter_FourByteApp_ConvertedForExecDirect) {
    UseWidths(true, false);
    std::u32string value = U"abc";
    SQLLEN indicator = 12;
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0, value.data(),
                                            16, &indicator));
    std::u32string text = U"SELECT ?";
    ASSERT_EQ(SQL_SUCCESS, RDS_SQLExecDirect(&stmt_, reinterpret_cast<SQLTCHAR*>(text.data()), SQL_NTS));
    EXPECT_EQ("abc", g_base.read[1]);
}

// An input/output parameter of a 2-byte app over a 4-byte base driver is rebound with the copy's size: with the app's
// 16 bytes the base driver had room for 3 of its characters, where the app's buffer holds 7.
TEST_F(WcharBindingTest, BoundParameter_TwoByteAppFourByteBase_InputOutputRebindsWithTheCopysSize) {
    UseWidths(false, true);
    g_base.output = "abcdefghij";
    std::u16string value = u"x";
    value.resize(8);
    SQLLEN indicator = SQL_NTS;
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT_OUTPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0,
                                            value.data(), 16, &indicator));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(&stmt_)));
    EXPECT_EQ("x", g_base.read[1]);
    EXPECT_EQ("abcdefg", AppText(value.data(), false));
    EXPECT_EQ(20, indicator);
}

// A rebind to another type drops the column's and the parameter's copy: each fetch wrote the copy into the app's old
// buffer, and each execute bound the old copy over the new binding.
TEST_F(WcharBindingTest, Rebind_DropsTheOldCopy) {
    UseWidths(true, false);
    std::u32string old_value = U"ZZZ";
    SQLLEN old_indicator = SQL_NTS;
    SQLINTEGER number = 0;
    SQLLEN number_indicator = 0;
    ASSERT_EQ(SQL_SUCCESS, SQLBindCol(&stmt_, 1, SQL_C_WCHAR, old_value.data(), 16, &old_indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLBindCol(&stmt_, 1, SQL_C_SLONG, &number, 0, &number_indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLFetch(&stmt_));
    EXPECT_EQ(U"ZZZ", old_value);
    EXPECT_EQ(SQL_NTS, old_indicator);

    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0,
                                            old_value.data(), 16, &old_indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &number, 0,
                                            &number_indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLExecute(&stmt_));
    EXPECT_EQ(&number, g_base.params[1].value);
}

// With both SQLWCHARs 4 bytes (an iODBC app over a base driver built for iODBC) there's nothing to convert: the base
// driver gets the app's buffers as they are.
TEST_F(WcharBindingTest, MatchedWidths_BindTheAppsBuffersAsTheyAre) {
    UseWidths(true, true);
    std::u32string value = U"abc";
    SQLLEN indicator = SQL_NTS;
    ASSERT_EQ(SQL_SUCCESS, SQLBindCol(&stmt_, 1, SQL_C_WCHAR, value.data(), 16, &indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0, value.data(),
                                            16, &indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLExecute(&stmt_));
    EXPECT_EQ(value.data(), g_base.columns[1].value);
    EXPECT_EQ(value.data(), g_base.params[1].value);
    EXPECT_EQ("abc", g_base.read[1]);
}

#endif
