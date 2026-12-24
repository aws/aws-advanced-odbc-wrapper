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

#ifndef DIALECT_MYSQL_H
#define DIALECT_MYSQL_H

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "dialect.h"

// What every MySQL deployment shares: the default port, the SQLSTATEs of access and network errors, and the
// statements that make the session read-only or read-write. It has no topology; the deployment dialects add that.
class DialectMySql : virtual public Dialect {
public:
    int GetDefaultPort() override { return DEFAULT_MYSQL_PORT; };
    std::string GetSetReadOnlyQuery() override { return SET_READ_ONLY_QUERY; };
    std::string GetSetReadWriteQuery() override { return SET_READ_WRITE_QUERY; };

    bool IsSqlStateAccessError(const char* sql_state) override {
        std::string state(sql_state);
        return std::ranges::any_of(ACCESS_ERRORS, [&state](const std::string &prefix) {
            return state.starts_with(prefix);
        });
    };

    bool IsSqlStateNetworkError(const char* sql_state) override {
        std::string state(sql_state);
        return std::ranges::any_of(NETWORK_ERRORS, [&state](const std::string &prefix) {
            return state.starts_with(prefix);
        });
    };

    std::optional<bool> DoesStatementSetReadOnly(std::string statement) override {
        if (statement.starts_with(SET_READ_ONLY_QUERY)) {
            return true;
        }
        if (statement.starts_with(SET_READ_WRITE_QUERY)) {
            return false;
        }
        return {};
    }

private:
    const int DEFAULT_MYSQL_PORT = 3306;

    const std::string SET_READ_ONLY_QUERY = "SET SESSION TRANSACTION READ ONLY";

    const std::string SET_READ_WRITE_QUERY = "SET SESSION TRANSACTION READ WRITE";

    const std::vector<std::string> ACCESS_ERRORS = {
        "28P01",
        "28000",  // PAM authentication errors
    };

    const std::vector<std::string> NETWORK_ERRORS = {
        "53",       // insufficient resources
        "57P01",    // admin shutdown
        "57P02",    // crash shutdown
        "57P03",    // cannot connect now
        "58",       // system error (backend)
        "08",       // connection error
        "99",       // unexpected error
        "F0",       // configuration file error (backend)
        "XX",       // internal error (backend)
        "HYT00",    // connection/login timeout expired
        "HY000",    // generic error class used for can't-connect / unknown-host failures
    };
};

#endif // DIALECT_MYSQL_H
