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

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/error.h"
#include "../../driver/host_list_providers/host_list_provider.h"
#include "../../driver/odbcapi_rds_helper.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/plugin/default_plugin.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"

namespace {
    const std::string BASE_DRIVER_PATH = "/nonexistent/default-plugin-test/libbase.so";
    const std::string CONN_STR = "DRIVER={AWS Advanced ODBC Wrapper};BASE_DRIVER=" + BASE_DRIVER_PATH
        + ";SERVER=db.example.com;DATABASE=postgres;UID=app";
    // The base driver's output connection string is longer than the wrapper's, as psqlODBC's is, and ends with an
    // option only it has.
    const std::string BASE_DRIVER_OPTION = "BaseDriverOnly=1";
    const std::string BASE_DRIVER_OPTIONS = "Options=" + std::string(300, 'x') + ";" + BASE_DRIVER_OPTION;
    constexpr SQLTCHAR FILL = 'Z';
    int fake_handle = 0;

    SQLRETURN FakeAllocHandle(SQLSMALLINT /*handle_type*/, SQLHANDLE /*input_handle*/, SQLHANDLE* output_handle) {
        *output_handle = static_cast<SQLHANDLE>(&fake_handle);
        return SQL_SUCCESS;
    }

    // The base driver writes its input string plus options of its own, cut to the buffer it gets.
    SQLRETURN FakeDriverConnect(SQLHDBC /*connection_handle*/, SQLHWND /*window_handle*/, SQLTCHAR* in,
                                SQLSMALLINT /*string_length_1*/, SQLTCHAR* out, SQLSMALLINT buffer_length,
                                SQLSMALLINT* string_length_2, SQLUSMALLINT /*driver_completion*/) {
        std::string text;
        for (const SQLTCHAR* c = in; *c != 0; ++c) {
            text.push_back(static_cast<char>(*c));
        }
        text += ";" + BASE_DRIVER_OPTIONS;
        bool truncated = false;
        if (out != nullptr && buffer_length > 0) {
            const size_t copied = std::min(text.size(), static_cast<size_t>(buffer_length) - 1);
            std::copy_n(text.begin(), copied, out);
            out[copied] = 0;
            truncated = copied < text.size();
        }
        if (string_length_2 != nullptr) {
            *string_length_2 = static_cast<SQLSMALLINT>(text.size());
        }
        return truncated ? SQL_SUCCESS_WITH_INFO : SQL_SUCCESS;
    }

    // The cursor name the base driver read: NameLength characters, or up to the terminator for SQL_NTS. A 4-byte
    // base driver reads 4-byte characters.
    bool base_reads_4_bytes = false;
    std::vector<uint32_t> base_cursor_name;

    template <typename Char>
    void ReadCursorName(const Char* name, SQLSMALLINT name_length) {
        for (SQLSMALLINT i = 0; name_length == SQL_NTS ? name[i] != 0 : i < name_length; ++i) {
            base_cursor_name.push_back(name[i]);
        }
    }

    SQLRETURN FakeSetCursorName(SQLHSTMT /*statement_handle*/, SQLTCHAR* name, SQLSMALLINT name_length) {
        base_cursor_name.clear();
        if (base_reads_4_bytes) {
            ReadCursorName(reinterpret_cast<const uint32_t*>(name), name_length);
        } else {
            ReadCursorName(name, name_length);
        }
        return SQL_SUCCESS;
    }

    // iODBC's SQL_ATTR_APP_WCHAR_TYPE and its values (iodbcext.h)
    constexpr SQLINTEGER IODBC_ATTR_APP_WCHAR_TYPE = 1061;
    constexpr SQLULEN IODBC_CP_UTF16 = 1;
    constexpr SQLULEN IODBC_CP_UTF8 = 2;
    constexpr SQLULEN IODBC_CP_UCS4 = 3;

    // The base driver's attribute, info and transaction calls, in order.
    std::vector<std::string_view> g_base_calls;

