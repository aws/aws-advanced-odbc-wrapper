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

#include <aws/core/auth/AWSCredentials.h>
#include <aws/core/utils/DateTime.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <map>

#include "auth_mock_objects.h"

#include "../../driver/plugin/federated/okta_auth_plugin.h"
#include "../../driver/util/aws_sdk_helper.h"
#include "../../driver/util/connection_string_keys.h"
#include "../../driver/driver.h"

namespace {
    class MockOktaSamlUtil : public OktaSamlUtil {
    public:
        using OktaSamlUtil::OktaSamlUtil;
        using OktaSamlUtil::CredentialsCacheSize;
        MOCK_METHOD(std::string, GetSamlAssertion, (), (override));
        MOCK_METHOD(Aws::Auth::AWSCredentials, GetAwsCredentials, (const std::string&), (override));
    };

    Aws::Auth::AWSCredentials Creds(const std::string& ak) {
        return {ak, "secret", "session",
            Aws::Utils::DateTime::Now() + std::chrono::hours(1)};
    }

    const std::string IDP_ENDPOINT("endpoint.com");
    const std::string IDP_PORT("1234");
    const std::string IDP_ROLE_ARN("arn:aws:iam::012345678910:role/okta_iam_role");
    const std::string IDP_SAML_ARN("arn:aws:iam::012345678910:saml-provider/okta");
    const std::string IDP_USERNAME("my_user");
    const std::string IDP_PASSWORD("my_pass");
    const std::string IDP_APP_ID("abc123def456");
    const std::string ACCESS_KEY("test_access_key");
    const std::string SECRET_KEY("test_secret_key");
    const std::string SESSION_KEY("test_session_key");
    std::string resp_token_stream("{\"sessionToken\": \"longuniquesessiontoken\"}");
    std::string resp_saml_stream("<input name=\"SAMLResponse\" type=\"hidden\" value=\"long-saml-value-password\"/>");
    const char *saml_resp_str("long-saml-value-password");
}

class OktaSamlUtilTest : public testing::Test {
protected:
    std::shared_ptr<MockHttpClient> mock_http_client_;
    std::shared_ptr<MockStsClient> mock_sts_client_;
    std::map<std::string, std::string> conn_attr_;

    // Runs once per suite
    static void SetUpTestSuite() {
        AwsSdkHelper::Init();
    }
    static void TearDownTestSuite() {
        AwsSdkHelper::Shutdown();
    }

    // Runs per test
    void SetUp() override {
        conn_attr_.insert_or_assign(KEY_IDP_ENDPOINT, IDP_ENDPOINT);
        conn_attr_.insert_or_assign(KEY_IDP_PORT, IDP_PORT);
        conn_attr_.insert_or_assign(KEY_IDP_USERNAME, IDP_USERNAME);
        conn_attr_.insert_or_assign(KEY_IDP_PASSWORD, IDP_PASSWORD);
        conn_attr_.insert_or_assign(KEY_IDP_ROLE_ARN, IDP_ROLE_ARN);
        conn_attr_.insert_or_assign(KEY_IDP_SAML_ARN, IDP_SAML_ARN);
        conn_attr_.insert_or_assign(KEY_APP_ID, IDP_APP_ID);

        mock_http_client_ = std::make_shared<MockHttpClient>();
        mock_sts_client_ = std::make_shared<MockStsClient>();
    }
    void TearDown() override {
        if (mock_sts_client_) mock_sts_client_.reset();
        if (mock_http_client_) mock_http_client_.reset();
        SamlUtil::ClearCredentialsCache();
    }
};

