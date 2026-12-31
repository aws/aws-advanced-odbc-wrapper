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

#ifndef CONNECTION_STRING_HELPER_H_
#define CONNECTION_STRING_HELPER_H_

#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "connection_string_keys.h"
#include "rds_strings.h"

static std::unordered_set<std::string> const SENSITIVE_KEY_SET = {
    KEY_DB_PASSWORD,
    KEY_IDP_PASSWORD,
};

// Accepted for compatibility but no longer honoured, reported back to the application
static std::unordered_set<std::string> const DEPRECATED_KEY_SET = {
    KEY_EXTRA_URL_ENCODE,
};

static std::unordered_set<std::string> const INTERNAL_WRAPPER_KEY_SET = {
    KEY_RDS_TEST_CONN,
    KEY_MONITORING_CONN_UUID,
    KEY_SRW_SKIP,
    KEY_LITERAL_KEYS,
};

static std::unordered_set<std::string> const AWS_ODBC_KEY_SET = {
    KEY_BASE_DRIVER,
    KEY_BASE_DSN,
    KEY_DSN_ONLY_OUTPUT,
    // Pass DSN to avoid loading a default DSN
    KEY_DRIVER,
    KEY_AUTH_TYPE,
    KEY_EXTRA_URL_ENCODE,
    KEY_REGION,
    KEY_AWS_PROFILE,
    KEY_STS_ENDPOINT,
    KEY_TOKEN_EXPIRATION,
    KEY_SECRET_ID,
    KEY_SECRET_REGION,
    KEY_SECRET_ENDPOINT,
    KEY_SECRET_USERNAME_PROPERTY,
    KEY_SECRET_PASSWORD_PROPERTY,
    KEY_IDP_ENDPOINT,
    KEY_IDP_PORT,
    KEY_IDP_USERNAME,
    KEY_IDP_PASSWORD,
    KEY_IDP_ROLE_ARN,
    KEY_IDP_SAML_ARN,
    KEY_HTTP_SOCKET_TIMEOUT,
    KEY_HTTP_CONNECT_TIMEOUT,
    KEY_RELAY_PARTY_ID,
    KEY_APP_ID,
    KEY_LOGIN_URL,
    KEY_LISTEN_PORT,
    KEY_IDP_RESPONSE_TIMEOUT,
    KEY_MFA_TYPE,
    KEY_MFA_PORT,
    KEY_MFA_TIMEOUT,
    KEY_SSO_START_URL,
    KEY_SSO_REGION,
    KEY_SSO_ACCOUNT_ID,
    KEY_SSO_ROLE_NAME,
    KEY_SSO_SESSION_NAME,
    KEY_SSO_LISTEN_PORT,
    KEY_SSO_IDP_RESPONSE_TIMEOUT,
    KEY_SSO_ALLOW_INTERACTIVE,
    KEY_DATABASE_DIALECT,
    KEY_HOST_SELECTOR_STRATEGY,
    KEY_ENABLE_FAILOVER,
    KEY_FAILOVER_MODE,
    KEY_ENDPOINT_TEMPLATE,
    KEY_IGNORE_TOPOLOGY_REQUEST,
    KEY_HIGH_REFRESH_RATE,
    KEY_REFRESH_RATE,
    KEY_FAILOVER_TIMEOUT,
    KEY_CLUSTER_ID,
    KEY_ENABLE_LIMITLESS,
    KEY_LIMITLESS_MODE,
    KEY_LIMITLESS_MONITOR_INTERVAL_MS,
    KEY_ROUTER_MAX_RETRIES,
    KEY_RDS_TEST_CONN,
    KEY_ENABLE_BLUE_GREEN,
    KEY_BG_ID,
    KEY_BG_CONNECT_TIMEOUT_MS,
    KEY_BG_BASELINE_REFRESH_MS,
    KEY_BG_INCREASED_REFRESH_MS,
    KEY_BG_HIGH_REFRESH_MS,
    KEY_BG_SWITCH_TIMEOUT_MS,
    KEY_MONITORING_CONN_UUID,
    KEY_ENABLE_RW_SPLIT,
    KEY_RW_HOST_SELECTOR_STRATEGY,
    KEY_CACHED_READER_KEEP_ALIVE_TIMEOUT_MS,
    KEY_ENABLE_SRW_SPLIT,
    KEY_SRW_VERIFY_CONNS,
    KEY_SRW_READ_ENDPOINT,
    KEY_SRW_WRITE_ENDPOINT,
    KEY_SRW_CONN_TIMEOUT_MS,
    KEY_SRW_CONN_INTERVAL_MS,
    KEY_SRW_VERIFY_INITIAL_CONN_TYPE,
    KEY_SRW_SKIP,
    KEY_ENABLE_CONNECTION_LIFETIME,
    KEY_CONNECTION_LIFETIME_MS,
    KEY_CONNECTION_LIFETIME_ACTION,
    KEY_LITERAL_KEYS,
    KEY_ENABLE_OCC_RETRY,
    KEY_OCC_MAX_RETRIES,
    KEY_OCC_BASE_DELAY_MS,
    KEY_OCC_MAX_DELAY_MS,
    KEY_OCC_JITTER_FACTOR,
    KEY_MAX_CONNECTION_LIFETIME,
};

static std::unordered_map<std::string, std::string> const ALIAS_TO_REAL_MAP = {
    // UID
    {ALIAS_KEY_USERNAME_1, KEY_DB_USERNAME},
    {ALIAS_KEY_USERNAME_2, KEY_DB_USERNAME},
    // PWD
    {ALIAS_KEY_PASSWORD_1, KEY_DB_PASSWORD},
    {ALIAS_KEY_PASSWORD_2, KEY_DB_PASSWORD},
    {ALIAS_KEY_PASSWORD_3, KEY_DB_PASSWORD},
    // Server
    {ALIAS_KEY_SERVER_1, KEY_SERVER},
};

namespace ConnectionStringHelper {
    // Returns false if a value opened with a curly brace is not closed, or is followed by
    // anything other than the attribute separator. Such a value is still parsed as a plain value.
    bool ParseConnectionString(const std::string &conn_str, std::map<std::string, std::string> &conn_map);
    void SetGeneratedPassword(std::map<std::string, std::string> &conn_map, const std::string &password);
    // Copies the attributes parsed from BASE_CONN that are not already set, keeping their braces.
    void MergeBaseConnectionString(const std::map<std::string, std::string> &base_conn_map, std::map<std::string, std::string> &conn_map);
    bool IsLiteralKey(const std::map<std::string, std::string> &conn_map, const std::string &key);
    void SetLiteralKey(std::map<std::string, std::string> &conn_map, const std::string &key, bool literal);
    std::string QuoteValue(const std::string &value, bool force = false);
    std::string BuildMinimumConnectionString(const std::map<std::string, std::string> &conn_map);
    std::string BuildFullConnectionString(const std::map<std::string, std::string> &conn_map);
    std::string MaskSensitiveInformation(const std::string &conn_str);
    std::string RemoveInternalWrapperKeys(const std::string &conn_str);
    std::string BuildDsnOnlyConnectionString(const std::map<std::string, std::string> &conn_map, const std::string &full_conn_str);
    std::vector<std::string> GetDeprecatedKeysInUse(const std::map<std::string, std::string> &conn_map);
    bool IsAwsOdbcKey(const std::string &aws_odbc_key);
    bool IsSensitiveData(const std::string &sensitive_key);
    std::string GetRealKeyName(const std::string &alias_key);
}  // namespace ConnectionStringHelper

#endif // CONNECTION_STRING_HELPER_H_
