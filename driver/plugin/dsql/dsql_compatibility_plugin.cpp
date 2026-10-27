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

#include "dsql_compatibility_plugin.h"

#include <sqlext.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "../../driver.h"
#include "../../error.h"
#include "../../odbcapi.h"
#include "../../odbcapi_rds_helper.h"
#include "../../util/auth_provider.h"
#include "../../util/connection_string_keys.h"
#include "../../util/dsql_connection_lifetime.h"
#include "../../util/dsql_connection_validator.h"
#include "../../util/logger_wrapper.h"
#include "../../util/map_utils.h"
#include "../../util/odbc_helper.h"
#include "../../util/plugin_service.h"
#include "../../util/rds_lib_loader.h"
#include "dsql_auth_plugin.h"
#include "dsql_plugin_helper.h"

namespace {
    // A psqlODBC option the wrapper sets on every Aurora DSQL connection. key and short_key are psqlODBC's keywords,
    // upper-cased as in conn_attr; they aren't wrapper keys, so they reach the base driver.
    struct ForcedOption {
        const char* name;  // psqlODBC's spelling, for the log line
        const char* key;
        const char* short_key;
        const char* value;
        const char* reason;
    };

    constexpr std::array FORCED_OPTIONS = {
        // Rollback level 0: no SAVEPOINT before the second and later statements of a transaction, none around
        // psqlODBC's own queries (psqlODBC 18.00.0003 and later), and no automatic ROLLBACK. Aurora DSQL supports
        // savepoints, but ROLLBACK TO SAVEPOINT doesn't clear its serialization failures (40001), and the wrapper's
        // handling of a transaction left in a failed state is built for this level.
        ForcedOption{
            .name = "Protocol",
            .key = "PROTOCOL",
            .short_key = "A1",
            .value = "7.4-0",
            .reason = "the wrapper disables psqlODBC's automatic savepoints on Aurora DSQL",
        },
        // A query timeout makes psqlODBC send SET statement_timeout before the statement. Aurora DSQL rejects that
        // parameter and enforces its own limits.
        ForcedOption{
            .name = "IgnoreTimeout",
            .key = "IGNORETIMEOUT",
            .short_key = "D9",
            .value = "1",
            .reason = "Aurora DSQL doesn't support statement_timeout",
        },
        // UseDeclareFetch=1 turns every SELECT into DECLARE ... CURSOR WITH HOLD. Aurora DSQL has no cursors.
        ForcedOption{
            .name = "UseDeclareFetch",
            .key = "USEDECLAREFETCH",
            .short_key = "B6",
            .value = "0",
            .reason = "Aurora DSQL doesn't support cursors",
        },
        // No named plans, so no DEALLOCATE when a prepared statement is freed or prepared again. psqlODBC ignores the
        // DEALLOCATE's error, and at rollback level 0 psqlODBC 18.00.0003 and later send it without a SAVEPOINT.
        // Aurora DSQL rejects DEALLOCATE, so the transaction is rolled back, and the COMMIT after it reports success.
        ForcedOption{
            .name = "UseServerSidePrepare",
            .key = "USESERVERSIDEPREPARE",
            .short_key = "C8",
            .value = "0",
            .reason = "freeing a prepared statement inside a transaction can silently roll the transaction back on "
                      "Aurora DSQL",
        },
        // psqlODBC's keyset-driven and updatable cursors add ctid to the select list (and keyset-driven ones refetch
        // by ctid). Aurora DSQL returns no system columns, so each such SELECT fails, and in a transaction that aborts
        // it. Off, psqlODBC makes them static and read-only (01S02) and refuses positioned updates.
        ForcedOption{
            .name = "UpdatableCursors",
            .key = "UPDATABLECURSORS",
            .short_key = "C4",
            .value = "0",
            .reason = "Aurora DSQL doesn't return system columns such as ctid, which psqlODBC's keyset-driven and "
                      "updatable cursors use",
        },
    };

