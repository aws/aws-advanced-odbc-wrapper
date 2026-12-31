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

#include "dsql_connection_validator.h"

#include <array>
#include <memory>
#include <string_view>

#include "../dialect/dialect.h"
#include "../driver.h"
#include "../error.h"
#include "../plugin/dsql/dsql_auth_plugin.h"
#include "auth_provider.h"
#include "connection_string_keys.h"
#include "dsql_connection_lifetime.h"
#include "logger_wrapper.h"
#include "map_utils.h"
#include "plugin_service.h"
#include "rds_utils.h"

namespace {
    // The plugins that need Aurora or RDS features Aurora DSQL doesn't have, in the plugin builder's order: Limitless
    // routers, cluster topology (failover, read/write splitting), reader endpoints (simple read/write splitting), the
    // RDS API (custom endpoints), Blue/Green metadata. The Aurora initial connection strategy isn't here: it steps
    // aside for any host that isn't an Aurora cluster endpoint.
    constexpr std::array<const char*, 6> AURORA_ONLY_PLUGIN_KEYS = {
        KEY_ENABLE_LIMITLESS,
        KEY_ENABLE_FAILOVER,
        KEY_ENABLE_SRW_SPLIT,
        KEY_ENABLE_RW_SPLIT,
        KEY_ENABLE_CUSTOM_ENDPOINT,
        KEY_ENABLE_BLUE_GREEN,
    };

    // The auth types whose plugins sign an RDS IAM token, which Aurora DSQL rejects, with their names.
    struct RdsTokenAuthType {
        AuthType type;
        std::string_view name;
    };
    constexpr std::array RDS_TOKEN_AUTH_TYPES = {
        RdsTokenAuthType{.type = AuthType::IAM, .name = VALUE_AUTH_IAM},
        RdsTokenAuthType{.type = AuthType::ADFS, .name = VALUE_AUTH_ADFS},
        RdsTokenAuthType{.type = AuthType::OKTA, .name = VALUE_AUTH_OKTA},
        RdsTokenAuthType{.type = AuthType::AWS_SSO, .name = VALUE_AUTH_SSO},
    };

    // The name of an auth type whose plugin signs an RDS IAM token, or "" for another auth type.
    std::string_view RdsTokenAuthTypeName(AuthType type)
    {
        for (const auto& [token_type, name] : RDS_TOKEN_AUTH_TYPES) {
            if (token_type == type) {
                return name;
            }
        }
        return "";
    }

    // RDS_AUTH_TYPE and DATABASE_DIALECT as the driver reads them: the plugin chain (AuthTypeFromString) and
    // InitDialect (DatabaseDialectFromString), so a check never describes something the driver doesn't do.
    AuthType ReadAuthType(const std::map<std::string, std::string>& conn_attr)
    {
        return AuthProvider::AuthTypeFromString(MapUtils::GetStringValue(conn_attr, KEY_AUTH_TYPE, ""));
    }

    DatabaseDialectType ReadDialect(const std::map<std::string, std::string>& conn_attr)
    {
        return Dialect::DatabaseDialectFromString(MapUtils::GetStringValue(conn_attr, KEY_DATABASE_DIALECT, ""));
    }

    // The key of the host psqlODBC connects to: SERVERNAME when it's set, since psqlODBC reads it as SERVER and it
    // comes later in the connection string, and SERVER otherwise.
    std::string_view HostKey(const std::map<std::string, std::string>& conn_attr)
    {
        return conn_attr.contains(ALIAS_KEY_SERVER_1) ? ALIAS_KEY_SERVER_1 : KEY_SERVER;
    }

    bool IsDsqlEndpoint(const std::map<std::string, std::string>& conn_attr, std::string_view key)
    {
        return RdsUtils::IsDsqlDns(MapUtils::GetStringValue(conn_attr, std::string(key), ""));
    }

