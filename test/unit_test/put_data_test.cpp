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
#include <string>

#include "../../driver/driver.h"
#include "../../driver/odbcapi.h"
#include "../../driver/util/odbc_helper.h"
#include "../../driver/util/plugin_service.h"
#include "../../driver/util/rds_lib_loader.h"
#include "../../driver/util/rds_strings.h"

#if defined(UNICODE) && !defined(_WIN32)

namespace {
bool g_base_4_bytes = false;
std::u32string g_received;

// Stands in for the base driver's SQLPutData; records the NUL-terminated text it is given.
SQLRETURN CapturePutData(SQLHSTMT, SQLPOINTER data, SQLLEN len) {
    EXPECT_EQ(SQL_NTS, len);
    const auto* in = static_cast<const SQLTCHAR*>(data);
    std::u32string out;
    if (g_base_4_bytes) {
        for (size_t i = 0; ReadUtf32Char(in, i) != 0; i++) {
            out.push_back(ReadUtf32Char(in, i));
        }
    } else {
        for (size_t i = 0; in[i] != 0; i++) {
            out.push_back(in[i]);
        }
    }
    g_received += out;
    return SQL_SUCCESS;
}

class FakeLoader : public RdsLibLoader {
public:
    RdsPlatform::FuncHandle GetFunction(const std::string& name) override {
        return name == RdsFuncNames::PutData
            ? reinterpret_cast<RdsPlatform::FuncHandle>(&CapturePutData) : nullptr;
    }
};

// Encodes text in the app's character width, followed by a trailing sentinel (not a NUL)
// so that reading past the chunk is observable.
std::vector<SQLTCHAR> Encode(const std::u32string& text, const bool use_4_bytes) {
    std::vector<SQLTCHAR> buf;
    for (const char32_t c : text) {
        buf.push_back(static_cast<SQLTCHAR>(c));
        if (use_4_bytes) {
            buf.push_back(0);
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
        env_.driver_lib_loader = loader_;
        dbc_ = new DBC();
        dbc_->env = &env_;
        dbc_->plugin_service = std::make_shared<PluginService>(loader_, &env_, std::map<std::string, std::string>{});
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

#endif