    // Writes the option under its long keyword and removes the short one. The base driver's connection string is
    // sorted by key and psqlODBC reads it from left to right, so the long keyword also wins over the CX flags. Logs
    // when it replaces a different value.
    void Force(std::map<std::string, std::string>& conn_attr, const ForcedOption& option)
    {
        for (const char* key : {option.key, option.short_key}) {
            const auto it = conn_attr.find(key);
            if (it == conn_attr.end()) {
                continue;
            }
            if (it->second != option.value) {
                LOG(WARNING) << "[DSQL] Overriding " << option.name << "=" << it->second << " with " << option.value
                             << ": " << option.reason;
            }
            conn_attr.erase(it);
        }
        conn_attr.emplace(option.key, option.value);
    }

    // An integer attribute value, which ODBC passes in the pointer itself.
    SQLULEN IntegerValue(SQLPOINTER value)
    {
        return static_cast<SQLULEN>(reinterpret_cast<uintptr_t>(value));
    }

    // psqlODBC's own connection attributes for three of the forced options (psqlODBC pgapifunc.h). Set on a live
    // connection they change psqlODBC's setting for later statements, and the wrapper keeps every connection
    // attribute and sets it again after each connect, after the connection string.
    constexpr SQLINTEGER PGOPT_USE_DECLAREFETCH = 65539;
    constexpr SQLINTEGER PGOPT_SERVER_SIDE_PREPARE = 65540;
    constexpr SQLINTEGER PGOPT_IGNORETIMEOUT = 65551;

    struct ForcedAttribute {
        SQLINTEGER attribute;
        const char* name;  // psqlODBC's name, for the message
        // The forced setting. The wrapper takes any non-zero value as on. psqlODBC reads only the low byte (65539,
        // 65540) or the low 32 bits (65551), but on Aurora DSQL the value never reaches it.
        bool on;
        const char* reason;
    };

    constexpr std::array FORCED_ATTRIBUTES = {
        ForcedAttribute{
            .attribute = PGOPT_SERVER_SIDE_PREPARE,
            .name = "SQL_ATTR_PGOPT_SERVER_SIDE_PREPARE",
            .on = false,
            .reason = "freeing a prepared statement inside a transaction can silently roll the transaction back on "
                      "Aurora DSQL",
        },
        ForcedAttribute{
            .attribute = PGOPT_USE_DECLAREFETCH,
            .name = "SQL_ATTR_PGOPT_USE_DECLAREFETCH",
            .on = false,
            .reason = "Aurora DSQL doesn't support cursors",
        },
        ForcedAttribute{
            .attribute = PGOPT_IGNORETIMEOUT,
            .name = "SQL_ATTR_PGOPT_IGNORETIMEOUT",
            .on = true,
            .reason = "Aurora DSQL doesn't support statement_timeout",
        },
    };

    const ForcedAttribute* FindForcedAttribute(SQLINTEGER attribute)
    {
        for (const ForcedAttribute& forced : FORCED_ATTRIBUTES) {
            if (forced.attribute == attribute) {
                return &forced;
            }
        }
        return nullptr;
    }

    // The answer to the application setting one of FORCED_ATTRIBUTES on an Aurora DSQL connection. psqlODBC isn't
    // called and the value isn't kept, so psqlODBC keeps the value of the connection string.
    SQLRETURN KeepForcedAttribute(DBC* dbc, const ForcedAttribute& forced, SQLULEN requested)
    {
        if ((requested != 0) == forced.on) {
            return SQL_SUCCESS;
        }
        const std::string message =
            std::string(forced.name) + " changed to " + (forced.on ? "1" : "0") + ": " + forced.reason;
        LOG(WARNING) << "[DSQL] " << message << " (requested " << requested << ")";
        dbc->err = std::make_unique<ErrInfo>(message.c_str(), WARN_OPTION_VALUE_CHANGED);
        return SQL_SUCCESS_WITH_INFO;
    }

    const std::string QUERY_TIMEOUT_CHANGED =
        "SQL_ATTR_QUERY_TIMEOUT changed to 0: Aurora DSQL doesn't support query timeouts (it limits each transaction to "
        "5 minutes)";

