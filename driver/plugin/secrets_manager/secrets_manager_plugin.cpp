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

#include "secrets_manager_plugin.h"

#include <aws/secretsmanager/SecretsManagerClient.h>
#include <aws/secretsmanager/model/GetSecretValueRequest.h>

#include <aws/core/auth/AWSCredentials.h>
#include <aws/core/auth/AWSCredentialsProviderChain.h>
#include <aws/core/client/ClientConfiguration.h>

#include "../../util/auth_provider.h"
#include "../../util/aws_sdk_helper.h"
#include "../../util/connection_string_keys.h"
#include "../../util/map_utils.h"

namespace {
    // 28000, not 08001, as in BaseTokenAuthPlugin: without the secret's user and password there is nothing to log in
    // with, and the initial connection strategy would retry an 08 error until its timeout.
    constexpr SQL_STATE_CODE CREDENTIAL_ERROR = ERR_INVALID_AUTHORIZATION_SPECIFICATION;
}  // namespace

SecretsManagerPlugin::SecretsManagerPlugin(DBC *dbc) : SecretsManagerPlugin(dbc, nullptr) {}

SecretsManagerPlugin::SecretsManagerPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin) : SecretsManagerPlugin(dbc, next_plugin, nullptr) {}

SecretsManagerPlugin::SecretsManagerPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin, const std::shared_ptr<Aws::SecretsManager::SecretsManagerClient>& client) : BasePlugin(dbc, next_plugin)
{
    this->plugin_name_ = "SECRETS_MANAGER";

    const std::string secret_id = MapUtils::GetStringValue(dbc->conn_attr, KEY_SECRET_ID, "");
    std::string region = MapUtils::GetStringValue(dbc->conn_attr, KEY_SECRET_REGION, "");
    const std::string endpoint = MapUtils::GetStringValue(dbc->conn_attr, KEY_SECRET_ENDPOINT, "");
    const std::string profile = MapUtils::GetStringValue(dbc->conn_attr, KEY_AWS_PROFILE, "");

    expiration_ms_ = MapUtils::GetSecondsValue(
        dbc->conn_attr, KEY_TOKEN_EXPIRATION,
        std::chrono::duration_cast<std::chrono::seconds>(DEFAULT_EXPIRATION_MS));

    username_key_ = MapUtils::GetStringValue(dbc->conn_attr, KEY_SECRET_USERNAME_PROPERTY, DEFAULT_SECRET_USERNAME_KEY);
    password_key_ = MapUtils::GetStringValue(dbc->conn_attr, KEY_SECRET_PASSWORD_PROPERTY, DEFAULT_SECRET_PASSWORD_KEY);

    if (username_key_.empty() || password_key_.empty()) {
        LOG(ERROR) << "SECRET_USERNAME_PROPERTY and SECRET_PASSWORD_PROPERTY cannot be empty strings";
        ClearError(dbc);
        dbc->err = std::make_unique<ErrInfo>("SECRET_USERNAME_PROPERTY and SECRET_PASSWORD_PROPERTY cannot be empty strings. Please review the values set and ensure they match the values in the Secret value.", WARN_INVALID_CONNECTION_STRING_ATTRIBUTE);
        return;
    }

    if (std::smatch matches; std::regex_search(secret_id, matches, SECRETS_ARN_REGION_PATTERN) && !matches.empty()) {
        region = matches[1];
    }

    if (region.empty() && !profile.empty()) {
        region = AuthProvider::GetRegionForProfile(profile);
    }

    if (region.empty()) {
        LOG(ERROR) << "Could not determine secret region";
        ClearError(dbc);
        dbc->err = std::make_unique<ErrInfo>("Could not determine secret region.", WARN_INVALID_CONNECTION_STRING_ATTRIBUTE);
        return;
    }

    if (secret_id.empty()) {
        LOG(ERROR) << "Missing required parameter 'SECRET_ID'";
        ClearError(dbc);
        dbc->err = std::make_unique<ErrInfo>("Missing required parameter 'SECRET_ID'.", WARN_INVALID_CONNECTION_STRING_ATTRIBUTE);
        return;
    }

    secret_key_ = secret_id + "-" + region;

    AwsSdkHelper::Init();
    if (client) {
        secrets_manager_client_ = client;
    } else {
        Aws::Client::ClientConfiguration client_config;
        if (!endpoint.empty()) {
            client_config.endpointOverride = endpoint;
        }
        client_config.region = region;
        if (profile.empty()) {
            secrets_manager_client_ = std::make_shared<Aws::SecretsManager::SecretsManagerClient>(client_config);
        } else {
            Aws::Client::ClientConfiguration::CredentialProviderConfiguration credential_config;
            credential_config.profile = profile;
            const Aws::Auth::AWSCredentials credentials =
                Aws::Auth::DefaultAWSCredentialsProviderChain(credential_config).GetAWSCredentials();
            secrets_manager_client_ = std::make_shared<Aws::SecretsManager::SecretsManagerClient>(credentials, client_config);
        }
    }

    secret_request_ = Aws::SecretsManager::Model::GetSecretValueRequest{};
    secret_request_.SetSecretId(secret_id);
}

