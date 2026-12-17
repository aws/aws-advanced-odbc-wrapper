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

#include "topology_util.h"

#include "../util/windows_headers.h"

#include <sql.h>
#include <sqlext.h>
#include <sqltypes.h>

#include <cmath>

#include "../driver.h"
#include "../odbcapi.h"
#include "../util/logger_wrapper.h"
#include "../util/odbc_helper.h"
#include "../util/rds_strings.h"
#include "aurora_topology_util.h"

TopologyUtil::TopologyUtil(const std::shared_ptr<OdbcHelper> &odbc_helper, const std::shared_ptr<Dialect> &dialect)
    : odbc_helper_{ odbc_helper },
      dialect_{ dialect } {}

HOST_ROLE TopologyUtil::GetConnectionRole(SQLHDBC hdbc) {
    const DBC* dbc = static_cast<DBC*>(hdbc);
    if (!dbc || !dbc->wrapped_dbc) {
        LOG(ERROR) << "GetConnectionRole passed in null DBC";
        return UNKNOWN;
    }

    SQLHSTMT stmt = SQL_NULL_HANDLE;
    bool is_reader = false;
    SQLLEN len = 0;

    RdsLibResult res = this->odbc_helper_->BaseAllocStmt(&dbc->wrapped_dbc, &stmt);
    if (!SQL_SUCCEEDED(res.fn_result)) {
        LOG(WARNING) << "GetConnectionRole failed to determine the connection role. Step: BaseAllocStmt"
                     << ", Return code: " << res.fn_result
                     << ", function loaded: " << (res.fn_load_success ? "true" : "false");
        return UNKNOWN;
    }

    const char* step = "ExecDirect";
    res = this->odbc_helper_->ExecDirect(&stmt, dialect_->GetIsReaderQuery());
    if (SQL_SUCCEEDED(res.fn_result)) {
        step = "BindCol";
        res = this->odbc_helper_->BindCol(&stmt, IS_READER_COL, SQL_BIT, &is_reader, sizeof(is_reader), &len);
    }
    if (SQL_SUCCEEDED(res.fn_result)) {
        step = "Fetch";
        res = this->odbc_helper_->Fetch(&stmt);
    }

    if (!SQL_SUCCEEDED(res.fn_result)) {
        // Read the diagnostic before the statement handle is freed.
        const std::string error_msg = this->odbc_helper_->GetStmtErrorMessage(stmt);
        this->odbc_helper_->BaseFreeStmt(&stmt);
        LOG(WARNING) << "GetConnectionRole failed to determine the connection role. Step: " << step
                     << ", Return code: " << res.fn_result
                     << ", function loaded: " << (res.fn_load_success ? "true" : "false")
                     << ", Message: " << (error_msg.empty() ? "<none>" : error_msg);
        return UNKNOWN;
    }
    this->odbc_helper_->BaseFreeStmt(&stmt);

    return is_reader ? READER : WRITER;
}

std::string TopologyUtil::GetWriterId(SQLHDBC hdbc)
{
    SQLRETURN rc;
    SQLHSTMT stmt = SQL_NULL_HANDLE;
    SQLTCHAR writer_id[BUFFER_SIZE * 2] = {0};
    SQLLEN len = 0;
    RdsLibResult res;
    const DBC* dbc = static_cast<DBC*>(hdbc);

    if (!dbc || !dbc->wrapped_dbc) {
        LOG(ERROR) << "Topology Query passed in null DBC";
        return "";
    }

    res = this->odbc_helper_->BaseAllocStmt(&dbc->wrapped_dbc, &stmt);

    if (SQL_SUCCEEDED(res.fn_result)) {
        res = this->odbc_helper_->ExecDirect(&stmt, dialect_->GetWriterIdQuery());

        if (SQL_SUCCEEDED(res.fn_result)) {
            this->odbc_helper_->BindCol(&stmt, 1, SQL_C_TCHAR, &writer_id, BUFFER_SIZE, &len);
            this->odbc_helper_->Fetch(&stmt);
        }
        this->odbc_helper_->BaseFreeStmt(&stmt);
    }

#if UNICODE
    Convert4To2ByteString(this->odbc_helper_->GetUse4BytesBaseDriver(), writer_id, nullptr, BUFFER_SIZE);
    return ConvertUTF16ToUTF8(reinterpret_cast<uint16_t*>(writer_id));
#endif

    return {reinterpret_cast<const char*>(writer_id)};
}