    // The answer to a non-zero query timeout. psqlODBC isn't called, so it keeps the timeout it had: 0, unless a
    // connection-level timeout set before connect was replayed after it. IgnoreTimeout=1 keeps psqlODBC from sending
    // SET statement_timeout either way. INFO, not WARNING: tools set a timeout on every statement.
    SQLRETURN QueryTimeoutChanged(std::unique_ptr<ErrInfo>& err, SQLULEN requested)
    {
        LOG(INFO) << "[DSQL] " << QUERY_TIMEOUT_CHANGED << " (requested " << requested << ")";
        err = std::make_unique<ErrInfo>(QUERY_TIMEOUT_CHANGED.c_str(), WARN_OPTION_VALUE_CHANGED);
        return SQL_SUCCESS_WITH_INFO;
    }

    // Aurora DSQL's only isolation level: snapshot isolation, reported as REPEATABLE READ.
    constexpr SQLUINTEGER DSQL_ISOLATION = SQL_TXN_REPEATABLE_READ;

    const std::string ISOLATION_CHANGED =
        "SQL_ATTR_TXN_ISOLATION changed to SQL_TXN_REPEATABLE_READ: Aurora DSQL runs every transaction at REPEATABLE "
        "READ";
    const std::string SERIALIZABLE_NOT_SUPPORTED =
        "SQL_TXN_SERIALIZABLE isn't supported: Aurora DSQL runs every transaction at REPEATABLE READ (snapshot "
        "isolation). Use SQL_TXN_REPEATABLE_READ, and read the rows a decision depends on with SELECT ... FOR UPDATE.";

    std::string IsolationName(SQLUINTEGER level)
    {
        switch (level) {
            case SQL_TXN_READ_UNCOMMITTED:
                return "SQL_TXN_READ_UNCOMMITTED";
            case SQL_TXN_READ_COMMITTED:
                return "SQL_TXN_READ_COMMITTED";
            case SQL_TXN_SERIALIZABLE:
                return "SQL_TXN_SERIALIZABLE";
            default:
                return std::to_string(level);
        }
    }

    // ODBC lets a driver substitute a higher isolation level, never a lower one; DSQL's REPEATABLE READ allows write
    // skew, which SERIALIZABLE forbids.
    SQLRETURN SetIsolation(DBC* dbc, SQLPOINTER value)
    {
        switch (const auto level = static_cast<SQLUINTEGER>(IntegerValue(value))) {
            case DSQL_ISOLATION:
                return SQL_SUCCESS;
            case SQL_TXN_READ_UNCOMMITTED:
            case SQL_TXN_READ_COMMITTED:
                LOG(WARNING) << "[DSQL] " << ISOLATION_CHANGED << " (requested " << level << ")";
                dbc->err = std::make_unique<ErrInfo>(ISOLATION_CHANGED.c_str(), WARN_OPTION_VALUE_CHANGED);
                return SQL_SUCCESS_WITH_INFO;
            case SQL_TXN_SERIALIZABLE:
                LOG(ERROR) << "[DSQL] " << SERIALIZABLE_NOT_SUPPORTED;
                dbc->err = std::make_unique<ErrInfo>(SERIALIZABLE_NOT_SUPPORTED.c_str(), ERR_INVALID_ATTRIBUTE_VALUE);
                return SQL_ERROR;
            default: {
                const std::string message = "Invalid SQL_ATTR_TXN_ISOLATION value " + std::to_string(level)
                    + ": Aurora DSQL runs every transaction at REPEATABLE READ. Use SQL_TXN_REPEATABLE_READ.";
                LOG(ERROR) << "[DSQL] " << message;
                dbc->err = std::make_unique<ErrInfo>(message.c_str(), ERR_INVALID_ATTRIBUTE_VALUE);
                return SQL_ERROR;
            }
        }
    }

    const std::string TRANSACTION_ROLLED_BACK =
        "The transaction was rolled back, not committed: a statement in it failed, and the transaction was still in a "
        "failed state at commit. Run the whole transaction again.";

    // What every statement fails with while the transaction is in a failed state.
    constexpr std::string_view IN_FAILED_TRANSACTION = "25P02";