TEST_F(OktaSamlUtilTest, GetSamlAssertion_Success) {
    std::shared_ptr<MockHttpResp> session_token_resp = std::make_shared<MockHttpResp>();
    EXPECT_CALL(*session_token_resp, GetResponseCode())
        .WillOnce(testing::Return(Aws::Http::HttpResponseCode::OK));
    std::shared_ptr<Aws::IOStream> resp_body =
        std::make_shared<std::stringstream>(resp_token_stream);
    EXPECT_CALL(*session_token_resp, GetResponseBody())
        .WillOnce(testing::ReturnRef(*resp_body));

    std::shared_ptr<MockHttpResp> saml_resp = std::make_shared<MockHttpResp>();
    EXPECT_CALL(*saml_resp, GetResponseCode())
        .WillOnce(testing::Return(Aws::Http::HttpResponseCode::OK));
    std::shared_ptr<Aws::IOStream> saml_body =
        std::make_shared<std::stringstream>(resp_saml_stream);
    EXPECT_CALL(*saml_resp, GetResponseBody())
        .WillOnce(testing::ReturnRef(*saml_body));

    EXPECT_CALL(*mock_http_client_, MakeRequest(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(session_token_resp))
        .WillOnce(testing::Return(saml_resp));

    OktaSamlUtil okta_saml_util(conn_attr_, mock_http_client_, mock_sts_client_);
    std::string okta_saml = okta_saml_util.GetSamlAssertion();
    EXPECT_STREQ(saml_resp_str, okta_saml.c_str());
}

TEST_F(OktaSamlUtilTest, GetSamlAssertion_BadSessionToken) {
    std::shared_ptr<MockHttpResp> bad_resp = std::make_shared<MockHttpResp>();
    EXPECT_CALL(*bad_resp, GetResponseCode())
        .WillRepeatedly(testing::Return(Aws::Http::HttpResponseCode::NOT_FOUND));
    EXPECT_CALL(*bad_resp, HasClientError())
        .WillRepeatedly(testing::Return(true));
    Aws::String client_err_msg("Bad Request");
    EXPECT_CALL(*bad_resp, GetClientErrorMessage())
        .WillRepeatedly(testing::ReturnRef(client_err_msg));

    EXPECT_CALL(*mock_http_client_, MakeRequest(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(bad_resp));

    OktaSamlUtil okta_saml_util(conn_attr_, mock_http_client_, mock_sts_client_);
    std::string okta_saml = okta_saml_util.GetSamlAssertion();
    EXPECT_STREQ("", okta_saml.c_str());
}

TEST_F(OktaSamlUtilTest, GetSamlAssertion_BadSamlRequest) {
    std::shared_ptr<MockHttpResp> session_token_resp = std::make_shared<MockHttpResp>();
    EXPECT_CALL(*session_token_resp, GetResponseCode())
        .WillOnce(testing::Return(Aws::Http::HttpResponseCode::OK));
    std::shared_ptr<Aws::IOStream> resp_body =
        std::make_shared<std::stringstream>(resp_token_stream);
    EXPECT_CALL(*session_token_resp, GetResponseBody())
        .WillOnce(testing::ReturnRef(*resp_body));

    std::shared_ptr<MockHttpResp> bad_resp = std::make_shared<MockHttpResp>();
    EXPECT_CALL(*bad_resp, GetResponseCode())
        .WillRepeatedly(testing::Return(Aws::Http::HttpResponseCode::NOT_FOUND));
    EXPECT_CALL(*bad_resp, HasClientError())
        .WillRepeatedly(testing::Return(true));
    Aws::String client_err_msg("Bad Request");
    EXPECT_CALL(*bad_resp, GetClientErrorMessage())
        .WillRepeatedly(testing::ReturnRef(client_err_msg));

    EXPECT_CALL(*mock_http_client_, MakeRequest(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(session_token_resp))
        .WillOnce(testing::Return(bad_resp));

    OktaSamlUtil okta_saml_util(conn_attr_, mock_http_client_, mock_sts_client_);
    std::string okta_saml = okta_saml_util.GetSamlAssertion();
    EXPECT_STREQ("", okta_saml.c_str());
}

TEST_F(OktaSamlUtilTest, GetSamlAssertion_BadSamlResponse) {
    std::shared_ptr<MockHttpResp> session_token_resp = std::make_shared<MockHttpResp>();
    EXPECT_CALL(*session_token_resp, GetResponseCode())
        .WillOnce(testing::Return(Aws::Http::HttpResponseCode::OK));
    std::shared_ptr<Aws::IOStream> resp_body =
        std::make_shared<std::stringstream>(resp_token_stream);
    EXPECT_CALL(*session_token_resp, GetResponseBody())
        .WillOnce(testing::ReturnRef(*resp_body));

    std::shared_ptr<MockHttpResp> bad_saml_resp = std::make_shared<MockHttpResp>();
    EXPECT_CALL(*bad_saml_resp, GetResponseCode())
        .WillOnce(testing::Return(Aws::Http::HttpResponseCode::OK));
    std::shared_ptr<Aws::IOStream> saml_body =
        std::make_shared<std::stringstream>("bad-saml-body");
    EXPECT_CALL(*bad_saml_resp, GetResponseBody())
        .WillOnce(testing::ReturnRef(*saml_body));

    EXPECT_CALL(*mock_http_client_, MakeRequest(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(session_token_resp))
        .WillOnce(testing::Return(bad_saml_resp));

    OktaSamlUtil okta_saml_util(conn_attr_, mock_http_client_, mock_sts_client_);
    std::string okta_saml = okta_saml_util.GetSamlAssertion();
    EXPECT_STREQ("", okta_saml.c_str());
}

// Same user reuses cached credentials.
TEST_F(OktaSamlUtilTest, GetCredentials_SameIdentity_ReusesCache) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    MockOktaSamlUtil b(conn_attr_, mock_http_client_, mock_sts_client_);
    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Return("saml"));
    EXPECT_CALL(a, GetAwsCredentials("saml")).WillOnce(testing::Return(Creds("ak_a")));
    EXPECT_CALL(b, GetSamlAssertion()).Times(0);

    EXPECT_EQ("ak_a", a.GetCredentials().GetAWSAccessKeyId());
    EXPECT_EQ("ak_a", b.GetCredentials().GetAWSAccessKeyId());
}

// Credentials for the same role are not reused for a different user
TEST_F(OktaSamlUtilTest, GetCredentials_DifferentUser_SameRole_DoesNotReuse) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    auto other_credentials = conn_attr_;
    other_credentials[KEY_IDP_USERNAME] = "other_user";
    MockOktaSamlUtil b(other_credentials, mock_http_client_, mock_sts_client_);

    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Return("saml_a"));
    EXPECT_CALL(a, GetAwsCredentials("saml_a")).WillOnce(testing::Return(Creds("ak_a")));
    EXPECT_CALL(b, GetSamlAssertion()).WillOnce(testing::Return("saml_b"));
    EXPECT_CALL(b, GetAwsCredentials("saml_b")).WillOnce(testing::Return(Creds("ak_b")));

    EXPECT_EQ("ak_a", a.GetCredentials().GetAWSAccessKeyId());
    EXPECT_EQ("ak_b", b.GetCredentials().GetAWSAccessKeyId());
}

