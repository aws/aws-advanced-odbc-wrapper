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

// Bound SQL_C_WCHAR columns and parameters, and the strings the base driver returns, when the app's and the base
// driver's SQLWCHARs differ (an iODBC app's is 4 bytes), over a fake base driver that reads and writes them in its own
// width.

#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"

#if UNICODE && !defined(_WIN32)
namespace {
    const std::string EMOJI = "\xF0\x9F\x98\x80";  // U+1F600, outside the BMP

    struct BaseBinding {
        SQLSMALLINT type = 0;
        SQLSMALLINT io_type = SQL_PARAM_INPUT;
        SQLPOINTER value = nullptr;
        SQLLEN buffer_length = 0;
        SQLLEN* indicator = nullptr;
    };

    // What the base driver has bound, what it read from the input parameters when the statement last ran (as UTF-8),
    // the values it writes into the output parameters and the columns, and whether it has asked for the
    // data-at-execution parameter's data.
    struct FakeBase {
        bool four_byte = false;
        std::map<SQLUSMALLINT, BaseBinding> columns;
        std::map<SQLUSMALLINT, BaseBinding> params;
        std::map<SQLUSMALLINT, std::string> read;
        std::map<SQLUSMALLINT, SQLLEN> read_indicator;
        std::string output;
        std::string column_value;
        bool data_asked = false;
        std::string text;  // what its string functions return
        int string_calls = 0;
        bool diag_records_by_room = false;  // SQLGetDiagRec as psqlODBC's, below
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

    SQLPOINTER DataAtExecParam() {
        for (const auto& [number, param] : g_base.params) {
            if (param.indicator != nullptr && *param.indicator == SQL_DATA_AT_EXEC) {
                return param.value;
            }
        }
        return nullptr;
    }

    // With a data-at-execution parameter, an execute waits for its data.
    SQLRETURN StartStatement() {
        if (DataAtExecParam() != nullptr) {
            g_base.data_asked = false;
            return SQL_NEED_DATA;
        }
        return RunStatement();
    }

    // Asks for the data once, then runs the statement.
    SQLRETURN FakeParamData(SQLHSTMT /*stmt*/, SQLPOINTER* value) {
        if (!g_base.data_asked) {
            g_base.data_asked = true;
            *value = DataAtExecParam();
            return SQL_NEED_DATA;
        }
        return RunStatement();
    }

    // Data at execution of its own.
    SQLRETURN FakeSetPos(SQLHSTMT /*stmt*/, SQLSETPOSIROW /*row*/, SQLUSMALLINT /*operation*/, SQLUSMALLINT /*lock*/) {
        g_base.data_asked = false;
        return SQL_NEED_DATA;
    }

    SQLRETURN FakeBulkOperations(SQLHSTMT /*stmt*/, SQLSMALLINT /*operation*/) {
        g_base.data_asked = false;
        return SQL_NEED_DATA;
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
        return StartStatement();
    }

    SQLRETURN FakeExecDirect(SQLHSTMT /*stmt*/, SQLTCHAR* /*text*/, SQLINTEGER /*length*/) {
        return StartStatement();
    }

    SQLRETURN FakeFetch(SQLHSTMT /*stmt*/) {
        SQLRETURN ret = SQL_SUCCESS;
        for (const auto& [number, column] : g_base.columns) {
            if (column.type == SQL_C_WCHAR && WriteBaseValue(g_base.column_value, column) != SQL_SUCCESS) {
                ret = SQL_SUCCESS_WITH_INFO;
            }
        }
        return ret;
    }

    SQLRETURN FakePutData(SQLHSTMT /*stmt*/, SQLPOINTER /*data*/, SQLLEN /*length*/) {
        return SQL_SUCCESS;
    }

    // As psqlODBC: as much of the text as the buffer holds with a NUL, its whole length, and SQL_SUCCESS_WITH_INFO
    // when it cut it. BufferLength and the length count its characters, or bytes of them with in_bytes.
    template <typename Length>
    SQLRETURN WriteBaseString(SQLPOINTER out, SQLLEN buffer_length, Length* length, bool in_bytes) {
        ++g_base.string_calls;
        const size_t unit = in_bytes ? BaseCharSize() : 1;
        const size_t room = buffer_length > 0 ? static_cast<size_t>(buffer_length) / unit : 0;
        const size_t chars = CopyUTF8ToAppChars(g_base.text, out, room, g_base.four_byte);
        if (length != nullptr) {
            *length = static_cast<Length>(chars * unit);
        }
        return out == nullptr || chars < room ? SQL_SUCCESS : SQL_SUCCESS_WITH_INFO;
    }

