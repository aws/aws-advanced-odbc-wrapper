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

// Regression tests: SQLPutData must forward exactly the characters supplied in each chunk.

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/plugin/base_plugin.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_manager.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"

#if defined(UNICODE) && !defined(_WIN32)

namespace {
bool g_base_4_bytes = false;
std::u32string g_received;
SQLPOINTER g_last_ptr = nullptr;
SQLLEN g_last_len = 0;

// Reads NUL-terminated text in the base driver's character width.
std::u32string ReadBaseText(const SQLTCHAR* in) {
    std::u32string out;
    if (g_base_4_bytes) {
        for (size_t i = 0; ReadUtf32Char(in, i) != 0; i++) {
            out.push_back(ReadUtf32Char(in, i));
        }
    } else {
        for (size_t i = 0; in[i] != 0; i++) {
            if (in[i] >= 0xD800 && in[i] < 0xDC00 && in[i + 1] >= 0xDC00 && in[i + 1] < 0xE000) {
                out.push_back(0x10000 + ((static_cast<char32_t>(in[i]) - 0xD800) << 10) + (in[i + 1] - 0xDC00));
                i++;
            } else {
                out.push_back(in[i]);
            }
        }
    }
    return out;
}

// Stands in for the base driver's SQLPutData; records what it is given.
SQLRETURN CapturePutData(SQLHSTMT, SQLPOINTER data, SQLLEN len) {
    g_last_ptr = data;
    g_last_len = len;
    if (len == SQL_NTS) {
        g_received += ReadBaseText(static_cast<const SQLTCHAR*>(data));
    }
    return SQL_SUCCESS;
}

// Stands in for the base driver's SQLBindParameter; records the text bound.
SQLRETURN CaptureBindParameter(SQLHSTMT, SQLUSMALLINT, SQLSMALLINT, SQLSMALLINT, SQLSMALLINT, SQLULEN,
                               SQLSMALLINT, SQLPOINTER value, SQLLEN, SQLLEN*) {
    g_received = ReadBaseText(static_cast<const SQLTCHAR*>(value));
    return SQL_SUCCESS;
}

class ExecutePlugin : public BasePlugin {
public:
    SQLRETURN Execute(SQLHSTMT, SQLTCHAR*, SQLINTEGER) override { return SQL_SUCCESS; }
};

class FakeLoader : public RdsLibLoader {
public:
    RdsPlatform::FuncHandle GetFunction(const std::string& name) override {
        if (name == RdsFuncNames::PutData) {
            return reinterpret_cast<RdsPlatform::FuncHandle>(&CapturePutData);
        }
        if (name == RdsFuncNames::BindParameter) {
            return reinterpret_cast<RdsPlatform::FuncHandle>(&CaptureBindParameter);
        }
        return nullptr;
    }
};

// Encodes text in the app's character width, followed by a trailing sentinel (not a NUL)
// so that reading past the chunk is observable.
std::vector<SQLTCHAR> Encode(const std::u32string& text, const bool use_4_bytes) {
    std::vector<SQLTCHAR> buf;
    for (const char32_t c : text) {
        buf.push_back(static_cast<SQLTCHAR>(c & 0xFFFF));
        if (use_4_bytes) {
            buf.push_back(static_cast<SQLTCHAR>(c >> 16));
        }
    }
    return buf;
}
} // namespace

class PutDataChunkTest : public testing::Test {
protected:
    ENV env_;
    DBC* dbc_ = nullptr;
    STMT* stmt_ = nullptr;
    std::shared_ptr<FakeLoader> loader_ = std::make_shared<FakeLoader>();

    void SetUp() override {
        g_received.clear();
        g_last_ptr = nullptr;
        g_last_len = 0;
        env_.driver_lib_loader = loader_;
        dbc_ = new DBC();
        dbc_->env = &env_;
        dbc_->service_container->SetPluginService(std::make_shared<PluginService>(loader_, &env_, std::map<std::string, std::string>{}));
        stmt_ = new STMT();
        stmt_->dbc = dbc_;
        stmt_->wrapped_stmt = reinterpret_cast<SQLHSTMT>(0x1);
        stmt_->put_data_char_conversion = true;
    }

    void TearDown() override {
        delete stmt_;
        delete dbc_;
    }

    void Configure(const bool app_4, const bool base_4) {
        env_.use_4_bytes_user_app = app_4;
        loader_->SetUse4BytesBaseDriver(base_4);
        g_base_4_bytes = base_4;
    }

    // Sends each chunk with an explicit byte length, as an app would.
    void SendChunks(const std::u32string& text, const std::vector<size_t>& chunk_sizes, const bool app_4) {
        const std::vector<SQLTCHAR> buf = Encode(text, app_4);
        const size_t unit = app_4 ? 2 : 1;
        size_t pos = 0;
        for (const size_t n : chunk_sizes) {
            EXPECT_EQ(SQL_SUCCESS, SQLPutData(stmt_, const_cast<SQLTCHAR*>(buf.data()) + pos * unit,
                static_cast<SQLLEN>(n * unit * sizeof(SQLTCHAR))));
            EXPECT_EQ(SQL_NTS, g_last_len);
            pos += n;
        }
    }
};