    // The attributes the base driver got. Like psqlODBC, it refuses iODBC's.
    std::vector<SQLINTEGER> base_connect_attrs;
    // The catalog it read: StringLength bytes, or up to the terminator for SQL_NTS.
    std::vector<uint32_t> base_catalog;

    SQLRETURN FakeSetConnectAttr(SQLHDBC /*connection_handle*/, SQLINTEGER attribute, SQLPOINTER value,
                                 SQLINTEGER string_length) {
        g_base_calls.emplace_back(RdsFuncNames::SetConnectAttr);
        base_connect_attrs.push_back(attribute);
        if (attribute == SQL_ATTR_CURRENT_CATALOG) {
            const auto* text = static_cast<const SQLTCHAR*>(value);
            const SQLINTEGER chars = string_length / static_cast<SQLINTEGER>(sizeof(SQLTCHAR));
            base_catalog.clear();
            for (SQLINTEGER i = 0; string_length == SQL_NTS ? text[i] != 0 : i < chars; ++i) {
                base_catalog.push_back(text[i]);
            }
        }
        return attribute == IODBC_ATTR_APP_WCHAR_TYPE ? SQL_ERROR : SQL_SUCCESS;
    }

    SQLRETURN FakeGetInfo(SQLHDBC /*connection_handle*/, SQLUSMALLINT /*info_type*/, SQLPOINTER /*value*/,
                          SQLSMALLINT /*buffer_length*/, SQLSMALLINT* /*string_length*/) {
        g_base_calls.emplace_back(RdsFuncNames::GetInfo);
        return SQL_SUCCESS;
    }

    SQLRETURN FakeSetStmtAttr(SQLHSTMT /*statement_handle*/, SQLINTEGER /*attribute*/, SQLPOINTER /*value*/,
                              SQLINTEGER /*string_length*/) {
        g_base_calls.emplace_back(RdsFuncNames::SetStmtAttr);
        return SQL_SUCCESS;
    }

    SQLRETURN FakeEndTran(SQLSMALLINT /*handle_type*/, SQLHANDLE /*handle*/, SQLSMALLINT /*completion_type*/) {
        g_base_calls.emplace_back(RdsFuncNames::EndTran);
        return SQL_SUCCESS;
    }

    // iODBC's call before each connect
    SQLRETURN SetAppWcharType(DBC* dbc, SQLULEN type) {
        return RDS_SQLSetConnectAttr(dbc, IODBC_ATTR_APP_WCHAR_TYPE, reinterpret_cast<SQLPOINTER>(type), 0);
    }

    // Nothing is loaded from the path; RDS_InitializeConnection only compares it with BASE_DRIVER.
    class FakeBaseDriver : public RdsLibLoader {
    public:
        FakeBaseDriver() : RdsLibLoader(BASE_DRIVER_PATH) {}

