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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <aws/core/config/ConfigAndCredentialsCacheManager.h>
#include <aws/core/utils/DateTime.h>

#include "auth_mock_objects.h"

#include "../../driver/util/auth_provider.h"
#include "../../driver/util/cache_key_util.h"
#include "../../driver/util/aws_sdk_helper.h"

// AWS_PROFILE_TEST_RESOURCES_DIR is defined by CMake and points at the
// test/unit_test/resources directory, which holds the committed aws_config
#ifndef AWS_PROFILE_TEST_RESOURCES_DIR
    #error "AWS_PROFILE_TEST_RESOURCES_DIR must be defined by the build"
#endif

namespace {
    // Set environment var in a cross-platform way to point the SDK at the test config.
    void SetEnvVar(const char* name, const std::string& value) {
#ifdef _WIN32
        _putenv_s(name, value.c_str());
#else
        setenv(name, value.c_str(), 1);
#endif
    }

    void UnsetEnvVar(const char* name) {
#ifdef _WIN32
        _putenv_s(name, "");  // An empty value removes the variable on Windows.
#else
        unsetenv(name);
#endif
    }

    const std::string TEST_RESOURCE_DIR = AWS_PROFILE_TEST_RESOURCES_DIR;
    const std::string TEST_CONFIG_FILE = TEST_RESOURCE_DIR + "/aws_config";

    constexpr const char* DEFAULT_CHAIN_VARS[] = {
        "AWS_ACCESS_KEY_ID", "AWS_SECRET_ACCESS_KEY", "AWS_SESSION_TOKEN", "AWS_PROFILE", "AWS_DEFAULT_PROFILE",
        "AWS_WEB_IDENTITY_TOKEN_FILE", "AWS_ROLE_ARN", "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI",
        "AWS_CONTAINER_CREDENTIALS_FULL_URI", "AWS_SHARED_CREDENTIALS_FILE", "AWS_CONFIG_FILE",
        "AWS_EC2_METADATA_DISABLED"};

    // Leaves the default chain nothing to find while in scope: no credential variables, no credentials or config
    // file, and no IMDS. Restores every variable when the scope ends, unsetting the ones that weren't set.
    class NoDefaultChainCredentials {
    public:
        NoDefaultChainCredentials() {
            for (const char* name : DEFAULT_CHAIN_VARS) {
                const char* value = std::getenv(name);
                saved_.emplace_back(name, value ? std::optional<std::string>(value) : std::nullopt);
                UnsetEnvVar(name);
            }
            SetEnvVar("AWS_SHARED_CREDENTIALS_FILE", TEST_RESOURCE_DIR + "/does_not_exist");
            SetEnvVar("AWS_CONFIG_FILE", TEST_RESOURCE_DIR + "/does_not_exist");
            SetEnvVar("AWS_EC2_METADATA_DISABLED", "true");
            ReloadCachedFiles();
        }
        ~NoDefaultChainCredentials() {
            for (const auto& [name, value] : saved_) {
                if (value) {
                    SetEnvVar(name.c_str(), *value);
                } else {
                    UnsetEnvVar(name.c_str());
                }
            }
            ReloadCachedFiles();
        }
        NoDefaultChainCredentials(const NoDefaultChainCredentials&) = delete;
        NoDefaultChainCredentials& operator=(const NoDefaultChainCredentials&) = delete;

    private:
        // The SSO and web identity providers read the files cached when the SDK started, so a developer's own
        // ~/.aws/config could still supply credentials. Reload the cache from the files the variables now name.
        static void ReloadCachedFiles() {
            Aws::Config::ReloadCachedConfigFile();
            Aws::Config::ReloadCachedCredentialsFile();
        }

        std::vector<std::pair<std::string, std::optional<std::string>>> saved_;
    };

    // Lets a test set the reload interval, for example to 0 to read the chain on every call.
    class TestAuthProvider : public AuthProvider {
    public:
        using AuthProvider::AuthProvider;
        using AuthProvider::SetMinReloadInterval;
        using AuthProvider::SetMaxReloadInterval;
    };