    // Why the connection counts as Aurora DSQL, or "" when it doesn't. The auth type comes first, so the reason
    // doesn't depend on whether a cluster ID in SERVER was expanded yet.
    std::string_view DsqlReason(const std::map<std::string, std::string>& conn_attr)
    {
        if (ReadAuthType(conn_attr) == AuthType::DSQL) {
            return "RDS_AUTH_TYPE=DSQL";
        }
        if (const std::string_view key = HostKey(conn_attr); IsDsqlEndpoint(conn_attr, key)) {
            return key == KEY_SERVER ? "SERVER is an Aurora DSQL endpoint" : "SERVERNAME is an Aurora DSQL endpoint";
        }
        if (ReadDialect(conn_attr) == DatabaseDialectType::AURORA_DSQL) {
            return "DATABASE_DIALECT=AURORA_DSQL";
        }
        return "";
    }

    // The key holding an Aurora DSQL endpoint that a token auth plugin would send its token to (the host psqlODBC
    // connects to) or sign it for (IAM_HOST), or "".
    std::string_view DsqlHostKey(const std::map<std::string, std::string>& conn_attr)
    {
        if (const std::string_view key = HostKey(conn_attr); IsDsqlEndpoint(conn_attr, key)) {
            return key;
        }
        if (IsDsqlEndpoint(conn_attr, KEY_IAM_HOST)) {
            return KEY_IAM_HOST;
        }
        return "";
    }
}  // namespace

bool DsqlConnectionValidator::IsDsqlTarget(const std::map<std::string, std::string>& conn_attr)
{
    return !DsqlReason(conn_attr).empty();
}

std::string DsqlConnectionValidator::Validate(const std::map<std::string, std::string>& conn_attr)
{
    // An RDS token can't work when it goes to, or is signed for, an Aurora DSQL endpoint, or on a connection the
    // driver treats as Aurora DSQL by its dialect (a PrivateLink address in SERVER).
    const AuthType auth_type = ReadAuthType(conn_attr);
    const std::string_view reason = DsqlReason(conn_attr);
    if (const std::string_view rds_token = RdsTokenAuthTypeName(auth_type); !rds_token.empty()) {
        const std::string_view host_key = DsqlHostKey(conn_attr);
        if (!host_key.empty() || !reason.empty()) {
            // With an RDS token type, the reason can only be a SERVER or SERVERNAME endpoint (a host key) or the
            // dialect.
            const std::string why = !host_key.empty() ? std::string(host_key) + " is an Aurora DSQL endpoint"
                                                      : std::string(reason);
            return "RDS_AUTH_TYPE=" + std::string(rds_token) + " doesn't work with Aurora DSQL: it signs an RDS "
                   "IAM token, which Aurora DSQL rejects (" + why + "). Use RDS_AUTH_TYPE=DSQL, which signs an Aurora "
                   "DSQL token with the credentials of AWS_PROFILE or the default credential chain; for an AWS IAM "
                   "Identity Center (SSO) profile, run 'aws sso login' first.";
        }
    }

    if (reason.empty()) {
        return "";
    }
    if (auth_type == AuthType::SECRETS_MANAGER) {
        LOG(INFO) << "[DSQL] With RDS_AUTH_TYPE=SECRETS_MANAGER, the secret's password must be a current Aurora DSQL "
                     "token: DSQL accepts no other password. RDS_AUTH_TYPE=DSQL generates the token instead.";
    }
    if (const DatabaseDialectType type = ReadDialect(conn_attr);
        type != DatabaseDialectType::UNKNOWN_DIALECT && type != DatabaseDialectType::AURORA_DSQL) {
        LOG(WARNING) << "[DSQL] DATABASE_DIALECT=" << MapUtils::GetStringValue(conn_attr, KEY_DATABASE_DIALECT, "")
                     << " on an Aurora DSQL connection (" << reason << "): the driver uses that dialect, which expects "
                        "Aurora or RDS topology. Remove DATABASE_DIALECT or set it to AURORA_DSQL.";
    }

    // Enabled exactly as the plugin builder enables them: the value 1.
    std::string enabled_keys;
    for (const char* key : AURORA_ONLY_PLUGIN_KEYS) {
        if (MapUtils::GetStringValue(conn_attr, key, "") == VALUE_BOOL_TRUE) {
            enabled_keys += enabled_keys.empty() ? "" : ", ";
            enabled_keys += key;
        }
    }
    if (enabled_keys.empty()) {
        return "";
    }
    return "Aurora DSQL doesn't support these plugins, which need Aurora or RDS cluster features: " + enabled_keys
           + ". Set them to 0. The driver treats this connection as Aurora DSQL because " + std::string(reason) + ".";
}