    SQLRETURN FakeDescribeCol(SQLHSTMT /*stmt*/, SQLUSMALLINT /*column*/, SQLTCHAR* name, SQLSMALLINT buffer_length,
                              SQLSMALLINT* length, SQLSMALLINT* /*type*/, SQLULEN* /*size*/, SQLSMALLINT* /*digits*/,
                              SQLSMALLINT* /*nullable*/) {
        return WriteBaseString(name, buffer_length, length, false);
    }

    SQLRETURN FakeGetCursorName(SQLHSTMT /*stmt*/, SQLTCHAR* name, SQLSMALLINT buffer_length, SQLSMALLINT* length) {
        return WriteBaseString(name, buffer_length, length, false);
    }

    SQLRETURN FakeGetDescRec(SQLHDESC /*desc*/, SQLSMALLINT /*record*/, SQLTCHAR* name, SQLSMALLINT buffer_length,
                             SQLSMALLINT* length, SQLSMALLINT* /*type*/, SQLSMALLINT* /*subtype*/, SQLLEN* /*octets*/,
                             SQLSMALLINT* /*precision*/, SQLSMALLINT* /*scale*/, SQLSMALLINT* /*nullable*/) {
        return WriteBaseString(name, buffer_length, length, false);
    }

    SQLRETURN FakeNativeSql(SQLHDBC /*dbc*/, SQLTCHAR* /*in*/, SQLINTEGER /*in_length*/, SQLTCHAR* out,
                            SQLINTEGER buffer_length, SQLINTEGER* length) {
        return WriteBaseString(out, buffer_length, length, false);
    }

    SQLRETURN FakeGetDiagRec(SQLSMALLINT /*type*/, SQLHANDLE /*handle*/, SQLSMALLINT /*record*/, SQLTCHAR* /*state*/,
                             SQLINTEGER* /*native*/, SQLTCHAR* message, SQLSMALLINT buffer_length, SQLSMALLINT* length) {
        if (g_base.diag_records_by_room && buffer_length > 0) {
            // psqlODBC splits a message into records of the first request's room, less the NUL
            const std::string whole = g_base.text;
            g_base.text = whole.substr(0, static_cast<size_t>(buffer_length) - 1);
            const SQLRETURN ret = WriteBaseString(message, buffer_length, length, false);
            g_base.text = whole;
            return ret;
        }
        return WriteBaseString(message, buffer_length, length, false);
    }

    SQLRETURN FakeGetConnectAttr(SQLHDBC /*dbc*/, SQLINTEGER /*attribute*/, SQLPOINTER value, SQLINTEGER buffer_length,
                                 SQLINTEGER* length) {
        return WriteBaseString(value, buffer_length, length, true);
    }

    SQLRETURN FakeGetDescField(SQLHDESC /*desc*/, SQLSMALLINT /*record*/, SQLSMALLINT /*field*/, SQLPOINTER value,
                               SQLINTEGER buffer_length, SQLINTEGER* length) {
        return WriteBaseString(value, buffer_length, length, true);
    }

    SQLRETURN FakeGetInfo(SQLHDBC /*dbc*/, SQLUSMALLINT /*type*/, SQLPOINTER value, SQLSMALLINT buffer_length,
                          SQLSMALLINT* length) {
        return WriteBaseString(value, buffer_length, length, true);
    }

    SQLRETURN FakeGetDiagField(SQLSMALLINT /*type*/, SQLHANDLE /*handle*/, SQLSMALLINT /*record*/,
                               SQLSMALLINT /*field*/, SQLPOINTER value, SQLSMALLINT buffer_length,
                               SQLSMALLINT* length) {
        return WriteBaseString(value, buffer_length, length, true);
    }