SecretsManagerPlugin::~SecretsManagerPlugin()
{
    if (secrets_manager_client_) {
        secrets_manager_client_.reset();
        AwsSdkHelper::Shutdown();
    }
}

SQLRETURN SecretsManagerPlugin::Connect(
    SQLHDBC        ConnectionHandle,
    SQLHWND        WindowHandle,
    SQLTCHAR *     OutConnectionString,
    SQLSMALLINT    BufferLength,
    SQLSMALLINT *  StringLengthPtr,
    SQLUSMALLINT   DriverCompletion)
{
    LOG(INFO) << "Entering Connect";
    SQLRETURN ret = SQL_ERROR;
    DBC* dbc = static_cast<DBC*>(ConnectionHandle);

    if (!secrets_manager_client_) {
        LOG(ERROR) << "Secrets Manager plugin was not properly initialized";
        return SQL_ERROR;
    }

    {
        const std::lock_guard<std::recursive_mutex> lock_guard(secrets_cache_mutex_);
        if (secrets_cache_.contains(secret_key_)) {
            LOG(INFO) << "Found secrets in cache";
            const std::chrono::time_point<std::chrono::steady_clock> curr_time = std::chrono::steady_clock::now();
            const Secret cached_secret = secrets_cache_.at(secret_key_);
            if (curr_time < cached_secret.expiration_point) {
                dbc->conn_attr.insert_or_assign(KEY_DB_USERNAME, cached_secret.username);
                dbc->conn_attr.insert_or_assign(KEY_DB_PASSWORD, cached_secret.password);
                ret = ConnectNext(ConnectionHandle, WindowHandle, OutConnectionString, BufferLength, StringLengthPtr, DriverCompletion);
            } else {
                LOG(INFO) << "Existing secrets are expired";
                secrets_cache_.erase(secret_key_);
            }
        }
    }

    if (SQL_SUCCEEDED(ret)) {
        return ret;
    }

    Aws::SecretsManager::Model::GetSecretValueOutcome request_outcome = secrets_manager_client_->GetSecretValue(secret_request_);

    if (request_outcome.IsSuccess()) {
        const Secret secret = ParseSecret(request_outcome.GetResult().GetSecretString(), username_key_, password_key_, expiration_ms_);
        if (secret.username.empty() || secret.password.empty()) {
            const std::string fail_msg = "Secrets Manager did not return any database credentials, please verify the values set via SECRET_USERNAME_PROPERTY and SECRET_PASSWORD_PROPERTY and ensure they match the values in the Secret value.";
            LOG(ERROR) << fail_msg;
            ClearError(dbc);
            dbc->err = std::make_unique<ErrInfo>(fail_msg, CREDENTIAL_ERROR);
            return SQL_ERROR;
        }
        {
            const std::lock_guard<std::recursive_mutex> lock_guard(secrets_cache_mutex_);
            secrets_cache_.insert_or_assign(secret_key_, secret);
        }

        dbc->conn_attr.insert_or_assign(KEY_DB_USERNAME, secret.username);
        dbc->conn_attr.insert_or_assign(KEY_DB_PASSWORD, secret.password);
        return ConnectNext(ConnectionHandle, WindowHandle, OutConnectionString, BufferLength, StringLengthPtr, DriverCompletion);
    }
    LOG(ERROR) << "Failed to get secrets from Secrets Manager.";
    ClearError(dbc);
    const std::string fail_msg = "Failed to obtain secrets with error: [" + request_outcome.GetError().GetMessage() + "]";
    dbc->err = std::make_unique<ErrInfo>(fail_msg, CREDENTIAL_ERROR);
    return SQL_ERROR;
}

Secret SecretsManagerPlugin::ParseSecret(const std::string &secret_string, const std::string &username_key, const std::string &password_key, const std::chrono::milliseconds expiration) {
    const std::chrono::time_point<std::chrono::steady_clock> curr_time = std::chrono::steady_clock::now();

    const Aws::Utils::Json::JsonValue json_value(secret_string);
    const Aws::Utils::Json::JsonView view = json_value.View();

    if (view.ValueExists(username_key) && view.ValueExists(password_key)) {
        return Secret{
            .username = view.GetString(username_key),
            .password = view.GetString(password_key),
            .expiration_point = curr_time + expiration,
        };
    }
    return Secret{
        .username = "",
        .password = "",
        .expiration_point = curr_time + expiration,
    };
}

size_t SecretsManagerPlugin::GetSecretsCacheSize() {
    return secrets_cache_.size();
}

void SecretsManagerPlugin::ClearSecretsCache() {
    secrets_cache_.clear();
}