TEST_F(OktaSamlUtilTest, GetCredentials_DifferentPassword_SameRole_DoesNotReuse) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    auto other_credentials = conn_attr_;
    other_credentials[KEY_IDP_PASSWORD] = "different_password";
    MockOktaSamlUtil b(other_credentials, mock_http_client_, mock_sts_client_);

    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Return("saml_a"));
    EXPECT_CALL(a, GetAwsCredentials("saml_a")).WillOnce(testing::Return(Creds("ak_a")));
    EXPECT_CALL(b, GetSamlAssertion()).WillOnce(testing::Return("saml_b"));
    EXPECT_CALL(b, GetAwsCredentials("saml_b")).WillOnce(testing::Return(Creds("ak_b")));

    EXPECT_EQ("ak_a", a.GetCredentials().GetAWSAccessKeyId());
    EXPECT_EQ("ak_b", b.GetCredentials().GetAWSAccessKeyId());
}

// Second user's sign in does not get blocked by first user signing in slowly
TEST_F(OktaSamlUtilTest, GetCredentials_SlowSignIn_DoesNotBlockOtherIdentity) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    auto other_credentials = conn_attr_;
    other_credentials[KEY_IDP_USERNAME] = "other_user";
    MockOktaSamlUtil b(other_credentials, mock_http_client_, mock_sts_client_);

    std::promise<void> a_entered;
    std::promise<void> release_a;
    auto release_a_future = release_a.get_future().share();

    // a signs in and gets stuck in GetSamlAssertion.
    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Invoke([&]() {
        a_entered.set_value();
        release_a_future.wait();
        return std::string("saml_a");
    }));
    EXPECT_CALL(a, GetAwsCredentials("saml_a")).WillOnce(testing::Return(Creds("ak_a")));
    EXPECT_CALL(b, GetSamlAssertion()).WillOnce(testing::Return("saml_b"));
    EXPECT_CALL(b, GetAwsCredentials("saml_b")).WillOnce(testing::Return(Creds("ak_b")));

    auto future_a = std::async(std::launch::async, [&]() { return a.GetCredentials().GetAWSAccessKeyId(); });
    // a is now inside its sign-in.
    a_entered.get_future().wait();

    auto future_b = std::async(std::launch::async, [&]() { return b.GetCredentials().GetAWSAccessKeyId(); });
    // b finishes while a is still blocked. Waits for maximum of 5 seconds.
    auto b_status = future_b.wait_for(std::chrono::seconds(5));

    // Always release a to prevent deadlocked test.
    release_a.set_value();
    EXPECT_EQ(std::future_status::ready, b_status) << "b was blocked by a's in-progress sign-in";
    EXPECT_EQ("ak_b", future_b.get());
    EXPECT_EQ("ak_a", future_a.get());
}

