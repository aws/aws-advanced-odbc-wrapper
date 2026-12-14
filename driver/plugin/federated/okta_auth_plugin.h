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

#ifndef OKTA_AUTH_PLUGIN_H_
#define OKTA_AUTH_PLUGIN_H_

#include <cstdint>

#include "../../driver.h"
#include "../../util/auth_provider.h"
#include "base_saml_auth_plugin.h"
#include "browser_auth_flow.h"
#include "saml_util.h"

enum MfaType : std::uint8_t {
    NONE,
    TOTP,
    PUSH,
};

static std::map<std::string, MfaType> const MFA_TYPE_TABLE = {
    {"", MfaType::NONE},
    {VALUE_MFA_TOTP, MfaType::TOTP},
    {VALUE_MFA_PUSH, MfaType::PUSH},
};

// codechecker_suppress [misc-multiple-inheritance]
class OktaSamlUtil : public SamlUtil, protected BrowserAuthFlow {
public:
    explicit OktaSamlUtil(const std::map<std::string, std::string> &connection_attributes);
    OktaSamlUtil(const std::map<std::string, std::string> &connection_attributes, const std::shared_ptr<Aws::Http::HttpClient> &http_client, const std::shared_ptr<Aws::STS::STSClient> &sts_client);
    std::string GetSamlAssertion() override;
    std::string GetCacheKeyScope() override;
    std::vector<std::string> GetCredentialsIdentity() override;

private:
    std::string GetSessionToken();
    std::string GetSamlAssertionViaBrowser();

    std::string VerifyTOTPChallenge(const std::string &verify_url, const std::string &state_token);

    std::string VerifyPushChallenge(const std::string &verify_url, const std::string &state_token);

    static constexpr int DEFAULT_MFA_TIMEOUT_SECS = 60;
    static inline const std::string DEFAULT_MFA_TIMEOUT = std::to_string(DEFAULT_MFA_TIMEOUT_SECS);
    static inline const int VERIFY_PUSH_INTERVAL = 5;
    static inline const std::string DEFAULT_PORT = "8080";
    static inline const std::string WEBSERVER_HOST = "http://127.0.0.1";
    std::string sign_in_url_;
    std::string session_token_url_;
    MfaType mfa_type_;
    std::string mfa_port_;
    std::string mfa_timeout_;
    // Browser-SAML listener settings, independent of the headless MFA popup keys.
    std::string listen_port_;
    std::string response_timeout_;
    // Resolved once in the constructor (browser mode only): the Okta SSO URL to open.
    std::string sso_url_;
    std::string app_id_;

    static inline const std::regex SAML_RESPONSE_PATTERN = std::regex("<input name=\"SAMLResponse\".+value=\"(.+)\"/\\>");
};

class OktaAuthPlugin : public BaseSamlAuthPlugin {
public:
    explicit OktaAuthPlugin(DBC* dbc);
    OktaAuthPlugin(DBC* dbc, std::shared_ptr<BasePlugin> next_plugin);
    OktaAuthPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin, const std::shared_ptr<SamlUtil> &saml_util, const std::shared_ptr<AuthProvider> &auth_provider);
    OktaAuthPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin,
                   const std::shared_ptr<SamlUtil> &saml_util, const std::shared_ptr<AuthProvider> &auth_provider,
                   std::shared_ptr<Dialect> dialect, std::shared_ptr<OdbcHelper> odbc_helper);
};

#endif // OKTA_AUTH_PLUGIN_H_
