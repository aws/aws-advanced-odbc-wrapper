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

#include <string>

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

    const std::string TEST_RESOURCE_DIR = AWS_PROFILE_TEST_RESOURCES_DIR;
    const std::string TEST_CONFIG_FILE = TEST_RESOURCE_DIR + "/aws_config";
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