// Two connections with the same identity that both miss the cache sign in only once.
TEST_F(OktaSamlUtilTest, GetCredentials_SlowSignIn_SameIdentityWaitsAndReuses) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    MockOktaSamlUtil b(conn_attr_, mock_http_client_, mock_sts_client_);

    std::promise<void> a_entered;
    std::promise<void> release_a;
    auto release_a_future = release_a.get_future().share();

    // a signs in and gets stuck in GetSamlAssertion.
    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Invoke([&]() {
        a_entered.set_value();
        release_a_future.wait();
        return std::string("saml_a");
    }));

    EXPECT_CALL(a, GetAwsCredentials("saml_a")).WillOnce(testing::Return(Creds("ak_a")));
    // b should not have to sign in again.
    EXPECT_CALL(b, GetSamlAssertion()).Times(0);
    EXPECT_CALL(b, GetAwsCredentials(testing::_)).Times(0);

    auto future_a = std::async(std::launch::async, [&]() { return a.GetCredentials().GetAWSAccessKeyId(); });
    // a is now inside its sign-in.
    a_entered.get_future().wait();

    auto future_b = std::async(std::launch::async, [&]() { return b.GetCredentials().GetAWSAccessKeyId(); });
    // b should be waiting on a's sign-in, not running its own.
    auto b_status = future_b.wait_for(std::chrono::milliseconds(200));

    // Always release a to prevent deadlocked test.
    release_a.set_value();
    EXPECT_EQ(std::future_status::timeout, b_status) << "b did not wait for a's in-progress sign-in";
    EXPECT_EQ("ak_a", future_a.get());
    EXPECT_EQ("ak_a", future_b.get());
}