        RdsPlatform::FuncHandle GetFunction(const std::string& function_name) override {
            if (function_name == RdsFuncNames::AllocHandle) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeAllocHandle);
            }
            if (function_name == RdsFuncNames::DriverConnect) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeDriverConnect);
            }
            if (function_name == RdsFuncNames::SetCursorName) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSetCursorName);
            }
            if (function_name == RdsFuncNames::SetConnectAttr) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSetConnectAttr);
            }
            if (function_name == RdsFuncNames::GetInfo) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeGetInfo);
            }
            if (function_name == RdsFuncNames::SetStmtAttr) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeSetStmtAttr);
            }
            if (function_name == RdsFuncNames::EndTran) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeEndTran);
            }
            return nullptr;
        }
    };

    // A plugin service whose host list provider queries no topology.
    class NoTopologyPluginService : public PluginService {
    public:
        NoTopologyPluginService(const std::shared_ptr<RdsLibLoader>& lib_loader, const ENV* env)
            : PluginService(lib_loader, env, {{KEY_SERVER, "db.example.com"}, {KEY_DRIVER, BASE_DRIVER_PATH}}) {}

        std::shared_ptr<HostListProvider> GetHostListProvider() override { return host_list_provider_; }
        void InitHostListProvider() override {}

    private:
        std::shared_ptr<HostListProvider> host_list_provider_ = std::make_shared<HostListProvider>("test");
    };

    std::vector<SQLTCHAR> AppString(const std::string& text) {
#ifdef UNICODE
        const std::vector<uint16_t> utf16 = ConvertUTF8ToUTF16(text);
        return {utf16.begin(), utf16.end()};
#else
        std::vector<SQLTCHAR> out(text.begin(), text.end());
        out.push_back(0);
        return out;
#endif
    }

    // The string at the start of the buffer, up to its terminator.
    std::string Text(const std::vector<SQLTCHAR>& buffer) {
        std::string text;
        for (size_t i = 0; i < buffer.size() && buffer[i] != 0; ++i) {
            text.push_back(static_cast<char>(buffer[i]));
        }
        return text;
    }
}  // namespace

class DefaultPluginTest : public testing::Test {
protected:
    ENV env_;
    std::vector<std::unique_ptr<DBC>> dbcs_;

    void SetUp() override {
        env_.driver_lib_loader = std::make_shared<FakeBaseDriver>();
    }

    DBC& NewHandle() {
        dbcs_.push_back(std::make_unique<DBC>());
        DBC& dbc = *dbcs_.back();
        dbc.env = &env_;
        dbc.plugin_service = std::make_shared<NoTopologyPluginService>(env_.driver_lib_loader, &env_);
        return dbc;
    }

    // SQLDriverConnect on a new handle, as an application calls it.
    SQLRETURN DriverConnect(SQLTCHAR* out, SQLSMALLINT buffer_length, SQLSMALLINT* length) {
        std::vector<SQLTCHAR> in = AppString(CONN_STR);
        return RDS_SQLDriverConnect(&NewHandle(), nullptr, in.data(), SQL_NTS, out, buffer_length, length,
                                    SQL_DRIVER_NOPROMPT);
    }

    // The wrapper's output connection string, from a buffer with room for it.
    std::string WrapperString() {
        std::vector<SQLTCHAR> out(1024, FILL);
        SQLSMALLINT length = 0;
        EXPECT_EQ(SQL_SUCCESS, DriverConnect(out.data(), static_cast<SQLSMALLINT>(out.size()), &length));
        return Text(out);
    }
};

// The buffer gets only the wrapper's string, with or without a length pointer.
TEST_F(DefaultPluginTest, DriverConnect_BufferHoldsOnlyWrapperString) {
    for (const bool with_length : {true, false}) {
        SCOPED_TRACE(with_length ? "with a length pointer" : "without a length pointer");
        std::vector<SQLTCHAR> out(1024, FILL);
        SQLSMALLINT length = -1;
        EXPECT_EQ(SQL_SUCCESS, DriverConnect(out.data(), static_cast<SQLSMALLINT>(out.size()),
                                             with_length ? &length : nullptr));
        const std::string text = Text(out);
        EXPECT_NE(std::string::npos, text.find("SERVER=db.example.com"));
        // Past the terminator too
        EXPECT_EQ(std::string::npos, std::string(out.begin(), out.end()).find(BASE_DRIVER_OPTION));
        if (with_length) {
            EXPECT_EQ(static_cast<SQLSMALLINT>(text.size()), length);
        }
    }
}

// Without a buffer, the length is that of the wrapper's string.
TEST_F(DefaultPluginTest, DriverConnect_NoBuffer_ReturnsWrapperStringLength) {
    const std::string expected = WrapperString();
    SQLSMALLINT length = -1;
    EXPECT_EQ(SQL_SUCCESS, DriverConnect(nullptr, 0, &length));
    EXPECT_EQ(static_cast<SQLSMALLINT>(expected.size()), length);
}

