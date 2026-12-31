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
#include "../../driver/util/plugin_manager.h"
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
    // The base driver's input string of the last SQLDriverConnect.
    std::string g_base_conn_str;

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
        g_base_conn_str = text;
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

    // The base driver's attribute, info and transaction calls, in order.
    std::vector<std::string_view> g_base_calls;

    SQLRETURN FakeSetConnectAttr(SQLHDBC /*connection_handle*/, SQLINTEGER /*attribute*/, SQLPOINTER /*value*/,
                                 SQLINTEGER /*string_length*/) {
        g_base_calls.emplace_back(RdsFuncNames::SetConnectAttr);
        return SQL_SUCCESS;
    }

    // psqlODBC's answer on an open connection: alive.
    SQLRETURN FakeGetConnectAttr(SQLHDBC /*connection_handle*/, SQLINTEGER /*attribute*/, SQLPOINTER value,
                                 SQLINTEGER /*buffer_length*/, SQLINTEGER* /*string_length*/) {
        g_base_calls.emplace_back(RdsFuncNames::GetConnectAttr);
        *static_cast<SQLUINTEGER*>(value) = static_cast<SQLUINTEGER>(SQL_CD_FALSE);
        return SQL_SUCCESS;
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
            if (function_name == RdsFuncNames::GetConnectAttr) {
                return reinterpret_cast<RdsPlatform::FuncHandle>(&FakeGetConnectAttr);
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
        dbc.service_container->SetPluginService(std::make_shared<NoTopologyPluginService>(env_.driver_lib_loader, &env_));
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
    ASSERT_NE(nullptr, dbc.service_container->GetPluginManager());
    env_.dbc_list.push_back(&dbc);
    STMT stmt;
    stmt.dbc = &dbc;
    stmt.wrapped_stmt = static_cast<SQLHSTMT>(&fake_handle);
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

// Another database with the connection lifetime off connects as before: the option stays in the wrapper, and
// SQL_ATTR_CONNECTION_DEAD still asks the base driver.
TEST_F(DefaultPluginTest, ConnectionDead_OtherDatabaseLifetimeOff_ReachesTheBaseDriver) {
    std::vector<SQLTCHAR> in = AppString(CONN_STR + ";MAX_CONNECTION_LIFETIME=0");
    DBC& dbc = NewHandle();
    ASSERT_EQ(SQL_SUCCESS, RDS_SQLDriverConnect(&dbc, nullptr, in.data(), SQL_NTS, nullptr, 0, nullptr,
                                                SQL_DRIVER_NOPROMPT));
    EXPECT_NE(std::string::npos, g_base_conn_str.find("SERVER=db.example.com")) << g_base_conn_str;
    EXPECT_EQ(std::string::npos, g_base_conn_str.find("MAX_CONNECTION_LIFETIME")) << g_base_conn_str;
    g_base_calls.clear();

    SQLUINTEGER dead = SQL_CD_TRUE;
    EXPECT_EQ(SQL_SUCCESS, RDS_GetConnectAttr(&dbc, SQL_ATTR_CONNECTION_DEAD, &dead, SQL_IS_UINTEGER, nullptr));
    EXPECT_EQ(static_cast<SQLUINTEGER>(SQL_CD_FALSE), dead);
    EXPECT_EQ(std::vector<std::string_view>{RdsFuncNames::GetConnectAttr}, g_base_calls);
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
    dbc.service_container->SetPluginManager(std::make_shared<PluginManager>(chain));
    std::vector<SQLTCHAR> in = AppString(CONN_STR);
    ASSERT_EQ(SQL_SUCCESS, RDS_SQLDriverConnect(&dbc, nullptr, in.data(), SQL_NTS, nullptr, 0, nullptr,
                                                SQL_DRIVER_NOPROMPT));
    EXPECT_EQ(INSTANCE_HOST, dbc.conn_attr.at(KEY_SERVER));
}