    // A profile whose credential_process prints credentials that the test sets, with an expiration or without one
    // (credentials that don't expire).
    // Points AWS_CONFIG_FILE at it, so use it inside NoDefaultChainCredentials, which restores the variable.
    class ProcessCredentialsProfile {
    public:
        explicit ProcessCredentialsProfile(const std::string& name) {
            const std::string suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
            config_file_ = std::filesystem::temp_directory_path() / ("auth_provider_test_config_" + suffix);
            output_file_ = std::filesystem::temp_directory_path() / ("auth_provider_test_process_" + suffix);
            std::ofstream(config_file_) << "[profile " << name << "]\ncredential_process = cat "
                                        << output_file_.string() << "\n";
            SetEnvVar("AWS_CONFIG_FILE", config_file_.string());
        }
        ~ProcessCredentialsProfile() {
            std::filesystem::remove(config_file_);
            std::filesystem::remove(output_file_);
        }
        ProcessCredentialsProfile(const ProcessCredentialsProfile&) = delete;
        ProcessCredentialsProfile& operator=(const ProcessCredentialsProfile&) = delete;

        void SetCredentials(const std::string& access_key_id,
                            const std::optional<std::chrono::milliseconds> expires_in = std::nullopt) const {
            std::ofstream out(output_file_);
            out << R"({"Version": 1, "AccessKeyId": ")" << access_key_id
                << R"(", "SecretAccessKey": "test-secret-key", "SessionToken": "test-session-token")";
            if (expires_in) {
                const Aws::Utils::DateTime expiration(Aws::Utils::DateTime::Now().Millis() + expires_in->count());
                out << R"(, "Expiration": ")" << expiration.ToGmtString(Aws::Utils::DateFormat::ISO_8601) << '"';
            }
            out << "}";
        }

    private:
        std::filesystem::path config_file_;
        std::filesystem::path output_file_;
    };
}

class AuthProviderTest : public testing::Test {
protected:
    std::shared_ptr<MockRdsClient> mock_rds_client_;
    // Runs once per suite
    static void SetUpTestSuite() {
        AwsSdkHelper::Init();
    }
    static void TearDownTestSuite() {
        AwsSdkHelper::Shutdown();
    }

    void SetUp() override {
        mock_rds_client_ = std::make_shared<MockRdsClient>();
        AuthProvider::ClearCache();
        SetEnvVar("AWS_CONFIG_FILE", TEST_CONFIG_FILE);
    }
    void TearDown() override {
        if (mock_rds_client_) mock_rds_client_.reset();
    }
};

TEST_F(AuthProviderTest, AuthTypeFromString_Test) {
    EXPECT_EQ(AuthType::ADFS, AuthProvider::AuthTypeFromString("adfs"));
    EXPECT_EQ(AuthType::ADFS, AuthProvider::AuthTypeFromString("ADFS"));
    EXPECT_EQ(AuthType::IAM, AuthProvider::AuthTypeFromString("iam"));
    EXPECT_EQ(AuthType::IAM, AuthProvider::AuthTypeFromString("IAM"));
    EXPECT_EQ(AuthType::OKTA, AuthProvider::AuthTypeFromString("okta"));
    EXPECT_EQ(AuthType::OKTA, AuthProvider::AuthTypeFromString("OKTA"));
    EXPECT_EQ(AuthType::DATABASE, AuthProvider::AuthTypeFromString("database"));
    EXPECT_EQ(AuthType::DATABASE, AuthProvider::AuthTypeFromString("DATABASE"));
    EXPECT_EQ(AuthType::DSQL, AuthProvider::AuthTypeFromString("dsql"));
    EXPECT_EQ(AuthType::DSQL, AuthProvider::AuthTypeFromString("DSQL"));
    EXPECT_EQ(AuthType::INVALID, AuthProvider::AuthTypeFromString("garbage"));
    EXPECT_EQ(AuthType::INVALID, AuthProvider::AuthTypeFromString("unknown"));
}