// A buffer too short for the wrapper's string gets a terminated prefix of it, its full length and 01004.
TEST_F(DefaultPluginTest, DriverConnect_ShortBuffer_ReturnsTerminatedPrefixAnd01004) {
    const std::string expected = WrapperString();
    std::vector<SQLTCHAR> out(expected.size(), FILL);  // one character short
    SQLSMALLINT length = -1;
    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, DriverConnect(out.data(), static_cast<SQLSMALLINT>(out.size()), &length));
    EXPECT_EQ(expected.substr(0, out.size() - 1), Text(out));
    EXPECT_EQ(static_cast<SQLSMALLINT>(expected.size()), length);
    const DBC& dbc = *dbcs_.back();
    ASSERT_NE(nullptr, dbc.err);
    EXPECT_EQ("01004", dbc.err->sqlstate);
}

// The chain built for another database answers none of the plugin hooks: each call reaches the base driver.
TEST_F(DefaultPluginTest, PluginHooks_OtherDatabase_ReachTheBaseDriver) {
    ASSERT_EQ(SQL_SUCCESS, DriverConnect(nullptr, 0, nullptr));
    DBC& dbc = *dbcs_.back();
    ASSERT_NE(nullptr, dbc.plugin_head);
    env_.dbc_list.push_back(&dbc);
    STMT stmt;
    stmt.dbc = &dbc;
    OdbcHelper::SetWrappedStmt(&stmt, static_cast<SQLHSTMT>(&fake_handle));
    g_base_calls.clear();

    SQLUINTEGER value = 0;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(&dbc, SQL_ATTR_TXN_ISOLATION,
                                                 reinterpret_cast<SQLPOINTER>(SQL_TXN_SERIALIZABLE), 0));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLGetInfo(&dbc, SQL_TXN_ISOLATION_OPTION, &value, sizeof(value), nullptr));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetStmtAttr(&stmt, SQL_ATTR_QUERY_TIMEOUT, reinterpret_cast<SQLPOINTER>(30), 0));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLEndTran(SQL_HANDLE_DBC, &dbc, SQL_COMMIT));
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLEndTran(SQL_HANDLE_ENV, &env_, SQL_COMMIT));
    const std::vector<std::string_view> expected = {
        RdsFuncNames::SetConnectAttr, RdsFuncNames::GetInfo, RdsFuncNames::SetStmtAttr, RdsFuncNames::EndTran,
        RdsFuncNames::EndTran, RdsFuncNames::EndTran};
    EXPECT_EQ(expected, g_base_calls);
}

#if defined(UNICODE) && !defined(_WIN32)
// An application with a 4-byte SQLWCHAR, as with iODBC, gets the whole string in a buffer it just fits in, counted
// in its characters: U+1F600 is one character but two UTF-16 units.
TEST_F(DefaultPluginTest, DriverConnect_FourByteApp_GetsWholeWrapperString) {
    const std::string text = WrapperString();
    std::vector<uint32_t> expected(text.begin(), text.end());
    expected.insert(expected.begin() + static_cast<ptrdiff_t>(text.find("UID=app") + 7), 0x1F600);
    std::vector<uint32_t> in(CONN_STR.begin(), CONN_STR.end());
    in.push_back(0x1F600);
    in.push_back(0);
    std::vector<uint32_t> out(expected.size() + 1, FILL);
    SQLSMALLINT length = -1;
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLDriverConnect(&NewHandle(), nullptr, reinterpret_cast<SQLTCHAR*>(in.data()), SQL_NTS,
                                                reinterpret_cast<SQLTCHAR*>(out.data()),
                                                static_cast<SQLSMALLINT>(out.size()), &length, SQL_DRIVER_NOPROMPT));
    EXPECT_EQ(expected, std::vector<uint32_t>(out.begin(), std::find(out.begin(), out.end(), 0U)));
    EXPECT_EQ(static_cast<SQLSMALLINT>(expected.size()), length);
}