// Failed sign-on leaves empty entry, which is then pruned.
TEST_F(OktaSamlUtilTest, GetCredentials_FailedSignIn_PrunedOnNextCall) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    auto other_credentials = conn_attr_;
    other_credentials[KEY_IDP_PASSWORD] = "different_password";
    MockOktaSamlUtil b(other_credentials, mock_http_client_, mock_sts_client_);

    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Return("saml_a"));
    EXPECT_CALL(a, GetAwsCredentials("saml_a")).WillOnce(testing::Return(Aws::Auth::AWSCredentials()));
    EXPECT_CALL(b, GetSamlAssertion()).WillOnce(testing::Return("saml_b"));
    EXPECT_CALL(b, GetAwsCredentials("saml_b")).WillOnce(testing::Return(Creds("ak_b")));

    EXPECT_TRUE(a.GetCredentials().IsEmpty());
    // Empty cache entry.
    EXPECT_EQ(1U, MockOktaSamlUtil::CredentialsCacheSize());

    EXPECT_EQ("ak_b", b.GetCredentials().GetAWSAccessKeyId());
    EXPECT_EQ(1U, MockOktaSamlUtil::CredentialsCacheSize()) << "Empty sign-on entry was not pruned.";
}

// Expired credentials pruned when GetCredentials is called.
TEST_F(OktaSamlUtilTest, GetCredentials_PruneExpiredCreds) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    auto other_credentials = conn_attr_;
    other_credentials[KEY_IDP_PASSWORD] = "different_password";
    MockOktaSamlUtil b(other_credentials, mock_http_client_, mock_sts_client_);

    const Aws::Auth::AWSCredentials expired_creds("ak_a", "secret", "session", Aws::Utils::DateTime::Now() - std::chrono::hours(1));
    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Return("saml_a"));
    EXPECT_CALL(a, GetAwsCredentials("saml_a")).WillOnce(testing::Return(expired_creds));
    EXPECT_CALL(b, GetSamlAssertion()).WillOnce(testing::Return("saml_b"));
    EXPECT_CALL(b, GetAwsCredentials("saml_b")).WillOnce(testing::Return(Creds("ak_b")));

    a.GetCredentials();
    EXPECT_EQ(1U, MockOktaSamlUtil::CredentialsCacheSize());

    b.GetCredentials();
    EXPECT_EQ(1U, MockOktaSamlUtil::CredentialsCacheSize()) << "Expired entry was not pruned.";
}

// An entry whose sign-in is still running is not pruned.
TEST_F(OktaSamlUtilTest, GetCredentials_SignInInProgress_NotPruned) {
    MockOktaSamlUtil a(conn_attr_, mock_http_client_, mock_sts_client_);
    auto other_credentials = conn_attr_;
    other_credentials[KEY_IDP_PASSWORD] = "different_password";
    MockOktaSamlUtil b(other_credentials, mock_http_client_, mock_sts_client_);

    std::promise<void> a_entered;
    std::promise<void> release_a;
    auto release_a_future = release_a.get_future().share();

    EXPECT_CALL(a, GetSamlAssertion()).WillOnce(testing::Invoke([&]() {
        a_entered.set_value();
        release_a_future.wait();
        return std::string("saml_a");
    }));
    EXPECT_CALL(a, GetAwsCredentials("saml_a")).WillOnce(testing::Return(Creds("ak_a")));
    EXPECT_CALL(b, GetSamlAssertion()).WillOnce(testing::Return("saml_b"));
    EXPECT_CALL(b, GetAwsCredentials("saml_b")).WillOnce(testing::Return(Creds("ak_b")));

    auto future_a = std::async(std::launch::async, [&]() { return a.GetCredentials().GetAWSAccessKeyId(); });
    a_entered.get_future().wait();  // a is inside its sign-in, holding its entry

    EXPECT_EQ("ak_b", b.GetCredentials().GetAWSAccessKeyId());  // b's call runs the sweep
    const size_t size_during_sign_in = MockOktaSamlUtil::CredentialsCacheSize();

    release_a.set_value();  // always release a so the test can't hang
    EXPECT_EQ(2U, size_during_sign_in) << "a's in-progress entry was pruned";
    EXPECT_EQ("ak_a", future_a.get());
}