TEST_F(AuthProviderTest, GetRegionForProfile_EmptyProfile_ReturnsEmpty) {
    EXPECT_EQ("", AuthProvider::GetRegionForProfile(""));
}

TEST_F(AuthProviderTest, GetRegionForProfile_Resolved) {
    EXPECT_EQ("us-west-2", AuthProvider::GetRegionForProfile("dev"));
}

TEST_F(AuthProviderTest, GetRegionForProfile_NoRegion_ReturnsEmpty) {
    EXPECT_EQ("", AuthProvider::GetRegionForProfile("no_region"));
}

TEST_F(AuthProviderTest, GetRegionForProfile_NonexistentProfile_ReturnsEmpty) {
    EXPECT_EQ("", AuthProvider::GetRegionForProfile("does_not_exist"));
}

TEST_F(AuthProviderTest, BuildCacheKey_Test) {
    std::string server = "host.com", region = "us-west-1", port = "1234", username = "my-user",
        identity = "identity", expected = "host.com:us-west-1:1234:my-user:identity";
    std::string built_cache_key = AuthProvider::BuildCacheKey(server, region, port, username, identity);
    EXPECT_EQ(expected, built_cache_key);
}

// The reported bypass: same server, region, port and database user, different signing identity.
TEST_F(AuthProviderTest, BuildCacheKey_TwoIdentitiesDoNotShareAKey) {
    EXPECT_NE(AuthProvider::BuildCacheKey("host.com", "us-west-1", "1234", "my-user", "allow"),
              AuthProvider::BuildCacheKey("host.com", "us-west-1", "1234", "my-user", "deny"));
}

TEST_F(AuthProviderTest, CredentialsIdentity_SeparatesCredentials) {
    const Aws::Auth::AWSCredentials allow("AKIAALLOW", "allow-secret");
    const Aws::Auth::AWSCredentials deny("AKIADENY", "deny-secret");
    // The access key id is not secret, so the secret has to be part of the identity.
    const Aws::Auth::AWSCredentials wrong_secret("AKIAALLOW", "wrong-secret");
    const Aws::Auth::AWSCredentials with_token("AKIAALLOW", "allow-secret", "session-token");

    const std::string allow_identity = CacheKeyUtil::CredentialsIdentity(allow);
    EXPECT_EQ(allow_identity, CacheKeyUtil::CredentialsIdentity(allow));
    EXPECT_NE(allow_identity, CacheKeyUtil::CredentialsIdentity(deny));
    EXPECT_NE(allow_identity, CacheKeyUtil::CredentialsIdentity(wrong_secret));
    EXPECT_NE(allow_identity, CacheKeyUtil::CredentialsIdentity(with_token));
}

TEST_F(AuthProviderTest, CredentialsIdentity_HoldsNoCredentialMaterial) {
    const std::string identity =
        CacheKeyUtil::CredentialsIdentity(Aws::Auth::AWSCredentials("AKIAALLOW", "allow-secret", "session-token"));
    EXPECT_EQ(std::string::npos, identity.find("AKIAALLOW"));
    EXPECT_EQ(std::string::npos, identity.find("allow-secret"));
    EXPECT_EQ(std::string::npos, identity.find("session-token"));
}

// Without escaping, a user named "a:b" and a user "a" with identity "b" would collide.
TEST_F(AuthProviderTest, BuildCacheKey_EscapesComponents) {
    EXPECT_NE(AuthProvider::BuildCacheKey("host.com", "us-west-1", "1234", "a:b", "id"),
              AuthProvider::BuildCacheKey("host.com", "us-west-1", "1234", "a", "b:id"));
}