    SQLRETURN FakeColAttribute(SQLHSTMT /*stmt*/, SQLUSMALLINT /*column*/, SQLUSMALLINT /*field*/, SQLPOINTER value,
                               SQLSMALLINT buffer_length, SQLSMALLINT* length, SQLLEN* /*numeric*/) {
        return WriteBaseString(value, buffer_length, length, true);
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
                {RdsFuncNames::PutData, AsFuncHandle(&FakePutData)},
                {RdsFuncNames::ParamData, AsFuncHandle(&FakeParamData)},
                {RdsFuncNames::SetPos, AsFuncHandle(&FakeSetPos)},
                {RdsFuncNames::BulkOperations, AsFuncHandle(&FakeBulkOperations)},
                {RdsFuncNames::DescribeCol, AsFuncHandle(&FakeDescribeCol)},
                {RdsFuncNames::GetCursorName, AsFuncHandle(&FakeGetCursorName)},
                {RdsFuncNames::GetDescRec, AsFuncHandle(&FakeGetDescRec)},
                {RdsFuncNames::NativeSql, AsFuncHandle(&FakeNativeSql)},
                {RdsFuncNames::GetDiagRec, AsFuncHandle(&FakeGetDiagRec)},
                {RdsFuncNames::GetConnectAttr, AsFuncHandle(&FakeGetConnectAttr)},
                {RdsFuncNames::GetDescField, AsFuncHandle(&FakeGetDescField)},
                {RdsFuncNames::GetInfo, AsFuncHandle(&FakeGetInfo)},
                {RdsFuncNames::GetDiagField, AsFuncHandle(&FakeGetDiagField)},
                {RdsFuncNames::ColAttribute, AsFuncHandle(&FakeColAttribute)},
            };
            const auto found = FUNCTIONS.find(name);
            return found != FUNCTIONS.end() ? found->second : nullptr;
        }
    };

    // The text the wrapper wrote into an app's buffer, to its NUL.
    std::string AppText(void* buffer, bool four_byte_app) {
        return ConvertUserAppToUTF8(four_byte_app, static_cast<SQLTCHAR*>(buffer), SQL_NTS);
    }

    // A value the base driver writes, the app's BufferLength, and what the app gets.
    struct ValueCase {
        std::string value;
        SQLLEN buffer_length;
        std::string expected;
        SQLLEN expected_length;
        SQLRETURN expected_ret;
    };

    // For a 4-byte app: 7 code points (8 UTF-16 units) fill its 32 bytes with a NUL, and its 16 bytes cut "abcdef",
    // whole in the wrapper's copy, to "abc" with 01004.
    std::vector<ValueCase> FourByteAppCases() {
        return {{"abcdef" + EMOJI, 32, "abcdef" + EMOJI, 28, SQL_SUCCESS},
                {"abcdef", 16, "abc", 24, SQL_SUCCESS_WITH_INFO}};
    }
}  // namespace

