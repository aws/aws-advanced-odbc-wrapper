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

#include "sql_query_analyzer.h"

#include <algorithm>
#include <optional>
#include <string_view>

#include "rds_strings.h"

namespace {
constexpr std::string_view WHITESPACE = " \t\n\v\f\r";

bool IsWhitespace(const char c)
{
    return WHITESPACE.find(c) != std::string_view::npos;
}

// Replaces each /* */ comment, with the whitespace around it, by one space, as the regex \s*/\*(.*?)\*/\s* did: a
// comment that doesn't close before the end of its line stays. Linear: std::regex recursed once per character and
// could overflow the stack on a long text.
std::string ReplaceComments(const std::string& text)
{
    std::string out;
    size_t copied = 0;
    size_t open = text.find("/*");
    size_t close = std::string::npos;
    while (open != std::string::npos) {
        // A */ found for an earlier /* is also the first one after this /* if it lies after it.
        if (close == std::string::npos || close < open + 2) {
            close = text.find("*/", open + 2);
            if (close == std::string::npos) {
                break;
            }
        }
        const size_t line_end = std::string_view(text).substr(open + 2, close - open - 2).find_first_of("\r\n");
        if (line_end != std::string_view::npos) {
            open = text.find("/*", open + 2 + line_end);
            continue;
        }
        size_t start = open;
        while (start > copied && IsWhitespace(text[start - 1])) {
            start--;
        }
        size_t end = close + 2;
        while (end < text.size() && IsWhitespace(text[end])) {
            end++;
        }
        out.append(text, copied, start - copied).append(" ");
        copied = end;
        open = text.find("/*", end);
    }
    return out.append(text, copied);
}

// Replaces each run of spaces by one space, as the regex " +" did.
std::string CollapseSpaces(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c != ' ' || out.empty() || out.back() != ' ') {
            out.push_back(c);
        }
    }
    return out;
}

std::string_view SkipWhitespace(const std::string_view text)
{
    return text.substr(std::min(text.find_first_not_of(WHITESPACE), text.size()));
}

// The text after SET AUTOCOMMIT when an upper-cased statement starts with it, after any comments; nullopt when it
// doesn't, as for a column such as AUTOCOMMIT_MODE or the words inside a literal.
std::optional<std::string_view> AfterSetAutoCommit(std::string_view statement)
{
    constexpr std::string_view SET_AUTOCOMMIT = "SET AUTOCOMMIT";
    while (true) {
        statement = SkipWhitespace(statement);
        if (statement.starts_with("/*")) {
            const size_t close = statement.find("*/", 2);
            if (close == std::string_view::npos) {
                return std::nullopt;
            }
            statement.remove_prefix(close + 2);
        } else if (statement.starts_with("--") || statement.starts_with('#')) {
            const size_t line_end = statement.find('\n');
            if (line_end == std::string_view::npos) {
                return std::nullopt;
            }
            statement.remove_prefix(line_end + 1);
        } else {
            break;
        }
    }
    if (!statement.starts_with(SET_AUTOCOMMIT)) {
        return std::nullopt;
    }
    statement.remove_prefix(SET_AUTOCOMMIT.size());
    if (!statement.empty() && statement.front() != '=' && !statement.starts_with(":=")
        && !IsWhitespace(statement.front())) {
        return std::nullopt;
    }
    return statement;
}
} // namespace

std::string SqlQueryAnalyzer::GetFirstSqlStatement(const std::string &statement)
{
    std::vector<std::string> query_list = ParseMultiStatement(statement);
    if (query_list.empty()) {
        return statement;
    }
    const std::string& first_statement = query_list.front();
    std::string first_statement_upper = RDS_STR_UPPER(first_statement);
    // Remove spaces and comments (/* */)
    first_statement_upper = ReplaceComments(first_statement_upper);
    first_statement_upper = TrimStr(first_statement_upper);

    return first_statement_upper;
}

std::vector<std::string> SqlQueryAnalyzer::ParseMultiStatement(const std::string &statement)
{
    std::string local_statement(statement);
    if (local_statement.empty()) {
        return {};
    }

    local_statement = TrimStr(local_statement);
    if (local_statement.empty()) {
        return {};
    }

    // Remove comments
    local_statement = ReplaceComments(local_statement);

    // Remove spaces
    local_statement = CollapseSpaces(local_statement);

    std::string delimiter = ";";
    std::vector<std::string> stmts = SplitStr(local_statement, delimiter);

    for (auto & stmt : stmts) {
        stmt = TrimStr(stmt);
    }

    return stmts;
}