TEST_F(PutDataChunkTest, TwoByteAppFourByteBase) {
    Configure(false, true);
    SendChunks(U"hello world", {5, 6}, false);
    EXPECT_EQ(U"hello world", g_received);
}

TEST_F(PutDataChunkTest, FourByteAppTwoByteBase) {
    Configure(true, false);
    SendChunks(U"hello world", {5, 6}, true);
    EXPECT_EQ(U"hello world", g_received);
}

TEST_F(PutDataChunkTest, TwoByteAppTwoByteBaseMidBufferChunk) {
    Configure(false, false);
    SendChunks(U"abcXY", {3, 2}, false);
    EXPECT_EQ(U"abcXY", g_received);
}

TEST_F(PutDataChunkTest, FourByteAppFourByteBase) {
    Configure(true, true);
    SendChunks(U"abcXY", {3, 2}, true);
    EXPECT_EQ(U"abcXY", g_received);
}

TEST_F(PutDataChunkTest, SingleChunkIsNotExtended) {
    Configure(false, true);
    SendChunks(U"abcX", {3}, false);
    EXPECT_EQ(U"abc", g_received);
    g_received.clear();
    Configure(true, false);
    SendChunks(U"abcXY", {3}, true);
    EXPECT_EQ(U"abc", g_received);
}

TEST_F(PutDataChunkTest, NullTerminatedLength) {
    Configure(false, true);
    std::vector<SQLTCHAR> buf = Encode(U"abc", false);
    buf.push_back(0);
    EXPECT_EQ(SQL_SUCCESS, SQLPutData(stmt_, buf.data(), SQL_NTS));
    EXPECT_EQ(U"abc", g_received);
}

// SQL_DEFAULT_PARAM (and other negative indicators) are not text and must reach the base driver untouched.
TEST_F(PutDataChunkTest, NonTextIndicatorsPassThrough) {
    for (const bool app_4 : {false, true}) {
        Configure(app_4, false);
        SQLTCHAR dummy[4] = {'a', 0, 'b', 0};
        for (const SQLLEN ind : {static_cast<SQLLEN>(SQL_DEFAULT_PARAM), static_cast<SQLLEN>(SQL_NULL_DATA)}) {
            g_last_ptr = nullptr;
            g_last_len = 0;
            EXPECT_EQ(SQL_SUCCESS, SQLPutData(stmt_, dummy, ind));
            EXPECT_EQ(dummy, g_last_ptr);
            EXPECT_EQ(ind, g_last_len);
        }
    }
}

// Bound (non data-at-exec) text parameters go through ConvertBoundParamBuffersBeforeExecute.
class BoundParamConversionTest : public PutDataChunkTest {
protected:
    ExecutePlugin plugin_;

    void SetUp() override {
        PutDataChunkTest::SetUp();
        dbc_->service_container->SetPluginManager(std::make_shared<PluginManager>(std::shared_ptr<BasePlugin>(&plugin_, [](BasePlugin*) {})));
    }

    void TearDown() override {
        dbc_->service_container->SetPluginManager(nullptr);
        PutDataChunkTest::TearDown();
    }

    // Binds `text` with an explicit byte length (or SQL_NTS), executes, and returns what the base driver was given.
    std::u32string BindAndExecute(const std::u32string& text, const bool app_4, const bool use_nts) {
        std::vector<SQLTCHAR> buf = Encode(text, app_4);
        // Unterminated unless NTS, so anything read past the supplied length is visible.
        SQLLEN ind = use_nts ? SQL_NTS : static_cast<SQLLEN>(buf.size() * sizeof(SQLTCHAR));
        if (use_nts) {
            buf.push_back(0);
            buf.push_back(0);
        }
        BoundParamBuffer p{};
        p.param_number = 1;
        p.input_output_type = SQL_PARAM_INPUT;
        p.value_type = SQL_C_TCHAR;
        p.app_ptr = buf.data();
        p.app_buf_len = static_cast<SQLLEN>(buf.size() * sizeof(SQLTCHAR));
        p.app_str_len_ptr = &ind;
        p.local_buf.assign(1, 0);
        stmt_->bound_param_buffers.push_back(p);
        g_received.clear();
        EXPECT_EQ(SQL_SUCCESS, SQLExecute(stmt_));
        return g_received;
    }
};

TEST_F(BoundParamConversionTest, ExplicitLengthAllWidthCombinations) {
    for (const bool app_4 : {false, true}) {
        for (const bool base_4 : {false, true}) {
            Configure(app_4, base_4);
            stmt_->bound_param_buffers.clear();
            EXPECT_EQ(U"abc", BindAndExecute(U"abc", app_4, false)) << app_4 << base_4;
        }
    }
}

TEST_F(BoundParamConversionTest, SupplementaryCharactersAreNotTruncated) {
    const std::u32string text = U"a\U0001F600b";
    for (const bool use_nts : {false, true}) {
        for (const bool base_4 : {false, true}) {
            Configure(true, base_4);
            stmt_->bound_param_buffers.clear();
            EXPECT_EQ(text, BindAndExecute(text, true, use_nts)) << use_nts << base_4;
        }
    }
}

#endif
