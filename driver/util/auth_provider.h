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

#ifndef AUTH_PROVIDER_H_
#define AUTH_PROVIDER_H_

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "aws_sdk_helper.h"
#include "connection_string_keys.h"
#include "rds_strings.h"

// Forward Declarations
namespace Aws {
    namespace Auth {
        class AWSCredentials;
    }
    namespace RDS {
        class RDSClient;
    }
}

enum AuthType : std::uint8_t {
    DATABASE,
    IAM,
    SECRETS_MANAGER,
    ADFS,
    OKTA,
    AWS_SSO,
    DSQL,
    INVALID,
};

static std::map<std::string, AuthType> const AUTH_TABLE = {
    {VALUE_AUTH_DATABASE,   AuthType::DATABASE},
    {VALUE_AUTH_IAM,        AuthType::IAM},
    {VALUE_AUTH_SECRETS,    AuthType::SECRETS_MANAGER},
    {VALUE_AUTH_ADFS,       AuthType::ADFS},
    {VALUE_AUTH_OKTA,       AuthType::OKTA},
    {VALUE_AUTH_SSO,        AuthType::AWS_SSO},
    {VALUE_AUTH_DSQL,       AuthType::DSQL},
};

struct TokenInfo {
    std::string token;
    std::chrono::time_point<std::chrono::steady_clock> expiration_point;
}; // TokenInfo;

struct DBC;

class AuthProvider {
public:
    AuthProvider() = default;
    explicit AuthProvider(const std::string &region);
    AuthProvider(const std::string &region, const std::string &profile);
    AuthProvider(const std::string &region, const Aws::Auth::AWSCredentials& credentials);
    explicit AuthProvider(const std::shared_ptr<Aws::RDS::RDSClient>& rds_client);
    ~AuthProvider();

    virtual std::pair<std::string, bool> GetToken(
        const std::string &server,
        const std::string &region,
        const std::string &port,
        const std::string &username,
        bool use_cache = true,
        std::chrono::milliseconds time_to_expire_ms = DEFAULT_EXPIRATION_MS);
    virtual void UpdateAwsCredential(const Aws::Auth::AWSCredentials& credentials, const std::string &region = "");

    static std::string GetPort(DBC* dbc);
    static std::string GetRegionForProfile(const std::string &profile);
    [[nodiscard]] virtual bool HasResolvedCredentials() const { return credentials_resolved_; }

    static inline const std::chrono::milliseconds
        DEFAULT_EXPIRATION_MS = std::chrono::minutes(15);
    static AuthType AuthTypeFromString(const std::string& auth_type);
    // A token is only valid for the identity that signed it, so the identity is part of the key:
    // a connection signing with different credentials must not be served another's token.
    static std::string BuildCacheKey(
        const std::string &server,
        const std::string &region,
        const std::string &port,
        const std::string &username,
        const std::string &credentials_identity);
    static void ClearCache();

protected:
private:
    void SetUpRdsClient(const Aws::Auth::AWSCredentials& credentials, const std::string &region);
    static inline std::unordered_map<std::string, TokenInfo> token_cache_;
    static inline std::recursive_mutex token_cache_mutex_;
    std::shared_ptr<Aws::RDS::RDSClient> rds_client_;
    bool credentials_resolved_ = true;
    // Set wherever the credentials the RDS client signs with are set, so that the key and the
    // signature always describe the same credentials.
    std::string credentials_identity_;
};

#endif // AUTH_PROVIDER_H_
