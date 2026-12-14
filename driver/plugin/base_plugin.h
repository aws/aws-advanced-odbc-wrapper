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

#ifndef BASE_PLUGIN_H_
#define BASE_PLUGIN_H_

#include "../driver.h"
#include "../error.h"

#include <memory>
#include <optional>

struct DBC;
struct STMT;

class BasePlugin {
public:
    BasePlugin() = default;
    explicit BasePlugin(DBC* dbc);
    BasePlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin);
    virtual ~BasePlugin();

    virtual SQLRETURN Connect(
        SQLHDBC        ConnectionHandle,
        SQLHWND        WindowHandle,
        SQLTCHAR *     OutConnectionString,
        SQLSMALLINT    BufferLength,
        SQLSMALLINT *  StringLengthPtr,
        SQLUSMALLINT   DriverCompletion);

    virtual SQLRETURN Execute(
        SQLHSTMT       StatementHandle,
        SQLTCHAR *     StatementText = nullptr,
        SQLINTEGER     TextLength = -1);

    // Called after SQLSetConnectAttr has been applied to the underlying connection and recorded on the DBC,
    // so plugins can react to attributes that affect their behaviour (e.g. SQL_ATTR_ACCESS_MODE).
    virtual SQLRETURN SetConnectAttr(
        SQLHDBC        ConnectionHandle,
        SQLINTEGER     Attribute,
        SQLPOINTER     ValuePtr,
        SQLINTEGER     StringLength);

    virtual void ReleaseResources();

    // A plugin can answer these calls in place of the base driver. Unless overridden, each forwards to the next plugin;
    // at the end of the chain it answers nothing (std::nullopt), and the caller goes on to the base driver.
    virtual std::optional<SQLRETURN> TrySetConnectAttr(
        SQLHDBC        ConnectionHandle,
        SQLINTEGER     Attribute,
        SQLPOINTER     ValuePtr,
        SQLINTEGER     StringLength);

    virtual std::optional<SQLRETURN> TryGetInfo(
        SQLHDBC        ConnectionHandle,
        SQLUSMALLINT   InfoType,
        SQLPOINTER     InfoValuePtr,
        SQLSMALLINT    BufferLength,
        SQLSMALLINT *  StringLengthPtr);

    virtual std::optional<SQLRETURN> TrySetStmtAttr(
        SQLHSTMT       StatementHandle,
        SQLINTEGER     Attribute,
        SQLPOINTER     ValuePtr,
        SQLINTEGER     StringLength);

    virtual std::optional<SQLRETURN> TryEndTran(
        SQLHDBC        ConnectionHandle,
        SQLSMALLINT    CompletionType);

protected:
    SQLRETURN SetConnectAttrNext(
        SQLHDBC        ConnectionHandle,
        SQLINTEGER     Attribute,
        SQLPOINTER     ValuePtr,
        SQLINTEGER     StringLength);

    SQLRETURN ConnectNext(
        SQLHDBC        ConnectionHandle,
        SQLHWND        WindowHandle,
        SQLTCHAR *     OutConnectionString,
        SQLSMALLINT    BufferLength,
        SQLSMALLINT *  StringLengthPtr,
        SQLUSMALLINT   DriverCompletion);

    SQLRETURN ExecuteNext(
        SQLHSTMT       StatementHandle,
        SQLTCHAR *     StatementText,
        SQLINTEGER     TextLength);

    // Plugin chain read / assign 
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
    // TODO - Rethink this, DBC will have reference this, and this will reference the DBC
    std::shared_ptr<BasePlugin> next_plugin_ = nullptr;
    std::string plugin_name_;
    // NOLINTEND(misc-non-private-member-variables-in-classes)

private:
};

#endif // BASE_PLUGIN_H_