// A 4-byte SQLWCHAR application's one-character buffer gets a 4-byte terminator.
TEST_F(DefaultPluginTest, DriverConnect_FourByteApp_OneCharacterBufferIsTerminated) {
    std::vector<uint32_t> in(CONN_STR.begin(), CONN_STR.end());
    in.push_back(0);
    uint32_t out = 0xFFFFFFFFU;
    EXPECT_EQ(SQL_SUCCESS_WITH_INFO, RDS_SQLDriverConnect(&NewHandle(), nullptr, reinterpret_cast<SQLTCHAR*>(in.data()),
                                                          SQL_NTS, reinterpret_cast<SQLTCHAR*>(&out), 1, nullptr,
                                                          SQL_DRIVER_NOPROMPT));
    EXPECT_EQ(0U, out);
}
#endif

#ifdef UNICODE
// A new base statement gets exactly the cursor name the application set, in the base driver's characters, whatever
// the name's UTF-8 byte count.
TEST_F(DefaultPluginTest, Execute_NewBaseStatementGetsTheWholeCursorName) {
#ifdef _WIN32
    const bool widths[] = {false};
#else // _WIN32
    const bool widths[] = {false, true};
#endif // _WIN32
    for (const bool base_4_byte : widths) {
        SCOPED_TRACE(base_4_byte ? "4-byte base driver" : "2-byte base driver");
        env_.driver_lib_loader->SetUse4BytesBaseDriver(base_4_byte);
        base_reads_4_bytes = base_4_byte;
        DBC& dbc = NewHandle();
        dbc.wrapped_dbc = &fake_handle;
        STMT stmt;
        stmt.dbc = &dbc;
        stmt.cursor_name = "c\xC3\xBCrsor";
        std::vector<SQLTCHAR> text = AppString("SELECT 1");

        DefaultPlugin(&dbc).Execute(&stmt, text.data(), SQL_NTS);
        EXPECT_EQ(std::vector<uint32_t>({'c', 0xFC, 'r', 's', 'o', 'r'}), base_cursor_name);
    }
    // The width is shared by every loader of the same driver path.
    env_.driver_lib_loader->SetUse4BytesBaseDriver(false);
    base_reads_4_bytes = false;
}
#endif // UNICODE

namespace {
    const std::string INSTANCE_HOST = "instance-1.example.com";

    // Moves the connection to another host during the connect, as the failover plugin does.
    class HostChangingPlugin : public BasePlugin {
    public:
        HostChangingPlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin)
            : BasePlugin(dbc, std::move(next_plugin)) {}

        SQLRETURN Connect(SQLHDBC ConnectionHandle, SQLHWND WindowHandle, SQLTCHAR* OutConnectionString,
                          SQLSMALLINT BufferLength, SQLSMALLINT* StringLengthPtr,
                          SQLUSMALLINT DriverCompletion) override {
            static_cast<DBC*>(ConnectionHandle)->conn_attr.insert_or_assign(KEY_SERVER, INSTANCE_HOST);
            return ConnectNext(ConnectionHandle, WindowHandle, OutConnectionString, BufferLength, StringLengthPtr,
                               DriverCompletion);
        }
    };
}  // namespace

// On another database, what the chain writes into the connection attributes during the connect stays there.
TEST_F(DefaultPluginTest, DriverConnect_OtherDatabase_KeepsWhatTheChainWrote) {
    DBC& dbc = NewHandle();
    const auto chain = std::make_shared<HostChangingPlugin>(&dbc, std::make_shared<DefaultPlugin>(&dbc));
    dbc.plugin_head = chain.get();
    std::vector<SQLTCHAR> in = AppString(CONN_STR);
    ASSERT_EQ(SQL_SUCCESS, RDS_SQLDriverConnect(&dbc, nullptr, in.data(), SQL_NTS, nullptr, 0, nullptr,
                                                SQL_DRIVER_NOPROMPT));
    EXPECT_EQ(INSTANCE_HOST, dbc.conn_attr.at(KEY_SERVER));
}