// A connected statement over the fake base driver, through the default plugin.
class WcharBindingTest : public testing::Test {
protected:
    ENV env_;
    DBC dbc_;
    STMT stmt_;
    DESC desc_{};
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
        OdbcHelper::SetWrappedStmt(&stmt_, &base_stmt_);
        desc_.dbc = &dbc_;
        desc_.wrapped_desc = &base_stmt_;
    }

    // The app's and the base driver's SQLWCHAR: true for 4 bytes.
    void UseWidths(bool four_byte_app, bool four_byte_base) {
        env_.use_4_bytes_user_app = four_byte_app;
        env_.driver_lib_loader->SetUse4BytesBaseDriver(four_byte_base);
        g_base.four_byte = four_byte_base;
    }

    // A function that returns a string of the base driver's, and the wrapper's record for a cut only its conversion
    // made (none for the diagnostic functions).
    struct StringCall {
        std::string name;
        std::function<SQLRETURN(SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length)> call;
        std::unique_ptr<ErrInfo>* err;
    };

    template <typename Call>
    static SQLRETURN WithShortLength(SQLINTEGER* length, const Call& call) {
        SQLSMALLINT short_length = static_cast<SQLSMALLINT>(*length);
        const SQLRETURN ret = call(&short_length);
        *length = short_length;
        return ret;
    }

    void ClearErrors() {
        dbc_.err.reset();
        stmt_.err.reset();
        desc_.err.reset();
    }

    // BufferLength and the length count characters.
    std::vector<StringCall> NameCalls() {
        return {
            {"SQLDescribeCol",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return WithShortLength(length, [&](SQLSMALLINT* name_length) {
                     return RDS_SQLDescribeCol(&stmt_, 1, static_cast<SQLTCHAR*>(out),
                                               static_cast<SQLSMALLINT>(buffer_length), name_length, nullptr, nullptr,
                                               nullptr, nullptr);
                 });
             },
             &stmt_.err},
            {"SQLGetCursorName",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return WithShortLength(length, [&](SQLSMALLINT* name_length) {
                     return RDS_SQLGetCursorName(&stmt_, static_cast<SQLTCHAR*>(out),
                                                 static_cast<SQLSMALLINT>(buffer_length), name_length);
                 });
             },
             &stmt_.err},
            {"SQLGetDescRec",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return WithShortLength(length, [&](SQLSMALLINT* name_length) {
                     return RDS_SQLGetDescRec(&desc_, 1, static_cast<SQLTCHAR*>(out),
                                              static_cast<SQLSMALLINT>(buffer_length), name_length, nullptr, nullptr,
                                              nullptr, nullptr, nullptr, nullptr);
                 });
             },
             &desc_.err},
            {"SQLNativeSql",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return RDS_SQLNativeSql(&dbc_, nullptr, SQL_NTS, static_cast<SQLTCHAR*>(out), buffer_length, length);
             },
             &dbc_.err},
            {"SQLGetDiagRec",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return WithShortLength(length, [&](SQLSMALLINT* text_length) {
                     return RDS_SQLGetDiagRec(SQL_HANDLE_STMT, &stmt_, 1, nullptr, nullptr, static_cast<SQLTCHAR*>(out),
                                              static_cast<SQLSMALLINT>(buffer_length), text_length, false);
                 });
             },
             nullptr},
        };
    }

    // BufferLength and the length count bytes.
    std::vector<StringCall> ValueCalls() {
        return {
            {"SQLGetConnectAttr",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return RDS_SQLGetConnectAttr(&dbc_, SQL_ATTR_CURRENT_CATALOG, out, buffer_length, length);
             },
             &dbc_.err},
            {"SQLGetDescField",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return RDS_SQLGetDescField(&desc_, 1, SQL_DESC_NAME, out, buffer_length, length);
             },
             &desc_.err},
            {"SQLGetInfo",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return WithShortLength(length, [&](SQLSMALLINT* info_length) {
                     return RDS_SQLGetInfo(&dbc_, SQL_DBMS_NAME, out, static_cast<SQLSMALLINT>(buffer_length),
                                           info_length);
                 });
             },
             &dbc_.err},
            {"SQLGetDiagField",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return WithShortLength(length, [&](SQLSMALLINT* field_length) {
                     return RDS_SQLGetDiagField(SQL_HANDLE_DBC, &dbc_, 1, SQL_DIAG_MESSAGE_TEXT, out,
                                                static_cast<SQLSMALLINT>(buffer_length), field_length);
                 });
             },
             nullptr},
            {"SQLColAttribute",
             [this](SQLPOINTER out, SQLINTEGER buffer_length, SQLINTEGER* length) {
                 return WithShortLength(length, [&](SQLSMALLINT* attribute_length) {
                     return RDS_SQLColAttribute(&stmt_, 1, SQL_DESC_NAME, out, static_cast<SQLSMALLINT>(buffer_length),
                                                attribute_length, nullptr);
                 });
             },
             &stmt_.err},
        };
    }

    // Each call gets text into an app's buffer of room characters (16 in all, to see what is written past them). The
    // app gets expected and its length in characters, also for a call without a buffer, and the call returns
    // expected_ret: with a cut, also the wrapper's 01004 when it posts one.
    template <typename AppChar>
    void ExpectString(const std::vector<StringCall>& calls, bool in_bytes, const std::string& text, SQLINTEGER room,
                      const std::string& expected, SQLINTEGER expected_chars, SQLRETURN expected_ret) {
        const SQLINTEGER unit = in_bytes ? static_cast<SQLINTEGER>(sizeof(AppChar)) : 1;
        g_base.text = text;
        for (const StringCall& c : calls) {
            ClearErrors();
            std::basic_string<AppChar> out(16, AppChar{'Z'});
            SQLINTEGER length = 0;
            EXPECT_EQ(expected_ret, c.call(out.data(), room * unit, &length)) << c.name;
            EXPECT_EQ(expected, AppText(out.data(), sizeof(AppChar) == 4)) << c.name;
            EXPECT_EQ(std::basic_string<AppChar>(16 - room, AppChar{'Z'}), out.substr(room)) << c.name;
            EXPECT_EQ(expected_chars * unit, length) << c.name;
            if (expected_ret == SQL_SUCCESS_WITH_INFO && c.err != nullptr) {
                EXPECT_TRUE(*c.err != nullptr && (*c.err)->sqlstate == "01004") << c.name;
            }

            EXPECT_EQ(SQL_SUCCESS, c.call(nullptr, 0, &length)) << c.name;
            EXPECT_EQ(expected_chars * unit, length) << c.name;
        }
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

// A 4-byte app's bound column fills its buffer in whole code points with a NUL and gets the whole value's length in
// its bytes. It was cut at 3 code points (the room was counted in UTF-16 units), its length was its UTF-16 units times
// 4, and a cut returned SQL_SUCCESS.
TEST_F(WcharBindingTest, BoundColumn_FourByteApp_FillsTheBufferAndReportsTheCut) {
    UseWidths(true, false);
    for (const ValueCase& c : FourByteAppCases()) {
        g_base.column_value = c.value;
        std::u32string target(8, U'Z');
        SQLLEN length = 0;
        ASSERT_EQ(SQL_SUCCESS, SQLBindCol(&stmt_, 1, SQL_C_WCHAR, target.data(), c.buffer_length, &length));
        EXPECT_EQ(c.expected_ret, SQLFetch(&stmt_)) << c.value;
        EXPECT_EQ(c.expected, AppText(target.data(), true)) << c.value;
        EXPECT_EQ(c.expected_length, length) << c.value;
    }
    ASSERT_NE(nullptr, stmt_.err);
    EXPECT_EQ("01004", stmt_.err->sqlstate);
}

// A 2-byte app's column over a 4-byte base driver is bound with the copy's size: with the app's 16 bytes the base
// driver had room for 3 of its characters where the app's buffer holds 7. A value the base driver cut in the copy gets
// its whole length: "abcdef" is 12 bytes for the app, not the 2 of the "a" its 4 bytes hold, and a BufferLength of 0
// gets 6 bytes for "abc", not the base driver's 12. The base driver's warning is its own.
TEST_F(WcharBindingTest, BoundColumn_TwoByteAppFourByteBase_BoundWithTheCopysSizeAndGetsTheWholeLength) {
    UseWidths(false, true);
    for (const ValueCase& c : {ValueCase{"abcdefg", 16, "abcdefg", 14, SQL_SUCCESS},
                               ValueCase{"abcdef", 4, "a", 12, SQL_SUCCESS_WITH_INFO},
                               ValueCase{"abc", 0, "ZZZZZZZZ", 6, SQL_SUCCESS_WITH_INFO}}) {
        g_base.column_value = c.value;
        std::u16string target(8, u'Z');
        SQLLEN length = 0;
        ASSERT_EQ(SQL_SUCCESS, SQLBindCol(&stmt_, 1, SQL_C_WCHAR, target.data(), c.buffer_length, &length));
        EXPECT_EQ(c.expected_ret, SQLFetch(&stmt_)) << c.value;
        EXPECT_EQ(c.expected, AppText(target.data(), false)) << c.value;
        EXPECT_EQ(c.expected_length, length) << c.value;
    }
    EXPECT_EQ(nullptr, stmt_.err);
}

// Text outside the BMP from a 4-byte base driver comes back whole: the conversion to UTF-16 had room for as many units
// as the base driver's code points, and U+1F600 U+1F600 "b" came back as U+1F600.
TEST_F(WcharBindingTest, BoundColumn_TwoByteAppFourByteBase_ValueOutsideTheBmpComesBackWhole) {
    UseWidths(false, true);
    g_base.column_value = EMOJI + EMOJI + "b";
    std::u16string target(16, u'Z');
    SQLLEN length = 0;
    ASSERT_EQ(SQL_SUCCESS, SQLBindCol(&stmt_, 1, SQL_C_WCHAR, target.data(), 32, &length));
    EXPECT_EQ(SQL_SUCCESS, SQLFetch(&stmt_));
    EXPECT_EQ(g_base.column_value, AppText(target.data(), false));
    EXPECT_EQ(10, length);
}

// An output parameter comes back as a bound column does, after SQLExecute and after SQLExecDirect, which didn't copy
// it back.
TEST_F(WcharBindingTest, BoundParameter_FourByteApp_OutputFillsTheBufferAfterExecuteAndExecDirect) {
    UseWidths(true, false);
    std::u32string text = U"{call p(?)}";
    for (const bool direct : {false, true}) {
        for (const ValueCase& c : FourByteAppCases()) {
            g_base.output = c.value;
            std::u32string out(8, U'Z');
            SQLLEN indicator = 0;
            ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_OUTPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0,
                                                    out.data(), c.buffer_length, &indicator));
            const SQLRETURN ret = direct ? RDS_SQLExecDirect(&stmt_, reinterpret_cast<SQLTCHAR*>(text.data()), SQL_NTS)
                                         : SQLExecute(&stmt_);
            EXPECT_EQ(c.expected_ret, ret) << direct << c.value;
            EXPECT_EQ(c.expected, AppText(out.data(), true)) << direct << c.value;
            EXPECT_EQ(c.expected_length, indicator) << direct << c.value;
        }
    }
}