// A token signed by one identity is not served to another, which is the defect itself.
// A token signed by one identity is not served to another. UpdateAwsCredential builds the RDS
// client from the credentials it is given, so the token the SDK presigns carries the access key
// that signed it: a cached token reaching the second identity would carry the first one's key.
TEST_F(AuthProviderTest, GetToken_IsNotSharedAcrossIdentities) {
    AuthProvider::ClearCache();
    AuthProvider auth_provider(mock_rds_client_);

    auth_provider.UpdateAwsCredential(Aws::Auth::AWSCredentials("AKIAFIRST", "first-secret"), "us-west-1");
    const std::pair<std::string, bool> first =
        auth_provider.GetToken("host.com", "us-west-1", "5432", "iamdemo", true);
    EXPECT_FALSE(first.second);
    EXPECT_NE(std::string::npos, first.first.find("AKIAFIRST"));

    auth_provider.UpdateAwsCredential(Aws::Auth::AWSCredentials("AKIASECOND", "second-secret"), "us-west-1");
    const std::pair<std::string, bool> second =
        auth_provider.GetToken("host.com", "us-west-1", "5432", "iamdemo", true);
    EXPECT_FALSE(second.second);
    EXPECT_NE(std::string::npos, second.first.find("AKIASECOND"));
    EXPECT_EQ(std::string::npos, second.first.find("AKIAFIRST"));
}


TEST_F(AuthProviderTest, GetToken_CacheMiss) {
    std::string server = "host.com", region = "us-west-1", port = "1234", username = "my-user";

    EXPECT_CALL(*mock_rds_client_, GenerateConnectAuthToken(testing::_, testing::_, testing::_, testing::_))
        .WillOnce(testing::Return("token"));

    AuthProvider auth_provider(mock_rds_client_);
    std::pair<std::string, bool> token_info = auth_provider.GetToken(server, region, port, username);
    EXPECT_EQ("token", token_info.first);
    EXPECT_FALSE(token_info.second);
}

TEST_F(AuthProviderTest, GetToken_CacheHit) {
    std::string server = "host.com", region = "us-west-1", port = "1234", username = "my-user";

    EXPECT_CALL(*mock_rds_client_, GenerateConnectAuthToken(testing::_, testing::_, testing::_, testing::_))
        .WillOnce(testing::Return("token"));

    AuthProvider auth_provider(mock_rds_client_);
    std::pair<std::string, bool> token_info = auth_provider.GetToken(server, region, port, username);
    EXPECT_FALSE(token_info.second);
    std::pair<std::string, bool> token_info_cached = auth_provider.GetToken(server, region, port, username);
    EXPECT_TRUE(token_info_cached.second);
    EXPECT_EQ(token_info_cached.first, token_info.first);
}

TEST_F(AuthProviderTest, GetToken_Expired) {
    std::string server = "host.com", region = "us-west-1", port = "1234", username = "my-user";

    EXPECT_CALL(*mock_rds_client_, GenerateConnectAuthToken(testing::_, testing::_, testing::_, testing::_))
        .WillOnce(testing::Return("token-1"))
        .WillOnce(testing::Return("token-2"));

    AuthProvider auth_provider(mock_rds_client_);
    std::pair<std::string, bool> token_info_first = auth_provider.GetToken(server, region, port, username, true, std::chrono::milliseconds(-99999));
    EXPECT_FALSE(token_info_first.second);
    std::pair<std::string, bool> token_info_second = auth_provider.GetToken(server, region, port, username);
    EXPECT_FALSE(token_info_second.second);

    EXPECT_NE(token_info_first.first, token_info_second.first);
}

// An empty token from the SDK must not be cached: the next connect asks the SDK again instead of failing for the
// token's whole lifetime.
TEST_F(AuthProviderTest, GetToken_EmptySdkToken_IsNotCached) {
    std::string server = "host.com", region = "us-west-1", port = "1234", username = "my-user";
    EXPECT_CALL(*mock_rds_client_, GenerateConnectAuthToken(testing::_, testing::_, testing::_, testing::_))
        .Times(testing::Exactly(2))
        .WillOnce(testing::Return(""))
        .WillOnce(testing::Return("token"));

    AuthProvider auth_provider(mock_rds_client_);
    EXPECT_EQ(std::make_pair(std::string(""), false), auth_provider.GetToken(server, region, port, username));
    EXPECT_EQ(std::make_pair(std::string("token"), false), auth_provider.GetToken(server, region, port, username));
}

