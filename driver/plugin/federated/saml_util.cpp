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

#include "saml_util.h"

#include <chrono>
#include <map>
#include <memory>
#include <mutex>

#include <aws/core/utils/Array.h>
#include <aws/core/utils/HashingUtils.h>
#include <aws/core/utils/crypto/Factories.h>
#include <aws/core/utils/crypto/SecureRandom.h>
#include <aws/sts/model/AssumeRoleWithSAMLRequest.h>

#include "../../util/aws_sdk_helper.h"
#include "../../util/connection_string_keys.h"
#include "../../util/logger_wrapper.h"
#include "../../util/map_utils.h"
#include "../../util/rds_strings.h"
#include "../../util/rds_utils.h"

namespace {
constexpr size_t HMAC_SECRET_LENGTH = 32;

// Random per-process key. Never stored or logged.
Aws::Utils::ByteBuffer GenerateHmacSecret() {
    Aws::Utils::ByteBuffer buffer(HMAC_SECRET_LENGTH);
    Aws::Utils::Crypto::CreateSecureRandomBytesImplementation()
        ->GetBytes(buffer.GetUnderlyingData(), buffer.GetLength());
    return buffer;
}

const Aws::Utils::ByteBuffer& CacheKeyHmacSecret() {
    static const Aws::Utils::ByteBuffer SECRET = GenerateHmacSecret();
    return SECRET;
}

std::string EscapeCacheKeyComponent(const std::string& component) {
    std::string str;
    for (const char c : component) {
        if (c == '\\' || c == ':') {
            str += '\\';
        }
        str += c;
    }
    return str;
}
}  // namespace

SamlUtil::SamlUtil(std::map<std::string, std::string> connection_attributes)
    : SamlUtil(std::move(connection_attributes), nullptr, nullptr) {}

SamlUtil::SamlUtil(
    std::map<std::string, std::string> connection_attributes,
    const std::shared_ptr<Aws::Http::HttpClient>& http_client,
    const std::shared_ptr<Aws::STS::STSClient>& sts_client)
{
    ParseIdpConfig(connection_attributes);
    AwsSdkHelper::Init();
    if (http_client) {
        this->http_client_ = http_client;
    } else {
        Aws::Client::ClientConfiguration http_client_config;
        if (connection_attributes.contains(KEY_HTTP_SOCKET_TIMEOUT)) {
            const int socket_timeout = MapUtils::GetIntValue(
                connection_attributes, KEY_HTTP_SOCKET_TIMEOUT, DEFAULT_SOCKET_TIMEOUT_MS);
            http_client_config.requestTimeoutMs = socket_timeout > 0 ? socket_timeout : DEFAULT_SOCKET_TIMEOUT_MS;
        }
        if (connection_attributes.contains(KEY_HTTP_CONNECT_TIMEOUT)) {
            const int connect_timeout = MapUtils::GetIntValue(
                connection_attributes, KEY_HTTP_CONNECT_TIMEOUT, DEFAULT_CONNECT_TIMEOUT_MS);
            http_client_config.connectTimeoutMs = connect_timeout > 0 ? connect_timeout : DEFAULT_CONNECT_TIMEOUT_MS;
        }
        http_client_config.followRedirects = Aws::Client::FollowRedirectsPolicy::ALWAYS;
        this->http_client_ = Aws::Http::CreateHttpClient(http_client_config);
    }

    if (sts_client) {
        this->sts_client_ = sts_client;
    } else {
        std::string region = MapUtils::GetStringValue(connection_attributes, KEY_REGION, "");
        if (region.empty()) {
            region = connection_attributes.contains(KEY_SERVER) ?
                RdsUtils::GetRdsRegion(connection_attributes.at(KEY_SERVER))
                : Aws::Region::US_EAST_1;
        }
        Aws::STS::STSClientConfiguration sts_client_config;
        sts_client_config.region = region;
        // STS_ENDPOINT overrides the resolved endpoint for non-commercial partitions (e.g. GovCloud: https://sts.us-gov-west-1.amazonaws.com)
        // where the SDK does not reliably resolve the regional STS endpoint from region alone.
        const std::string sts_endpoint = MapUtils::GetStringValue(connection_attributes, KEY_STS_ENDPOINT, "");
        if (!sts_endpoint.empty()) {
            sts_client_config.endpointOverride = sts_endpoint;
        }
        this->sts_client_ = std::make_shared<Aws::STS::STSClient>(sts_client_config);
    }
}

