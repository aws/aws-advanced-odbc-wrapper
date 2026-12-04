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

#ifndef AUTH_MOCK_OBJECTS_H_
#define AUTH_MOCK_OBJECTS_H_

#include <aws/core/auth/AWSCredentials.h>
#include <aws/core/Aws.h>
#include <aws/core/http/HttpClient.h>
#include <aws/rds/RDSClient.h>
#include <aws/secretsmanager/SecretsManagerClient.h>
#include <aws/sso/SSOClient.h>
#include <aws/sso-oidc/SSOOIDCClient.h>
#include <aws/sts/STSClient.h>

#include "gmock/gmock.h"

#include "../../driver/plugin/base_plugin.h"
#include "../../driver/plugin/federated/saml_util.h"
#include "../../driver/plugin/federated/sso_browser_login_util.h"
#include "../../driver/util/auth_provider.h"
#include "../../driver/util/aws_sdk_helper.h"

#include <sqlext.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

class MockSamlUtil : public SamlUtil {
public:
    MockSamlUtil() : SamlUtil() { AwsSdkHelper::Init(); };

    MOCK_METHOD(Aws::Auth::AWSCredentials, GetAwsCredentials, (const std::string &assertion), ());
    MOCK_METHOD(std::string, GetSamlAssertion, (), ());
    std::string GetCacheKeyScope() override { return "mock"; }
    std::vector<std::string> GetCredentialsIdentity() override { return {}; }
};

class MockAuthProvider : public AuthProvider {
public:
    MockAuthProvider() : AuthProvider() { AwsSdkHelper::Init(); };

    MOCK_METHOD((std::pair<std::string, bool>), GetToken, (const std::string &server, const std::string &region,
        const std::string &port, const std::string &username, bool use_cache,
        std::chrono::milliseconds time_to_expire_ms), ());

    MOCK_METHOD(void, UpdateAwsCredential, (const Aws::Auth::AWSCredentials &credentials, const std::string &region), ());
    MOCK_METHOD(bool, ReloadCredentials, (const std::string &region), (override));

    bool mock_has_resolved_credentials = true;
    bool HasResolvedCredentials() const override { return mock_has_resolved_credentials; }
};

class MockRdsClient : public Aws::RDS::RDSClient {
public:
    MockRdsClient() : Aws::RDS::RDSClient() {};

    MOCK_METHOD(Aws::String, GenerateConnectAuthToken,
        (const char* dbHostName, const char* dbRegion, unsigned port, const char* dbUserName), (const, override));
};

class MockSecretsManagerClient : public Aws::SecretsManager::SecretsManagerClient {
public:
    MockSecretsManagerClient() : Aws::SecretsManager::SecretsManagerClient() {};

    MOCK_METHOD(Aws::SecretsManager::Model::GetSecretValueOutcome, GetSecretValue,
        (const Aws::SecretsManager::Model::GetSecretValueRequest&), (const));
};

class MockBasePlugin : public BasePlugin {
public:
    MockBasePlugin() : BasePlugin() {}
    ~MockBasePlugin() override {}

    MOCK_METHOD(SQLRETURN, Connect,
        (SQLHDBC ConnectionHandle, SQLHWND WindowHandle, SQLTCHAR *OutConnectionString, SQLSMALLINT BufferLength,
        SQLSMALLINT *StringLengthPtr, SQLUSMALLINT DriverCompletion), ());

    MOCK_METHOD(SQLRETURN, Execute,
        (SQLHSTMT StatementHandle, SQLTCHAR* StatementText, SQLINTEGER TextLength), ());
};

class MockHttpResp : public Aws::Http::HttpResponse {
public:
    MockHttpResp() : Aws::Http::HttpResponse(nullptr) {}
    ~MockHttpResp() override {}

    MOCK_METHOD(Aws::Http::HttpResponseCode, GetResponseCode, (), (const));
    MOCK_METHOD(std::shared_ptr<Aws::Http::HttpResponse>, MakeRequest, (
        const std::shared_ptr<Aws::Http::HttpRequest>&), (const));
    MOCK_METHOD(Aws::IOStream&, GetResponseBody, (), (const));
    MOCK_METHOD(bool, HasClientError, (), (const));
    MOCK_METHOD(Aws::String&, GetClientErrorMessage, (), (const));