// An output parameter bound with a BufferLength of 0, for its length: the base driver gets a copy with room for one of
// its characters and a NUL, the app's buffer gets nothing, and the length is in the app's bytes (it was the base
// driver's).
TEST_F(WcharBindingTest, BoundParameter_TwoByteAppFourByteBase_OutputWithZeroBufferLengthGetsItsLength) {
    UseWidths(false, true);
    g_base.output = "abc";
    std::u16string out = u"Z";
    SQLLEN indicator = 0;
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_OUTPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0, out.data(), 0,
                                            &indicator));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(&stmt_)));
    EXPECT_EQ(u"Z", out);
    EXPECT_EQ(6, indicator);
}

// With another parameter's data at execution, the output parameter comes back after the SQLParamData that runs the
// statement; SQLExecute returns SQL_NEED_DATA, and only it copied back. The SQLParamData of SQLSetPos's or
// SQLBulkOperations's own data at execution copies nothing back, also after an execute's SQL_NEED_DATA was left (in an
// app the driver manager's SQLCancel and a new cursor come between them).
TEST_F(WcharBindingTest, BoundParameter_OutputCopiedBackAfterTheParamDataThatRunsTheStatement) {
    UseWidths(true, false);
    g_base.output = "out";
    std::u32string token = U"T";
    SQLLEN token_indicator = SQL_DATA_AT_EXEC;
    std::u32string out(8, U'Z');
    SQLLEN indicator = 0;
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 1, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0, token.data(),
                                            8, &token_indicator));
    ASSERT_EQ(SQL_SUCCESS, SQLBindParameter(&stmt_, 2, SQL_PARAM_OUTPUT, SQL_C_WCHAR, SQL_VARCHAR, 10, 0, out.data(),
                                            32, &indicator));
    ASSERT_EQ(SQL_NEED_DATA, SQLExecute(&stmt_));
    SQLPOINTER asked = nullptr;
    ASSERT_EQ(SQL_NEED_DATA, SQLParamData(&stmt_, &asked));
    EXPECT_EQ(static_cast<SQLPOINTER>(token.data()), asked);
    std::u32string data = U"in";
    ASSERT_EQ(SQL_SUCCESS, SQLPutData(&stmt_, data.data(), 8));
    ASSERT_EQ(SQL_SUCCESS, SQLParamData(&stmt_, &asked));
    EXPECT_EQ("out", AppText(out.data(), true));
    EXPECT_EQ(12, indicator);

    for (const bool set_pos : {true, false}) {
        out.assign(8, U'Z');
        ASSERT_EQ(SQL_NEED_DATA, SQLExecute(&stmt_));
        ASSERT_EQ(SQL_NEED_DATA, set_pos ? SQLSetPos(&stmt_, 1, SQL_UPDATE, SQL_LOCK_NO_CHANGE)
                                         : SQLBulkOperations(&stmt_, SQL_ADD));
        ASSERT_EQ(SQL_NEED_DATA, SQLParamData(&stmt_, &asked));
        ASSERT_EQ(SQL_SUCCESS, SQLParamData(&stmt_, &asked));
        EXPECT_EQ(std::u32string(8, U'Z'), out) << set_pos;
    }
}