SamlUtil::~SamlUtil()
{
    if (http_client_) {
        http_client_ = nullptr;
    }
    if (sts_client_) {
        sts_client_ = nullptr;
    }
    AwsSdkHelper::Shutdown();
}

Aws::Auth::AWSCredentials SamlUtil::GetAwsCredentials(const std::string &assertion)
{
    Aws::STS::Model::AssumeRoleWithSAMLRequest sts_req;
    sts_req.SetRoleArn(idp_role_arn_);
    sts_req.SetPrincipalArn(idp_saml_arn_);
    sts_req.SetSAMLAssertion(assertion);

    const Aws::Utils::Outcome<Aws::STS::Model::AssumeRoleWithSAMLResult, Aws::STS::STSError> outcome =
        sts_client_->AssumeRoleWithSAML(sts_req);

    if (!outcome.IsSuccess()) {
        LOG(ERROR) << "STS failed to assume role: " << outcome.GetError().GetMessage();
        LOG(ERROR) << "STS error type: " << static_cast<int>(outcome.GetError().GetErrorType());
        return {};
    }

    LOG(INFO) << "STS AssumeRoleWithSAML succeeded";
    const Aws::STS::Model::AssumeRoleWithSAMLResult &result = outcome.GetResult();
    const Aws::STS::Model::Credentials &temp_credentials = result.GetCredentials();
    const Aws::Auth::AWSCredentials credentials = Aws::Auth::AWSCredentials(
        temp_credentials.GetAccessKeyId(), temp_credentials.GetSecretAccessKey(), temp_credentials.GetSessionToken());
    return credentials;
}

std::shared_ptr<SamlUtil::CacheEntry> SamlUtil::GetOrCreateEntry(const std::string& key) {
    const std::lock_guard<std::mutex> lock(cred_cache_mutex_);

    // Remove stale entries in cache.
    std::erase_if(cred_cache_, [](const auto& item) { return IsStale(item.second); });

    auto& entry = cred_cache_[key];
    if (entry == nullptr) {
        entry = std::make_shared<CacheEntry>();
    }
    return entry;
}

// Caller must hold cred_cache_mutex_.
bool SamlUtil::IsStale(const std::shared_ptr<CacheEntry>& entry) {
    if (entry.use_count() != 1) {
        return false;
    }
    // Attempts to grab lock, if it can't, skips this entry.
    const std::unique_lock<std::mutex> entry_lock(entry->mutex, std::try_to_lock);
    if (!entry_lock.owns_lock()) {
        return false;
    }
    return !entry->cached || entry->cached->creds.IsExpiredOrEmpty() ||
           std::chrono::system_clock::now() - entry->cached->fetched_at >= CRED_CACHE_TTL;
}

size_t SamlUtil::CredentialsCacheSize() {
    const std::lock_guard<std::mutex> lock(cred_cache_mutex_);
    return cred_cache_.size();
}

Aws::Auth::AWSCredentials SamlUtil::GetCredentials() {
    const std::shared_ptr<CacheEntry> entry = GetOrCreateEntry(BuildCacheKey());
    // Callers for same identity wait so only one sign on occurs. Different identities run in parallel.
    const std::lock_guard<std::mutex> lock(entry->mutex);

    // Cache hit
    if (entry->cached && (std::chrono::system_clock::now() - entry->cached->fetched_at) < CRED_CACHE_TTL &&
        !entry->cached->creds.IsExpiredOrEmpty()) {
        LOG(INFO) << "Reusing cached SAML credentials for role " << idp_role_arn_;
        return entry->cached->creds;
    }

    // Cache miss
    const std::string assertion = GetSamlAssertion();
    Aws::Auth::AWSCredentials creds = GetAwsCredentials(assertion);
    if (!creds.IsEmpty()) {
        entry->cached = { .creds = creds, .fetched_at = std::chrono::system_clock::now() };
    }
    return creds;
}