    // Not used in test, required to instantiate abstract class
    MOCK_METHOD(Aws::Http::HttpRequest&, GetOriginatingRequest, (), (const));
    MOCK_METHOD(void, SetOriginatingRequest, (const std::shared_ptr<const Aws::Http::HttpRequest>&), ());
    MOCK_METHOD(Aws::Http::HeaderValueCollection, GetHeaders, (), (const));
    MOCK_METHOD(bool, HasHeader, (const char* headerName), (const));
    MOCK_METHOD(Aws::String&, GetHeader, (const Aws::String& headerName), (const));
    MOCK_METHOD(void, SetResponseCode, (Aws::Http::HttpResponseCode httpResponseCode), (const));
    MOCK_METHOD(Aws::String&, GetContentType, (), (const));
    MOCK_METHOD(Aws::Utils::Stream::ResponseStream&&, SwapResponseStreamOwnership, (), ());
    MOCK_METHOD(void, AddHeader, (const Aws::String&, const Aws::String&), ());
    MOCK_METHOD(void, AddHeader, (const Aws::String&, const Aws::String&&), ());
    MOCK_METHOD(void, SetContentType, (const Aws::String&), ());
};

class MockHttpClient : public Aws::Http::HttpClient {
public:
    MOCK_METHOD(std::shared_ptr<Aws::Http::HttpResponse>, MakeRequest, (
        const std::shared_ptr<Aws::Http::HttpRequest>&), (const));

    // Not used in test, required to instantiate abstract class
    MOCK_METHOD(std::shared_ptr<Aws::Http::HttpResponse>, MakeRequest, (
        const std::shared_ptr<Aws::Http::HttpRequest>&,
        Aws::Utils::RateLimits::RateLimiterInterface*,
        Aws::Utils::RateLimits::RateLimiterInterface*), (const));
    MOCK_METHOD(bool, SupportsChunkedTransferEncoding, (), (const));
};

class MockStsClient : public Aws::STS::STSClient {
public:
    MOCK_METHOD(Aws::STS::Model::AssumeRoleWithSAMLOutcome, AssumeRoleWithSAML, (const Aws::STS::Model::AssumeRoleWithSAMLRequest&), (const));
    MOCK_METHOD(bool, SupportsChunkedTransferEncoding, (), (const));
};

class MockSsoOidcClient : public Aws::SSOOIDC::SSOOIDCClient {
public:
    MockSsoOidcClient() : Aws::SSOOIDC::SSOOIDCClient(Aws::Auth::AWSCredentials("ak", "sk")) {};

    MOCK_METHOD(Aws::SSOOIDC::Model::RegisterClientOutcome, RegisterClient,
        (const Aws::SSOOIDC::Model::RegisterClientRequest&), (const));
    MOCK_METHOD(Aws::SSOOIDC::Model::CreateTokenOutcome, CreateToken,
        (const Aws::SSOOIDC::Model::CreateTokenRequest&), (const));
};

class MockSsoClient : public Aws::SSO::SSOClient {
public:
    MockSsoClient() : Aws::SSO::SSOClient(Aws::Auth::AWSCredentials("ak", "sk")) {};

    MOCK_METHOD(Aws::SSO::Model::GetRoleCredentialsOutcome, GetRoleCredentials,
        (const Aws::SSO::Model::GetRoleCredentialsRequest&), (const));
};

class MockSsoLoginUtil : public SsoBrowserLoginUtil {
public:
    MockSsoLoginUtil() : SsoBrowserLoginUtil() { AwsSdkHelper::Init(); };

    MOCK_METHOD(Aws::Auth::AWSCredentials, GetAwsCredentials, (bool allow_interactive, std::string& out_error), (override));
};

// An AWS config or credentials file with the given text in the temp directory, under a name no other one has. Removed
// when the scope ends, also when the test fails.
class TempConfigFile {
public:
    explicit TempConfigFile(const std::string& text)
        : path_(std::filesystem::temp_directory_path()
                / ("aws_test_config_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
                   + "_" + std::to_string(next_id_++))) {
        Write(text);
    }
    ~TempConfigFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    TempConfigFile(const TempConfigFile&) = delete;
    TempConfigFile& operator=(const TempConfigFile&) = delete;

    // Replaces the file's text.
    void Write(const std::string& text) const {
        std::ofstream(path_, std::ios::trunc) << text;
    }

    [[nodiscard]] std::string Path() const {
        return path_.string();
    }

private:
    static inline std::atomic<unsigned> next_id_{0};
    std::filesystem::path path_;
};

#endif // AUTH_MOCK_OBJECTS_H_