// iODBC sets its SQL_ATTR_APP_WCHAR_TYPE before each connect, on an ANSI driver too. The base driver never gets it,
// before or after the connect, so the connect has no warning from it.
TEST_F(DefaultPluginTest, AppWcharType_IsNeverPassedToTheBaseDriver) {
#ifdef UNICODE
    const SQLULEN type = IODBC_CP_UTF16;
#else
    const SQLULEN type = IODBC_CP_UTF8;  // the ANSI driver takes any value
#endif
    base_connect_attrs.clear();
    DBC& dbc = NewHandle();
    EXPECT_EQ(SQL_SUCCESS, SetAppWcharType(&dbc, type));
    std::vector<SQLTCHAR> in = AppString(CONN_STR);
    EXPECT_EQ(SQL_SUCCESS, RDS_SQLDriverConnect(&dbc, nullptr, in.data(), SQL_NTS, nullptr, 0, nullptr,
                                                SQL_DRIVER_NOPROMPT));
    EXPECT_EQ(SQL_SUCCESS, SetAppWcharType(&dbc, type));
    EXPECT_EQ(0, std::count(base_connect_attrs.begin(), base_connect_attrs.end(), IODBC_ATTR_APP_WCHAR_TYPE));
}

#if defined(UNICODE) && !defined(_WIN32)
// The Unicode driver doesn't take an application's UTF-8 SQLWCHAR (HY024): iODBC then converts the text itself.
TEST_F(DefaultPluginTest, AppWcharTypeUtf8_IsRefused) {
    DBC& dbc = NewHandle();
    EXPECT_EQ(SQL_ERROR, SetAppWcharType(&dbc, IODBC_CP_UTF8));
    ASSERT_NE(nullptr, dbc.err);
    EXPECT_EQ("HY024", dbc.err->sqlstate);
}
#endif

#if defined(UNICODE) && !defined(_WIN32)
// With iODBC's type, the connect reads the application's text in that width, without telling it from the text: a
// 4-byte name not in odbc.ini and its user name, and a 2-byte one-character string followed by other text.
TEST_F(DefaultPluginTest, AppWcharType_ConnectReadsTheAppsTextInThatWidth) {
    DBC& dbc = NewHandle();
    EXPECT_EQ(SQL_SUCCESS, SetAppWcharType(&dbc, IODBC_CP_UCS4));
    std::vector<uint32_t> server = {'n', 'o', '-', 'd', 's', 'n', 0};
    std::vector<uint32_t> user = {'b', 'o', 'b', 0};
    EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(&dbc, reinterpret_cast<SQLTCHAR*>(server.data()), SQL_NTS,
                                        reinterpret_cast<SQLTCHAR*>(user.data()), SQL_NTS, nullptr, 0));
    EXPECT_EQ("no-dsn", dbc.conn_attr[KEY_DSN]);
    EXPECT_EQ("bob", dbc.conn_attr[KEY_DB_USERNAME]);

    // Read as 4-byte text, "D" and what follows it would be "DSN=x".
    DBC& dbc_2 = NewHandle();
    EXPECT_EQ(SQL_SUCCESS, SetAppWcharType(&dbc_2, IODBC_CP_UTF16));
    std::vector<SQLTCHAR> text = {'D', 0, 'S', 0, 'N', 0, '=', 0, 'x', 0, 0, 0};
    EXPECT_EQ(SQL_ERROR, RDS_SQLDriverConnect(&dbc_2, nullptr, text.data(), SQL_NTS, nullptr, 0, nullptr,
                                              SQL_DRIVER_NOPROMPT));
    EXPECT_FALSE(env_.use_4_bytes_user_app.load());
    EXPECT_FALSE(dbc_2.conn_attr.contains(KEY_DSN));
}