    // The end of the warning when the check can't tell: the commit goes ahead, as psqlODBC would make it.
    constexpr std::string_view COMMITTING_UNCHECKED =
        ": committing. If the transaction is in a failed state, the commit saves nothing.";

    // The start of the error when the check fails without 25P02; the check's own message follows.
    constexpr std::string_view NOT_COMMITTED =
        "The transaction was rolled back, not committed: the check before the commit failed with this error: ";

    std::string StateForLog(const std::string& state)
    {
        return state.empty() ? "no SQLSTATE" : state;
    }

    // The check's error, with its SQLSTATE (HY000 when it had none).
    std::unique_ptr<ErrInfo> NotCommittedError(const std::string& message, const std::string& state)
    {
        auto err = std::make_unique<ErrInfo>(message, ERR_GENERAL_ERROR);
        if (!state.empty()) {
            err->sqlstate = state;
            err->is_odbc3_subclass = ErrInfo::IsOdbc3Subclass(state);
        }
        return err;
    }

    // When a statement failed in the transaction, checks with SELECT 1 whether the transaction is still in a failed
    // state, and on 25P02 rolls it back and returns SQL_ERROR with 25S03. When the check fails otherwise, rolls back
    // too and returns SQL_ERROR with the check's error. Otherwise std::nullopt, with a warning when the check couldn't
    // run. Clears the note.
    std::optional<SQLRETURN> RollBackAbortedTransaction(DBC* dbc)
    {
        if (!HasWrappedHandle(dbc) || !dbc->statement_failed_in_transaction.exchange(false)) {
            return std::nullopt;
        }
        const std::shared_ptr<OdbcHelper> helper = dbc->service_container->GetPluginService()->GetOdbcHelper();
        SQLHSTMT probe = SQL_NULL_HSTMT;
        if (!SQL_SUCCEEDED(helper->BaseAllocStmt(&dbc->wrapped_dbc, &probe).fn_result) || probe == SQL_NULL_HSTMT) {
            LOG(WARNING) << "[DSQL] A statement in this transaction failed, and the check before the commit couldn't "
                         << "allocate a statement" << COMMITTING_UNCHECKED;
            return std::nullopt;
        }
        // While the transaction is in a failed state, SELECT 1 fails with 25P02.
        const bool alive = SQL_SUCCEEDED(helper->ExecDirect(&probe, "SELECT 1").fn_result);
        const std::string state = alive ? "" : helper->GetStmtSqlState(probe);
        const std::string probe_message =
            alive || state == IN_FAILED_TRANSACTION ? "" : helper->GetStmtErrorMessage(probe);
        helper->BaseFreeStmt(&probe);
        if (alive) {
            return std::nullopt;
        }
        // psqlODBC's SQLEndTran rolls back in manual-commit mode and after a BEGIN sent as SQL text, which it marks as a
        // manual transaction.
        RdsLibLoader::CallFunctionChecked<RDS_FP_SQLEndTran>(dbc->env->driver_lib_loader, RdsFuncNames::EndTran,
            SQL_HANDLE_DBC, dbc->wrapped_dbc, SQL_ROLLBACK);
        dbc->transaction_status = TRANSACTION_CLOSED;
        if (state != IN_FAILED_TRANSACTION) {
            // A server error leaves the transaction in a failed state too, and after a lost connection psqlODBC can
            // report a commit that sends nothing as a success. The application gets the check's error.
            const std::string message =
                std::string(NOT_COMMITTED) + (probe_message.empty() ? StateForLog(state) : probe_message);
            LOG(WARNING) << "[DSQL] " << message << " (the check before the commit got " << StateForLog(state) << ")";
            dbc->err = NotCommittedError(message, state);
            return SQL_ERROR;
        }
        LOG(WARNING) << "[DSQL] " << TRANSACTION_ROLLED_BACK << " (the check before the commit got " << state << ")";
        dbc->err = std::make_unique<ErrInfo>(TRANSACTION_ROLLED_BACK.c_str(), ERR_TRANSACTION_IS_ROLLED_BACK);  // 25S03
        return SQL_ERROR;
    }
}  // namespace