bool DsqlConnectionValidator::CheckSettings(DBC* dbc)
{
    std::string error;
    SQL_STATE_CODE state = ERR_CLIENT_UNABLE_TO_ESTABLISH_CONNECTION;
    // SERVER is read below, so the cluster ID is expanded first.
    if (DsqlAuthPlugin::ExpandClusterId(dbc->conn_attr, error, state)) {
        error = Validate(dbc->conn_attr);
    }
    // The OCC retry plugin works only with Aurora DSQL. Validate checks only Aurora DSQL connections, so the rule is here.
    if (error.empty() && MapUtils::GetStringValue(dbc->conn_attr, KEY_ENABLE_OCC_RETRY, "") == VALUE_BOOL_TRUE
        && !IsDsqlTarget(dbc->conn_attr)) {
        error = KEY_ENABLE_OCC_RETRY "=1 works only with Aurora DSQL. Use an Aurora DSQL endpoint as SERVER, or set "
                KEY_AUTH_TYPE "=" VALUE_AUTH_DSQL " or " KEY_DATABASE_DIALECT "=" VALUE_DB_DIALECT_AURORA_DSQL
                "; otherwise set " KEY_ENABLE_OCC_RETRY "=0.";
    }
    // The driver retires only Aurora DSQL connections. Validate returns early off Aurora DSQL, so the rule is here.
    if (error.empty() && DsqlConnectionLifetime::IsSet(dbc->conn_attr) && !IsDsqlTarget(dbc->conn_attr)) {
        error = KEY_MAX_CONNECTION_LIFETIME "=" + dbc->conn_attr.at(KEY_MAX_CONNECTION_LIFETIME)
                + " works only with Aurora DSQL. Use an Aurora DSQL endpoint as SERVER, or set " KEY_AUTH_TYPE "="
                  VALUE_AUTH_DSQL " or " KEY_DATABASE_DIALECT "=" VALUE_DB_DIALECT_AURORA_DSQL "; otherwise set "
                  KEY_MAX_CONNECTION_LIFETIME "=0.";
    }
    // The plugin service and chain stay from the handle's first connect, so they fit only a target of the same kind.
    const std::shared_ptr<PluginService> plugin_service = dbc->service_container->GetPluginService();
    if (error.empty() && plugin_service) {
        const bool first_was_dsql = IsDsqlTarget(plugin_service->GetOriginalConnAttr());
        const std::string_view reason = DsqlReason(dbc->conn_attr);
        if (first_was_dsql && reason.empty()) {
            error = "This connection handle was first used to connect to Aurora DSQL, and these settings aren't "
                    "Aurora DSQL: none of RDS_AUTH_TYPE=DSQL, an Aurora DSQL endpoint as SERVERNAME (or SERVER when "
                    "SERVERNAME isn't set), or DATABASE_DIALECT=AURORA_DSQL is set. Allocate a new connection handle "
                    "to connect to another database.";
        } else if (!first_was_dsql && !reason.empty()) {
            error = "This connection handle was first used to connect to another database, and the driver treats "
                    "this connection as Aurora DSQL because " + std::string(reason) + ". Allocate a new connection "
                    "handle to connect to Aurora DSQL.";
        }
    }
    if (error.empty()) {
        return true;
    }
    LOG(ERROR) << "[DSQL] " << error;
    ClearError(dbc);
    dbc->err = std::make_unique<ErrInfo>(error.c_str(), state);
    return false;
}