void SamlUtil::InvalidateCachedCredentials()
{
    std::shared_ptr<CacheEntry> entry;
    {
        const std::lock_guard<std::mutex> lock(cred_cache_mutex_);
        const auto it = cred_cache_.find(BuildCacheKey());
        if (it == cred_cache_.end()) {
            return;
        }
        entry = it->second;
    }
    const std::lock_guard<std::mutex> lock(entry->mutex);
    entry->cached.reset();
}

void SamlUtil::ClearCredentialsCache()
{
    const std::lock_guard<std::mutex> lock(cred_cache_mutex_);
    cred_cache_.clear();
}

void SamlUtil::ParseIdpConfig(const std::map<std::string, std::string> &connection_attributes)
{
    idp_endpoint_ = MapUtils::GetStringValue(connection_attributes, KEY_IDP_ENDPOINT, "");
    idp_port_ = MapUtils::GetStringValue(connection_attributes, KEY_IDP_PORT, "443");
    idp_username_ = MapUtils::GetStringValue(connection_attributes, KEY_IDP_USERNAME, "");
    idp_password_ = MapUtils::GetStringValue(connection_attributes, KEY_IDP_PASSWORD, "");
    idp_role_arn_ = MapUtils::GetStringValue(connection_attributes, KEY_IDP_ROLE_ARN, "");
    idp_saml_arn_ = MapUtils::GetStringValue(connection_attributes, KEY_IDP_SAML_ARN, "");

    // Browser mode only requires the login URL, role ARN, and provider ARN.
    browser_mode_ = !MapUtils::GetStringValue(connection_attributes, KEY_LOGIN_URL, "").empty();

    std::string err_keys;
    if (idp_role_arn_.empty() || idp_saml_arn_.empty()) {
        err_keys += idp_role_arn_.empty() ? std::string("\n\t") + KEY_IDP_ROLE_ARN : "";
        err_keys += idp_saml_arn_.empty() ? std::string("\n\t") + KEY_IDP_SAML_ARN : "";
    }

    if (!browser_mode_ && (idp_endpoint_.empty() || idp_username_.empty() || idp_password_.empty())) {
        err_keys += idp_endpoint_.empty() ? std::string("\n\t") + KEY_IDP_ENDPOINT : "";
        err_keys += idp_username_.empty() ? std::string("\n\t") + KEY_IDP_USERNAME : "";
        err_keys += idp_password_.empty() ? std::string("\n\t") + KEY_IDP_PASSWORD : "";
    }

    if (!err_keys.empty()) {
        std::string err_msg = "Missing required parameter for federated authentication:";
        err_msg += err_keys;
        throw std::runtime_error(err_msg);
    }
}

std::string SamlUtil::HashCacheKeySecret(const std::string& value) {
    if (value.empty()) {
        return "";
    }
    const Aws::Utils::ByteBuffer to_sign(
        reinterpret_cast<const unsigned char*>(value.data()), value.size());
    const Aws::Utils::ByteBuffer mac =
        Aws::Utils::HashingUtils::CalculateSHA256HMAC(to_sign, CacheKeyHmacSecret());
    return Aws::Utils::HashingUtils::Base64Encode(mac);
}

std::string SamlUtil::BuildCacheKey() {
    std::string key = EscapeCacheKeyComponent(GetCacheKeyScope());
    for (const std::string& component : GetCredentialsIdentity()) {
        key.append(":").append(EscapeCacheKeyComponent(component));
    }
    return key;
}