// The name functions convert the base driver's name in a buffer of their own, which a negative BufferLength sized: too
// large to allocate, it threw out of the call. It's HY090 with nothing called or written, as the driver manager reports
// it (SQLGetDiagRec posts no record about itself).
TEST_F(WcharBindingTest, NameFunctions_NegativeBufferLengthIsHY090) {
    UseWidths(true, false);
    g_base.text = "abc";
    for (const StringCall& c : NameCalls()) {
        ClearErrors();
        std::u32string out(4, U'Z');
        SQLINTEGER length = 77;
        EXPECT_EQ(SQL_ERROR, c.call(out.data(), -1, &length)) << c.name;
        EXPECT_EQ(std::u32string(4, U'Z'), out) << c.name;
        EXPECT_EQ(77, length) << c.name;
        if (c.err != nullptr) {
            EXPECT_TRUE(*c.err != nullptr && (*c.err)->sqlstate == "HY090") << c.name;
        }
    }
    EXPECT_EQ(0, g_base.string_calls);
}

// The name functions count BufferLength and the length in characters, a 4-byte app's in code points. Its buffer is
// filled, a name cut where it ends (with a 01004 when only the conversion cut it), and the length counts the whole
// name, also without a buffer. The app got half its buffer, a name cut in UTF-16 units, and their count.
TEST_F(WcharBindingTest, NameFunctions_FourByteApp_FillTheBufferAndCountCodePoints) {
    UseWidths(true, false);
    ExpectString<char32_t>(NameCalls(), false, "abcdef" + EMOJI, 8, "abcdef" + EMOJI, 7, SQL_SUCCESS);
    ExpectString<char32_t>(NameCalls(), false, "a" + EMOJI + EMOJI + EMOJI + "b", 4, "a" + EMOJI + EMOJI, 5,
                           SQL_SUCCESS_WITH_INFO);
}

