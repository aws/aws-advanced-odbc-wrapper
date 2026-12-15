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

#ifndef FAILOVER_PLUGIN_H_
#define FAILOVER_PLUGIN_H_

#include <cstdint>

#include "../../dialect/dialect.h"
#include "../../driver.h"
#include "../../host_info.h"
#include "../../host_selector/host_selector.h"
#include "../../util/connection_string_keys.h"
#include "../../util/odbc_helper.h"
#include "../../util/plugin_service.h"
#include "../../util/sliding_cache_map.h"
#include "../base_plugin.h"

enum FailoverMode : std::uint8_t {
    STRICT_READER,
    STRICT_WRITER,
    READER_OR_WRITER,
    UNKNOWN_FAILOVER_MODE,
};

static std::map<std::string, FailoverMode> const FAILOVER_MODE_TABLE = {
    {VALUE_FAILOVER_MODE_STRICT_READER,     FailoverMode::STRICT_READER},
    {VALUE_FAILOVER_MODE_STRICT_WRITER,     FailoverMode::STRICT_WRITER},
    {VALUE_FAILOVER_MODE_READER_OR_WRITER,  FailoverMode::READER_OR_WRITER},
};

class FailoverPlugin : public BasePlugin {
public:
    FailoverPlugin() = default;
    explicit FailoverPlugin(DBC* dbc);
    FailoverPlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin);

    SQLRETURN Connect(
        SQLHDBC        ConnectionHandle,
        SQLHWND        WindowHandle,
        SQLTCHAR *     OutConnectionString,
        SQLSMALLINT    BufferLength,
        SQLSMALLINT *  StringLengthPtr,
        SQLUSMALLINT   DriverCompletion) override;

    SQLRETURN Execute(
        SQLHSTMT       StatementHandle,
        SQLTCHAR *     StatementText,
        SQLINTEGER     TextLength) override;

protected:
    bool FailoverWriter(DBC* dbc);

private:
    static inline const std::chrono::milliseconds
        DEFAULT_FAILOVER_TIMEOUT_MS = std::chrono::seconds(30);
    static inline const std::chrono::milliseconds
        WRITER_RETRY_DELAY_MS = std::chrono::milliseconds(100);

    bool CheckShouldFailover(const char* sql_state);
    static void RemoveHostCandidate(const std::string& host, std::vector<HostInfo>& candidates);
    bool FailoverReader(DBC* hdbc);
    bool TryConnectToWriter(DBC* dbc, const std::shared_ptr<PluginService>& service);
    static bool ConnectToHost(DBC* hdbc, const std::string& host_string, const std::shared_ptr<OdbcHelper> &odbc_helper);

    static FailoverMode InitFailoverMode(std::map<std::string, std::string>& conn_info);

    std::chrono::milliseconds failover_timeout_ms_;
    std::string cluster_id_;
    std::shared_ptr<Dialect> dialect_;
    std::shared_ptr<HostSelector> host_selector_;
    FailoverMode failover_mode_ = UNKNOWN_FAILOVER_MODE;
    std::shared_ptr<OdbcHelper> odbc_helper_;
    std::weak_ptr<PluginService> plugin_service_;
};

#endif // FAILOVER_PLUGIN_H_