DsqlCompatibilityPlugin::DsqlCompatibilityPlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin,
                                                 DsqlConnectionLifetime lifetime)
    : BasePlugin(dbc, std::move(next_plugin)), lifetime_(std::move(lifetime))
{
    this->plugin_name_ = "DSQL_COMPATIBILITY";
}

std::shared_ptr<BasePlugin> DsqlCompatibilityPlugin::AddToChain(DBC* dbc, std::shared_ptr<BasePlugin> next)
{
    if (!DsqlConnectionValidator::IsDsqlTarget(dbc->conn_attr)) {
        return next;
    }
    return std::make_shared<DsqlCompatibilityPlugin>(dbc, std::move(next));
}

void DsqlCompatibilityPlugin::ApplyBaseDriverOptions(std::map<std::string, std::string>& conn_attr)
{
    for (const ForcedOption& option : FORCED_OPTIONS) {
        Force(conn_attr, option);
    }
}

SQLRETURN DsqlCompatibilityPlugin::Connect(
    SQLHDBC        ConnectionHandle,
    SQLHWND        WindowHandle,
    SQLTCHAR *     OutConnectionString,
    SQLSMALLINT    BufferLength,
    SQLSMALLINT *  StringLengthPtr,
    SQLUSMALLINT   DriverCompletion)
{
    DBC* dbc = static_cast<DBC*>(ConnectionHandle);
    // What a failed base connect puts back, so that a retry within the connect (Secrets Manager's) or a later connect
    // on the handle starts again from the application's settings and reports the same changes. PWD isn't copied:
    // this plugin doesn't change it, so it keeps the value the connect set.
    auto password = dbc->conn_attr.extract(KEY_DB_PASSWORD);
    std::map<std::string, std::string> conn_attr_as_set = dbc->conn_attr;
    if (!password.empty()) {
        dbc->conn_attr.insert(std::move(password));
    }
    auto attr_map_as_set = dbc->attr_map;
    ApplyBaseDriverOptions(dbc->conn_attr);
    // The 01S02 text for what this connect changes.
    std::string notice;

    // RDS_AUTH_TYPE=DSQL applied its own, stricter defaults in DsqlAuthPlugin. With another auth type (a token in PWD,
    // a secret) a mode psqlODBC runs works today and is left as set. One it would run as disable, which Aurora DSQL
    // refuses, gets TLS. Either way the connect gets the database default, without which it can't work.
    if (AuthProvider::AuthTypeFromString(MapUtils::GetStringValue(dbc->conn_attr, KEY_AUTH_TYPE, "")) != AuthType::DSQL) {
        notice = DsqlAuthPlugin::ApplyTlsDefaults(dbc->conn_attr, DsqlAuthPlugin::TlsPolicy::OTHER_AUTH,
            DsqlAuthPlugin::DefaultRootCert(
                DsqlPluginHelper::BaseLibpqVersion(dbc->env ? dbc->env->driver_lib_loader : nullptr)));
        DsqlAuthPlugin::ApplyDatabaseDefault(dbc->conn_attr);
    }

    // A level set before connect waits in attr_map; DefaultPlugin::Connect would replay it after psqlODBC connects,
    // and psqlODBC would send SET SESSION CHARACTERISTICS. The app is told, as ODBC has it for a substituted value.
    if (const auto it = dbc->attr_map.find(SQL_ATTR_TXN_ISOLATION); it != dbc->attr_map.end()) {
        if (const auto level = static_cast<SQLUINTEGER>(IntegerValue(it->second.first)); level != DSQL_ISOLATION) {
            const std::string changed = "SQL_ATTR_TXN_ISOLATION=" + IsolationName(level)
                + ", set before connect, was changed to SQL_TXN_REPEATABLE_READ: Aurora DSQL runs every transaction at "
                  "REPEATABLE READ.";
            LOG(WARNING) << "[DSQL] " << changed;
            notice += notice.empty() ? changed : " " + changed;
        }
        dbc->attr_map.erase(it);
    }

    // psqlODBC's attributes for the forced options, set before connect, wait in attr_map; DefaultPlugin::Connect would
    // set them again after psqlODBC connects, over the connection string.
    for (const ForcedAttribute& forced : FORCED_ATTRIBUTES) {
        if (const auto it = dbc->attr_map.find(forced.attribute); it != dbc->attr_map.end()) {
            if (const SQLULEN requested = IntegerValue(it->second.first); (requested != 0) != forced.on) {
                LOG(WARNING) << "[DSQL] Ignoring " << forced.name << "=" << requested << " set before connect: "
                             << forced.reason;
            }
            dbc->attr_map.erase(it);
        }
    }

    // The age counts from before the base connect, so it is never less than the server's.
    const DsqlConnectionLifetime::Instant started_at = lifetime_.Now();
    SQLRETURN ret = ConnectNext(
        ConnectionHandle, WindowHandle, OutConnectionString, BufferLength, StringLengthPtr, DriverCompletion);
    if (!SQL_SUCCEEDED(ret)) {
        password = dbc->conn_attr.extract(KEY_DB_PASSWORD);
        dbc->conn_attr = std::move(conn_attr_as_set);
        if (!password.empty()) {
            dbc->conn_attr.insert(std::move(password));
        }
        dbc->attr_map = std::move(attr_map_as_set);
        return ret;
    }
    // RDS_InitializeConnection has checked the value, which is read again on every connect.
    std::string unused_error;
    lifetime_.Start(started_at, DsqlConnectionLifetime::ParseMaxLifetime(dbc->conn_attr, unused_error)
                                    .value_or(DsqlConnectionLifetime::DEFAULT_MAX_LIFETIME));
    // The wrapper keeps one record per handle, so the changes are reported, in one record, only when nothing else is,
    // as DsqlAuthPlugin does.
    if (ret == SQL_SUCCESS && !notice.empty()) {
        ClearError(dbc);
        dbc->err = std::make_unique<ErrInfo>(notice.c_str(), WARN_OPTION_VALUE_CHANGED);
        ret = SQL_SUCCESS_WITH_INFO;
    }
    return ret;
}