// With nothing in the default chain the SDK signs nothing, and the server would reject the unsigned token as a failed
// login. The provider must say the credentials are missing instead, through either constructor.
TEST_F(AuthProviderTest, Constructor_DefaultChainWithoutCredentials_IsUnresolved) {
    const NoDefaultChainCredentials no_credentials;
    EXPECT_FALSE(AuthProvider("us-west-1", "").HasResolvedCredentials());
    EXPECT_FALSE(AuthProvider("us-west-1").HasResolvedCredentials());
}

// Chain credentials are often temporary. Expired ones count as missing, both at construction and on a later read:
// the server rejects a token signed with them. Credentials that don't expire, such as static keys, stay resolved, and
// a later read picks up renewed ones.
TEST_F(AuthProviderTest, HasResolvedCredentials_ExpiredChainCredentials_IsFalseUntilRenewed) {
#ifdef _WIN32
    GTEST_SKIP() << "The credential_process command here needs a POSIX shell";
#endif
    const NoDefaultChainCredentials no_credentials;
    const ProcessCredentialsProfile profile("process-test");
    profile.SetCredentials("AKIDSTATIC");
    EXPECT_TRUE(AuthProvider("us-west-1", "process-test").HasResolvedCredentials());

    profile.SetCredentials("AKIDEXPIRED", -std::chrono::hours(1));
    TestAuthProvider auth_provider("us-west-1", "process-test");
    auth_provider.SetMinReloadInterval(std::chrono::milliseconds(0));
    EXPECT_FALSE(auth_provider.HasResolvedCredentials());
    EXPECT_FALSE(auth_provider.ReloadCredentials("us-west-1"));

    profile.SetCredentials("AKIDRENEWED", std::chrono::hours(1));
    EXPECT_TRUE(auth_provider.ReloadCredentials("us-west-1"));
    EXPECT_TRUE(auth_provider.HasResolvedCredentials());
}

// A first read that found nothing isn't final: reading the chain again picks up credentials that appeared since.
TEST_F(AuthProviderTest, ReloadCredentials_DefaultChain_ResolvesOnceCredentialsAppear) {
    const NoDefaultChainCredentials no_credentials;
    TestAuthProvider auth_provider("us-west-1", "");
    auth_provider.SetMinReloadInterval(std::chrono::milliseconds(0));
    EXPECT_FALSE(auth_provider.ReloadCredentials("us-west-1"));

    SetEnvVar("AWS_ACCESS_KEY_ID", "AKIDEXAMPLE");
    SetEnvVar("AWS_SECRET_ACCESS_KEY", "test-secret-key");
    EXPECT_TRUE(auth_provider.ReloadCredentials("us-west-1"));
    EXPECT_TRUE(auth_provider.HasResolvedCredentials());
    // The token is signed with the credentials just read, not with the empty ones from the first read.
    const std::string token = auth_provider.GetToken("host.com", "us-west-1", "5432", "my-user", false).first;
    EXPECT_NE(std::string::npos, token.find("X-Amz-Credential=AKIDEXAMPLE"));

    // Once resolved, another thread's reload doesn't read the chain again.
    UnsetEnvVar("AWS_ACCESS_KEY_ID");
    UnsetEnvVar("AWS_SECRET_ACCESS_KEY");
    EXPECT_TRUE(auth_provider.ReloadCredentials("us-west-1"));
}

// Connect reloads on every attempt while the credentials are missing, so reads are spaced out. The constructor's
// read counts: the first connect right after it doesn't read the chain again.
TEST_F(AuthProviderTest, ReloadCredentials_WithinInterval_DoesNotReadTheChain) {
    const NoDefaultChainCredentials no_credentials;
    TestAuthProvider auth_provider("us-west-1", "");
    SetEnvVar("AWS_ACCESS_KEY_ID", "AKIDEXAMPLE");
    SetEnvVar("AWS_SECRET_ACCESS_KEY", "test-secret-key");
    EXPECT_FALSE(auth_provider.ReloadCredentials("us-west-1"));
    EXPECT_FALSE(auth_provider.HasResolvedCredentials());

    auth_provider.SetMinReloadInterval(std::chrono::milliseconds(0));
    EXPECT_TRUE(auth_provider.ReloadCredentials("us-west-1"));
}