// A call for the message's length alone gives the base driver no buffer either: psqlODBC sizes a message's records by
// the first request's room, so the length counts the whole message only then.
TEST_F(WcharBindingTest, NameFunctions_FourByteApp_DiagRecLengthAloneGivesTheBaseDriverNoBuffer) {
    UseWidths(true, false);
    g_base.text = "abc";
    g_base.diag_records_by_room = true;
    SQLSMALLINT length = 0;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetDiagRec(SQL_HANDLE_STMT, &stmt_, 1, nullptr, nullptr, nullptr, 0, &length, false));
    EXPECT_EQ(3, length);
}

// A 2-byte app over a 4-byte base driver counts UTF-16 units, two for U+1F600. A name that fits the base driver's
// characters but not the app's is cut with a 01004; it was cut with SQL_SUCCESS, and lengths counted code points.
TEST_F(WcharBindingTest, NameFunctions_TwoByteAppFourByteBase_CountUtf16UnitsAndReportTheCut) {
    UseWidths(false, true);
    ExpectString<char16_t>(NameCalls(), false, "a" + EMOJI + "b", 8, "a" + EMOJI + "b", 4, SQL_SUCCESS);
    ExpectString<char16_t>(NameCalls(), false, "a" + EMOJI + "b", 3, "a", 4, SQL_SUCCESS_WITH_INFO);
}

// The value functions count BufferLength and the length in bytes of the app's characters, 4 for each of a 4-byte app's
// code points. The base driver got the app's byte count, room for twice its characters, so a value the conversion cut
// returned SQL_SUCCESS; the length was the base driver's doubled, and without a buffer the base driver's.
TEST_F(WcharBindingTest, ValueFunctions_FourByteApp_ReportTheCutAndCountCodePoints) {
    UseWidths(true, false);
    ExpectString<char32_t>(ValueCalls(), true, "abcdef" + EMOJI, 8, "abcdef" + EMOJI, 7, SQL_SUCCESS);
    ExpectString<char32_t>(ValueCalls(), true, "abcdef", 4, "abc", 6, SQL_SUCCESS_WITH_INFO);
}

// A 2-byte app over a 4-byte base driver: the base driver got room for half the app's characters, so a value that fits
// came back cut, and the length was the base driver's halved. A value only the conversion cuts gets a 01004.
TEST_F(WcharBindingTest, ValueFunctions_TwoByteAppFourByteBase_GetWhatFitsAndCountUtf16Units) {
    UseWidths(false, true);
    ExpectString<char16_t>(ValueCalls(), true, "abc" + EMOJI, 6, "abc" + EMOJI, 5, SQL_SUCCESS);
    ExpectString<char16_t>(ValueCalls(), true, "abc" + EMOJI, 4, "abc", 5, SQL_SUCCESS_WITH_INFO);
}
#endif