bool SqlQueryAnalyzer::DoesOpenTransaction(const std::string &statement)
{
    const std::string first_statement = GetFirstSqlStatement(statement);
    return IsStatementStartingTransaction(first_statement);
}

bool SqlQueryAnalyzer::DoesCloseTransaction(DBC* dbc, const std::string &statement)
{
    if (DoesSwitchAutoCommitFalseTrue(dbc, statement)) {
        return true;
    }

    const std::string first_statement = GetFirstSqlStatement(statement);
    return IsStatementClosingTransaction(first_statement);
}

bool SqlQueryAnalyzer::IsStatementStartingTransaction(const std::string &statement)
{
    return statement.starts_with("BEGIN")
        || statement.starts_with("START TRANSACTION")
        || statement.starts_with("SET AUTOCOMMIT = 0");
}

bool SqlQueryAnalyzer::IsStatementClosingTransaction(const std::string &statement)
{
    return statement.starts_with("COMMIT")
        || statement.starts_with("ROLLBACK")
        || statement.starts_with("END")
        || statement.starts_with("ABORT");
}

bool SqlQueryAnalyzer::IsStatementSettingAutoCommit(const std::string &statement)
{
    return AfterSetAutoCommit(GetFirstSqlStatement(statement)).has_value();
}

bool SqlQueryAnalyzer::DoesSwitchAutoCommitFalseTrue(DBC* dbc, const std::string &statement)
{
    const bool last_auto_commit = dbc->auto_commit;
    const bool new_auto_commit = GetAutoCommitValueFromSqlStatement(statement).value_or(false);
    return !last_auto_commit && new_auto_commit;
}

std::optional<bool> SqlQueryAnalyzer::GetAutoCommitValueFromSqlStatement(const std::string &statement)
{
    const std::string first_statement = GetFirstSqlStatement(statement);
    const std::optional<std::string_view> after = AfterSetAutoCommit(first_statement);
    if (!after) {
        return std::nullopt;
    }
    std::string_view value = SkipWhitespace(*after);
    if (value.starts_with('=')) {
        value.remove_prefix(1);
    } else if (value.starts_with(":=") || (value.starts_with("TO") && value.size() > 2 && IsWhitespace(value[2]))) {
        value.remove_prefix(2);
    } else {
        return std::nullopt;
    }
    value = SkipWhitespace(value);
    // One word of letters, digits and _, quoted or not. Any other value, such as DEFAULT or a variable, is unknown.
    value = value.substr(0, value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_'\""));
    if (value.size() >= 2 && (value.front() == '\'' || value.front() == '"') && value.back() == value.front()) {
        value = value.substr(1, value.size() - 2);
    }
    if (value == "1" || value == "ON" || value == "TRUE") {
        return true;
    }
    if (value == "0" || value == "OFF" || value == "FALSE") {
        return false;
    }
    return std::nullopt;
}

std::optional<bool> SqlQueryAnalyzer::DoesSetReadOnly(const std::string &statement, std::shared_ptr<Dialect> dialect)
{
    const std::vector<std::string> statements = ParseMultiStatement(statement);
    std::optional<bool> does_set_read_only = {};
    for (const std::string &stmt : statements) {
        if (const std::optional<bool> ret = dialect->DoesStatementSetReadOnly(RDS_STR_UPPER(stmt)); ret.has_value()) {
            does_set_read_only = ret;
        }
    }
    return does_set_read_only;
}

bool SqlQueryAnalyzer::IsReadOnlyStatement(const std::string& statement)
{
    // Split here: ParseMultiStatement drops the text after the last semicolon
    const std::string text = ReplaceComments(RDS_STR_UPPER(statement));
    bool any = false;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = std::min(text.find(';', start), text.size());
        const std::string_view single = SkipWhitespace(std::string_view(text).substr(start, end - start));
        start = end + 1;
        if (single.empty()) {
            continue;
        }
        any = true;
        const bool reads = single.starts_with("SELECT ") || single.starts_with("SELECT\t") || single.starts_with("SELECT\n")
            || single.starts_with("SHOW ");
        // Locking reads, and SELECT ... INTO (a table, a file or a variable), are not plain reads
        if (!reads || single.find(" INTO ") != std::string_view::npos
            || single.find(" FOR UPDATE") != std::string_view::npos
            || single.find(" FOR SHARE") != std::string_view::npos) {
            return false;
        }
    }
    return any;
}