std::optional<SQLRETURN> DsqlCompatibilityPlugin::TrySetConnectAttr(
    SQLHDBC        ConnectionHandle,
    SQLINTEGER     Attribute,
    SQLPOINTER     ValuePtr,
    SQLINTEGER     StringLength)
{
    DBC* dbc = static_cast<DBC*>(ConnectionHandle);
    if (const ForcedAttribute* forced = FindForcedAttribute(Attribute)) {
        // Never forwarded or kept: psqlODBC keeps the forced value of the connection string.
        return KeepForcedAttribute(dbc, *forced, IntegerValue(ValuePtr));
    }
    switch (Attribute) {
        case SQL_ATTR_QUERY_TIMEOUT:
            // ODBC 2 sets the timeout for later statements this way (SQLSetConnectOption).
            if (const SQLULEN timeout = IntegerValue(ValuePtr); timeout != 0) {
                return QueryTimeoutChanged(dbc->err, timeout);
            }
            break;
        case SQL_ATTR_TXN_ISOLATION:
            // Never forwarded: psqlODBC would send SET SESSION CHARACTERISTICS, which Aurora DSQL rejects.
            return SetIsolation(dbc, ValuePtr);
        case SQL_ATTR_AUTOCOMMIT:
            // Switching autocommit inside a transaction commits it, and psqlODBC drops that COMMIT's result
            // (CC_set_autocommit), while Aurora DSQL reports write conflicts at COMMIT. So commit through SQLEndTran
            // first, which also rolls back a failed transaction (25S03), and on an error leave autocommit as it is.
            // SQLEndTran takes only the connection's lock, which is recursive and held here.
            if (const SQLULEN mode = IntegerValue(ValuePtr);
                (mode == SQL_AUTOCOMMIT_ON || mode == SQL_AUTOCOMMIT_OFF)
                && (mode == SQL_AUTOCOMMIT_ON) != dbc->auto_commit && HasWrappedHandle(dbc)
                && dbc->conn_status == CONN_CONNECTED) {
                if (const SQLRETURN commit = RDS_SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT); !SQL_SUCCEEDED(commit)) {
                    return commit;
                }
            }
            break;
        default:
            break;
    }
    return BasePlugin::TrySetConnectAttr(ConnectionHandle, Attribute, ValuePtr, StringLength);
}

