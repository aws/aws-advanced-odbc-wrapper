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

#ifndef DSQL_PLUGIN_HELPER_H_
#define DSQL_PLUGIN_HELPER_H_

#include "../../util/windows_headers.h"

#include <sql.h>

#include <memory>
#include <optional>
#include <string>

class RdsLibLoader;
struct STMT;

namespace DsqlPluginHelper {
    // The message buffer of ReadFirstRecord, in characters. psqlODBC sets a message's record size again on every
    // record-1 read with a buffer (cbErrorMsgMax - 1, environ.c), so 512 keeps it at psqlODBC's own default, 511
    // (DRVMNGRDIV). 511 characters are plenty to match on.
    constexpr SQLSMALLINT DIAG_MESSAGE_CHARS = 512;

    // The statement's first diagnostic record: the wrapper's own error if it set one, else the base driver's. Read with
    // RDS_SQLGetDiagRec, which leaves the record for the application (RDS_SQLError would use up SQLError's one record).
    void ReadFirstRecord(STMT* stmt, std::string& sql_state, std::string& message);

    // The statement text the chain got from SQLExecDirect, as UTF-8, to its terminator: DefaultPlugin runs it that way
    // (SQL_NTS), whatever TextLength says. Unicode builds get RDS_SQLExecDirect's NUL-terminated UTF-16 copy. "" for
    // none: SQLExecute passes no text.
    std::string StatementTextToUtf8(const SQLTCHAR* text);

    // The base driver's libpq version (PQlibVersion, e.g. 160004), or nullopt when the function can't be found. On
    // POSIX it is a dlsym through the loaded driver, which finds the libpq the driver depends on; on Windows it is
    // GetProcAddress on the libpq.dll already loaded in the process, as GetProcAddress doesn't search imports.
    std::optional<int> BaseLibpqVersion(const std::shared_ptr<RdsLibLoader>& loader);
}  // namespace DsqlPluginHelper

#endif // DSQL_PLUGIN_HELPER_H_