std::string TopologyUtil::GetInstanceId(SQLHDBC hdbc) {
    SQLRETURN rc;
    SQLHSTMT stmt = SQL_NULL_HANDLE;
    SQLTCHAR instance_id[BUFFER_SIZE * 2] = {0};
    SQLLEN len = 0;
    RdsLibResult res;
    const DBC* dbc = static_cast<DBC*>(hdbc);

    if (!dbc || !dbc->wrapped_dbc) {
        LOG(ERROR) << "Topology Query passed in null DBC";
        return "";
    }

    res = this->odbc_helper_->BaseAllocStmt(&dbc->wrapped_dbc, &stmt);

    if (SQL_SUCCEEDED(res.fn_result)) {
        res = this->odbc_helper_->ExecDirect(&stmt, dialect_->GetNodeIdQuery());

        if (SQL_SUCCEEDED(res.fn_result)) {
            this->odbc_helper_->BindCol(&stmt, 1, SQL_C_TCHAR, &instance_id, BUFFER_SIZE, &len);
            this->odbc_helper_->Fetch(&stmt);
        }
        this->odbc_helper_->BaseFreeStmt(&stmt);
    }

#if UNICODE
    Convert4To2ByteString(this->odbc_helper_->GetUse4BytesBaseDriver(), instance_id, nullptr, BUFFER_SIZE);
    return ConvertUTF16ToUTF8(reinterpret_cast<uint16_t*>(instance_id));
#else
    return {reinterpret_cast<const char*>(instance_id)};
#endif
}

std::vector<HostInfo> TopologyUtil::QueryTopology(SQLHDBC hdbc, const HostInfo& initial_host, const HostInfo& host_template)
{
    const DBC* dbc = static_cast<DBC*>(hdbc);

    if (!dbc || !dbc->wrapped_dbc) {
        LOG(ERROR) << "Topology Query passed in null DBC";
        return {};
    }

    const std::vector<HostInfo> hosts = GetHosts(hdbc, initial_host, host_template);

    LOG_IF(WARNING, hosts.empty()) << "Failed to fetch any instances from topology";
    return VerifyWriter(hosts);
}

std::vector<HostInfo> TopologyUtil::VerifyWriter(const std::vector<HostInfo>& all_hosts)
{
    std::vector<HostInfo> hosts;
    hosts.reserve(all_hosts.size());

    const HostInfo* newest_writer = nullptr;

    for (const HostInfo& host : all_hosts) {
        if (host.IsHostWriter()) {
            if (newest_writer == nullptr||
                newest_writer->GetLastUpdate() < host.GetLastUpdate()) {
                newest_writer = &host;
            }
        } else {
            hosts.push_back(host);
        }
    }

    if (!newest_writer) {
        LOG(WARNING) << "No writers found within list of hosts.";
        return {};
    }
    hosts.push_back(*newest_writer);

    return hosts;
}

HostInfo TopologyUtil::CreateHost(
    std::string host,
    int port,
    HOST_STATE state,
    HOST_ROLE role,
    uint64_t weight,
    std::chrono::steady_clock::time_point last_update)
{
    return HostInfo{std::move(host), port, state, role, weight, last_update};
}

HostInfo TopologyUtil::GetWriter(const std::vector<HostInfo>& hosts) {
    for (const HostInfo& host : hosts) {
        if (host.IsHostWriter()) {
            return host;
        }
    }
    LOG(WARNING) << "No writers found within list of hosts.";
    return {};
}

void TopologyUtil::LogTopology(const std::vector<HostInfo>& hosts) {
    if (hosts.empty()) {
        LOG(INFO) << "Topology: <empty>";
        return;
    }
    LOG(INFO) << "Topology (" << hosts.size() << " hosts):";
    for (size_t i = 0; i < hosts.size(); i++) {
        const HostInfo& host = hosts[i];
        LOG(INFO) << "  [" << i << "] " << host.GetHost()
                  << ":" << host.GetPort()
                  << " role=" << (host.GetHostRole() == WRITER ? "WRITER" : "READER")
                  << " state=" << (host.IsHostUp() ? "UP" : "DOWN")
                  << " weight=" << host.GetWeight();
    }
}