// Without iODBC's type, the connect checks whether a 2-byte application's text is 4-byte text with no DSN or DRIVER
// found. The check reads no further than the text (ASan shows a read past it), and the application's own name or keys
// stay. Length 0 is no text.
TEST_F(DefaultPluginTest, ConnectAndDriverConnect_TwoByteApp_FourByteCheckKeepsTheAppsText) {
    for (const bool nts : {false, true}) {
        SCOPED_TRACE(nts ? "SQL_NTS" : "explicit length");
        std::vector<uint16_t> server = ConvertUTF8ToUTF16("no-dsn");
        std::vector<uint16_t> text = ConvertUTF8ToUTF16("SERVER=host;UID=bob");
        if (!nts) {
            server.pop_back();
            text.pop_back();
        }
        server.shrink_to_fit();
        text.shrink_to_fit();
        DBC& dbc = NewHandle();
        EXPECT_EQ(SQL_ERROR, RDS_SQLConnect(&dbc, reinterpret_cast<SQLTCHAR*>(server.data()), nts ? SQL_NTS : 6,
                                            nullptr, 0, nullptr, 0));
        EXPECT_EQ("no-dsn", dbc.conn_attr[KEY_DSN]);
        DBC& dbc_2 = NewHandle();
        EXPECT_EQ(SQL_ERROR, RDS_SQLDriverConnect(&dbc_2, nullptr, reinterpret_cast<SQLTCHAR*>(text.data()),
                                                  nts ? SQL_NTS : 19, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
        EXPECT_EQ("host", dbc_2.conn_attr[KEY_SERVER]);
        EXPECT_EQ("bob", dbc_2.conn_attr[KEY_DB_USERNAME]);
        EXPECT_FALSE(env_.use_4_bytes_user_app.load());
    }
    std::vector<uint32_t> text = {'D', 'S', 'N', '=', 'x', 0};
    DBC& dbc = NewHandle();
    EXPECT_EQ(SQL_ERROR, RDS_SQLDriverConnect(&dbc, nullptr, reinterpret_cast<SQLTCHAR*>(text.data()), 0, nullptr, 0,
                                              nullptr, SQL_DRIVER_NOPROMPT));
    EXPECT_FALSE(dbc.conn_attr.contains(KEY_DSN));
}

// A string attribute set before the connect reaches the base driver, at the connect, in its characters: a 4-byte
// application's catalog, with SQL_NTS or a length in bytes, is the same three characters for a 2-byte base driver.
TEST_F(DefaultPluginTest, ConnectAttrSetBeforeConnect_FourByteApp_BaseDriverGetsItsCharacters) {
    for (const SQLINTEGER length : {SQL_NTS, 12}) {
        SCOPED_TRACE(length);
        DBC& dbc = NewHandle();
        EXPECT_EQ(SQL_SUCCESS, SetAppWcharType(&dbc, IODBC_CP_UCS4));
        std::vector<uint32_t> catalog = {'d', 'b', '1', 0};
        if (length != SQL_NTS) {
            catalog.insert(catalog.begin() + 3, 'x');
        }
        EXPECT_EQ(SQL_SUCCESS, RDS_SQLSetConnectAttr(&dbc, SQL_ATTR_CURRENT_CATALOG, catalog.data(), length));
        std::vector<uint32_t> in(CONN_STR.begin(), CONN_STR.end());
        in.push_back(0);
        base_catalog.clear();
        EXPECT_EQ(SQL_SUCCESS, RDS_SQLDriverConnect(&dbc, nullptr, reinterpret_cast<SQLTCHAR*>(in.data()), SQL_NTS,
                                                    nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT));
        EXPECT_EQ(std::vector<uint32_t>({'d', 'b', '1'}), base_catalog);
    }
}
#endif
