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

#ifndef SQL_QUERY_ANALYZER_H_
#define SQL_QUERY_ANALYZER_H_

#include <vector>

#include "../dialect/dialect.h"
#include "../driver.h"
#include "rds_strings.h"

class SqlQueryAnalyzer {
public:
    static std::string GetFirstSqlStatement(const std::string& statement);
    static std::vector<std::string> ParseMultiStatement(const std::string& statement);
    static bool DoesOpenTransaction(const std::string& statement);
    static bool DoesCloseTransaction(DBC* dbc, const std::string& statement);
    static bool IsStatementStartingTransaction(const std::string& statement);
    static bool IsStatementClosingTransaction(const std::string& statement);
    static bool IsStatementSettingAutoCommit(const std::string& statement);
    static bool DoesSwitchAutoCommitFalseTrue(DBC* dbc, const std::string& statement);
    static std::optional<bool> GetAutoCommitValueFromSqlStatement(const std::string& statement);
    static bool IsReadOnlyStatement(const std::string& statement);
    static std::optional<bool> DoesSetReadOnly(const std::string &statement,
                                               std::shared_ptr<Dialect> dialect);
};

#endif // SQL_QUERY_ANALYZER_H_