// Each read can run credential_process or sign in again, and a monitor connects for as long as the handle lives, so
// each read that finds nothing doubles the wait before the next one, up to a cap.
TEST_F(AuthProviderTest, ReloadCredentials_Backoff_DoublesUpToTheCap) {
    const NoDefaultChainCredentials no_credentials;
    TestAuthProvider auth_provider("us-west-1", "");
    auth_provider.SetMinReloadInterval(std::chrono::milliseconds(300));
    auth_provider.SetMaxReloadInterval(std::chrono::milliseconds(600));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    EXPECT_FALSE(auth_provider.ReloadCredentials("us-west-1"));  // Reads and finds nothing: the next read is 600 ms away.
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    EXPECT_FALSE(auth_provider.ReloadCredentials("us-west-1"));  // Reads again: 1200 ms, capped at 600.

    SetEnvVar("AWS_ACCESS_KEY_ID", "AKIDEXAMPLE");
    SetEnvVar("AWS_SECRET_ACCESS_KEY", "test-secret-key");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_FALSE(auth_provider.ReloadCredentials("us-west-1"));  // Within the doubled interval: no read.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    EXPECT_TRUE(auth_provider.ReloadCredentials("us-west-1"));  // Past the cap.
}

// The federated plugins build the provider from credentials they fetched themselves, so there is no chain to read.
// The chain has credentials here, so a provider that read it by mistake would resolve.
TEST_F(AuthProviderTest, ReloadCredentials_ExplicitCredentials_DoesNotReadTheChain) {
    const NoDefaultChainCredentials no_credentials;
    SetEnvVar("AWS_ACCESS_KEY_ID", "AKIDEXAMPLE");
    SetEnvVar("AWS_SECRET_ACCESS_KEY", "test-secret-key");
    AuthProvider auth_provider("us-west-1", Aws::Auth::AWSCredentials());
    EXPECT_FALSE(auth_provider.ReloadCredentials("us-west-1"));
    EXPECT_FALSE(auth_provider.HasResolvedCredentials());
}

// The monitor threads share one provider. A thread that sees the credentials turn resolved must sign with the new
// client, not the empty one it replaces; signers that check while the update builds the client catch a flag set too
// early.
TEST_F(AuthProviderTest, GetToken_OnceCredentialsResolve_SignsWithTheNewCredentials) {
    const NoDefaultChainCredentials no_credentials;  // Keeps the client configuration away from IMDS.
    for (int round = 0; round < 5; ++round) {
        AuthProvider auth_provider("us-west-1", Aws::Auth::AWSCredentials());
        std::atomic<bool> done = false;
        std::atomic<int> waiting = 0;
        std::atomic<int> tokens = 0;
        std::atomic<int> wrong_tokens = 0;
        std::vector<std::thread> signers;
        for (int i = 0; i < 4; ++i) {
            signers.emplace_back([&] {
                ++waiting;
                while (!done) {
                    if (!auth_provider.HasResolvedCredentials()) {
                        std::this_thread::yield();
                        continue;
                    }
                    const std::string token =
                        auth_provider.GetToken("host.com", "us-west-1", "5432", "my-user", false).first;
                    ++tokens;
                    if (token.find("X-Amz-Credential=AKIDNEW") == std::string::npos) {
                        ++wrong_tokens;
                    }
                }
            });
        }
        while (waiting < 4) {
            std::this_thread::yield();
        }
        auth_provider.UpdateAwsCredential(Aws::Auth::AWSCredentials("AKIDNEW", "test-secret-key"), "us-west-1");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (tokens == 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        done = true;
        for (std::thread& signer : signers) {
            signer.join();
        }
        EXPECT_GT(tokens.load(), 0) << "round " << round;
        EXPECT_EQ(0, wrong_tokens.load()) << "round " << round;
    }
}