std::optional<SQLRETURN> DsqlCompatibilityPlugin::TryGetConnectAttr(
    SQLHDBC        ConnectionHandle,
    SQLINTEGER     Attribute,
    SQLPOINTER     ValuePtr,
    SQLINTEGER     BufferLength,
    SQLINTEGER *   StringLengthPtr)
{
    const DBC* dbc = static_cast<DBC*>(ConnectionHandle);
    // No round trip, as a pool's check needs: the answer comes from the connection's age.
    if (Attribute == SQL_ATTR_CONNECTION_DEAD && dbc->conn_status == CONN_CONNECTED && lifetime_.IsRetired()) {
        if (ValuePtr != nullptr) {
            *static_cast<SQLUINTEGER*>(ValuePtr) = static_cast<SQLUINTEGER>(SQL_CD_TRUE);
        }
        if (StringLengthPtr != nullptr) {
            *StringLengthPtr = static_cast<SQLINTEGER>(sizeof(SQLUINTEGER));
        }
        return SQL_SUCCESS;
    }
    return BasePlugin::TryGetConnectAttr(ConnectionHandle, Attribute, ValuePtr, BufferLength, StringLengthPtr);
}

std::optional<SQLRETURN> DsqlCompatibilityPlugin::TryGetInfo(
    SQLHDBC        ConnectionHandle,
    SQLUSMALLINT   InfoType,
    SQLPOINTER     InfoValuePtr,
    SQLSMALLINT    BufferLength,
    SQLSMALLINT *  StringLengthPtr)
{
    DBC* dbc = static_cast<DBC*>(ConnectionHandle);
    if (InfoType != SQL_TXN_ISOLATION_OPTION || !HasWrappedHandle(dbc)) {
        return BasePlugin::TryGetInfo(ConnectionHandle, InfoType, InfoValuePtr, BufferLength, StringLengthPtr);
    }
    ClearError(dbc);
    // SQL_TXN_ISOLATION_OPTION is a bitmask of the supported levels; Aurora DSQL has one.
    if (InfoValuePtr != nullptr) {
        *static_cast<SQLUINTEGER*>(InfoValuePtr) = DSQL_ISOLATION;
    }
    if (StringLengthPtr != nullptr) {
        *StringLengthPtr = static_cast<SQLSMALLINT>(sizeof(SQLUINTEGER));
    }
    return SQL_SUCCESS;
}

std::optional<SQLRETURN> DsqlCompatibilityPlugin::TrySetStmtAttr(
    SQLHSTMT       StatementHandle,
    SQLINTEGER     Attribute,
    SQLPOINTER     ValuePtr,
    SQLINTEGER     StringLength)
{
    // On Aurora DSQL a non-zero query timeout gets 01S02 and doesn't reach psqlODBC, which wouldn't apply it
    // (IgnoreTimeout=1): Aurora DSQL rejects SET statement_timeout.
    if (const SQLULEN timeout = IntegerValue(ValuePtr); Attribute == SQL_ATTR_QUERY_TIMEOUT && timeout != 0) {
        return QueryTimeoutChanged(static_cast<STMT*>(StatementHandle)->err, timeout);
    }
    return BasePlugin::TrySetStmtAttr(StatementHandle, Attribute, ValuePtr, StringLength);
}

std::optional<SQLRETURN> DsqlCompatibilityPlugin::TryEndTran(
    SQLHDBC        ConnectionHandle,
    SQLSMALLINT    CompletionType)
{
    // A COMMIT of a transaction a failed statement left in a failed state saves nothing, and psqlODBC reports it as a
    // success.
    if (CompletionType == SQL_COMMIT) {
        if (const std::optional<SQLRETURN> rolled_back = RollBackAbortedTransaction(static_cast<DBC*>(ConnectionHandle))) {
            return rolled_back;
        }
    }
    return BasePlugin::TryEndTran(ConnectionHandle, CompletionType);
}
