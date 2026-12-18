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

#include "adfs_auth_plugin.h"

#include <unordered_set>
#include <vector>

#include "html_util.h"

#include "../../util/aws_sdk_helper.h"
#include "../../util/connection_string_keys.h"
#include "../../util/logger_wrapper.h"
#include "../../util/map_utils.h"
#include "../../util/rds_utils.h"
#include "saml_util.h"

AdfsAuthPlugin::AdfsAuthPlugin(DBC *dbc) : AdfsAuthPlugin(dbc, nullptr) {}

AdfsAuthPlugin::AdfsAuthPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin) : AdfsAuthPlugin(dbc, next_plugin, nullptr, nullptr) {}

namespace {
    std::shared_ptr<SamlUtil> CreateAdfsSamlUtil(
        const DBC* dbc,
        const std::shared_ptr<SamlUtil>& saml_util)
    {
        if (saml_util) {
            return saml_util;
        }
        return std::make_shared<AdfsSamlUtil>(dbc->conn_attr);
    }

    std::shared_ptr<AuthProvider> CreateAdfsAuthProvider(
        DBC* dbc,
        const std::shared_ptr<AuthProvider>& auth_provider)
    {
        if (auth_provider) {
            return auth_provider;
        }
        std::string region = MapUtils::GetStringValue(dbc->conn_attr, KEY_REGION, "");
        if (region.empty()) {
            region = dbc->conn_attr.contains(KEY_SERVER) ?
                RdsUtils::GetRdsRegion(dbc->conn_attr.at(KEY_SERVER))
                : Aws::Region::US_EAST_1;
        }
        return std::make_shared<AuthProvider>(region, Aws::Auth::AWSCredentials());
    }
}  // namespace

AdfsAuthPlugin::AdfsAuthPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin, const std::shared_ptr<SamlUtil> &saml_util, const std::shared_ptr<AuthProvider> &auth_provider)
    : AdfsAuthPlugin(dbc, next_plugin, saml_util, auth_provider, nullptr, nullptr) {}

AdfsAuthPlugin::AdfsAuthPlugin(DBC *dbc, std::shared_ptr<BasePlugin> next_plugin,
                               const std::shared_ptr<SamlUtil> &saml_util, const std::shared_ptr<AuthProvider> &auth_provider,
                               std::shared_ptr<Dialect> dialect, std::shared_ptr<OdbcHelper> odbc_helper)
    : BaseSamlAuthPlugin(dbc, next_plugin,
        CreateAdfsSamlUtil(dbc, saml_util),
        CreateAdfsAuthProvider(dbc, auth_provider),
        dialect, odbc_helper)
{
    this->plugin_name_ = "ADFS";
}

AdfsSamlUtil::AdfsSamlUtil(const std::map<std::string, std::string> &connection_attributes)
    : AdfsSamlUtil(connection_attributes, nullptr, nullptr) {}

AdfsSamlUtil::AdfsSamlUtil(
    const std::map<std::string, std::string> &connection_attributes,
    const std::shared_ptr<Aws::Http::HttpClient> &http_client,
    const std::shared_ptr<Aws::STS::STSClient> &sts_client)
    : SamlUtil(connection_attributes, http_client, sts_client)
{
    relaying_party_id_ = MapUtils::GetStringValue(connection_attributes, KEY_RELAY_PARTY_ID, "");
    if (relaying_party_id_.empty()) {
        LOG(INFO) << "Relaying party ID not supplied, using default: " << DEFAULT_RELAY_ID;
        relaying_party_id_ = DEFAULT_RELAY_ID;
    }

    sign_in_url_ = "https://" + idp_endpoint_ + ":" + idp_port_ + "/adfs/ls/IdpInitiatedSignOn.aspx?loginToRp=" + relaying_party_id_;
}

std::string AdfsSamlUtil::GetSamlAssertion()
{
    std::string url = sign_in_url_;
    const std::shared_ptr<Aws::Http::HttpRequest> http_request = Aws::Http::CreateHttpRequest(url, Aws::Http::HttpMethod::HTTP_GET, Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);
    const std::shared_ptr<Aws::Http::HttpResponse> http_response = http_client_->MakeRequest(http_request);

    std::string retval;
    if (Aws::Http::HttpResponseCode::OK != http_response->GetResponseCode()) {
        LOG(ERROR) << "ADFS request returned bad HTTP response code: " << http_response->GetResponseCode();
        return retval;
    }

    const std::istreambuf_iterator<char> eos;
    std::string body(std::istreambuf_iterator<char>(http_response->GetResponseBody().rdbuf()), eos);

    // Retrieve SAMLResponse value
    std::smatch matches;
    std::string action;
    if (std::regex_search(body, matches, std::regex(FORM_ACTION_PATTERN))) {
        action = HtmlUtil::EscapeHtmlEntity(matches.str(1));
    } else {
        LOG(ERROR) << "Could not extract login action from the response body";
        return retval;
    }

    if (!action.empty() && action[0]=='/') {
        url = "https://";
        url += idp_endpoint_;
        url += ':';
        url += idp_port_;
        url += action;
    }
    DLOG(INFO) << "Updated URL [" << url << "] using Action [" << action << "]";

    const std::map<std::string, std::string> sign_in_parameters = GetParameterFromBody(body);

    if (const std::string sign_in_content = GetFormActionBody(url, sign_in_parameters);
        std::regex_search(sign_in_content, matches, std::regex(SAML_RESPONSE_PATTERN))) {
        return matches.str(1);
    }
    LOG(ERROR) << "Failed SAML Assertion";
    return retval;
}

std::string AdfsSamlUtil::GetCacheKeyScope() {
    return "federatedAuth";
}

std::vector<std::string> AdfsSamlUtil::GetCredentialsIdentity() {
    return std::vector<std::string> {
        idp_endpoint_,
        idp_port_,
        relaying_party_id_,
        idp_username_,
        HashCacheKeySecret(idp_password_),
        idp_role_arn_,
        idp_saml_arn_,
    };
}

std::map<std::string, std::string> AdfsSamlUtil::GetParameterFromBody(std::string &body)
{
    std::map<std::string, std::string> parameters;
    for (const auto& input_tag : GetInputTagsFromBody(body)) {
        const std::string name = GetValueByKey(input_tag, std::string("name"));
        const std::string value = GetValueByKey(input_tag, std::string("value"));
        DLOG(INFO) << "Input Tag [" << input_tag << "], Name [" << name << "], Value [" << value << "]";
        std::string name_lower(name);
        std::ranges::transform(name_lower, name_lower.begin(), [](unsigned char c) {
            return std::tolower(c);
        });

        if (name_lower.find("username") != std::string::npos) {
            parameters.insert(std::pair<std::string, std::string>(name, std::string(idp_username_)));
        } else if (name_lower.find("authmethod") != std::string::npos) {
            if (!value.empty()) {
                parameters.insert(std::pair<std::string, std::string>(name, value));
            }
        } else if (name_lower.find("password") != std::string::npos) {
            parameters.insert(std::pair<std::string, std::string>(name, std::string(idp_password_)));
        } else if (!name.empty()) {
            parameters.insert(std::pair<std::string, std::string>(name, value));
        }
    }

    DLOG(INFO) << "parameters size: " << parameters.size();
    for (auto&[key, value] : parameters) {
        DLOG(INFO) << "Parameter Key [" << key << "], Value Size [" << value.size() << "]";
    }

    return parameters;
}

std::string AdfsSamlUtil::GetFormActionBody(const std::string &url, const std::map<std::string, std::string> &params)
{
    if (!ValidateUrl(url)) {
        return "";
    }

    const std::shared_ptr<Aws::Http::HttpRequest> req = Aws::Http::CreateHttpRequest(url, Aws::Http::HttpMethod::HTTP_POST, Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);

    // Set content
    std::string body;
    for (const auto&[key, value] : params) {
        body += key;
        body += '=';
        body += value;
        body += '&';
    }
    if (!body.empty()) {
        body.pop_back();
    }

    const std::shared_ptr<Aws::StringStream> string_stream = std::make_shared<Aws::StringStream>();
    *string_stream << body;

    req->AddContentBody(string_stream);
    req->SetContentLength(std::to_string(body.size()));

    // Check response code
    const std::shared_ptr<Aws::Http::HttpResponse> response = http_client_->MakeRequest(req);
    if (response->GetResponseCode() != Aws::Http::HttpResponseCode::OK) {
        LOG(WARNING) << "ADFS request returned bad HTTP response code: " << response->GetResponseCode();
        if (response->HasClientError()) {
            LOG(WARNING) << "HTTP Client Error: " << response->GetClientErrorMessage();
        }
        return "";
    }

    const std::istreambuf_iterator<char> eos;
    std::string resp_body(std::istreambuf_iterator<char>(response->GetResponseBody().rdbuf()), eos);
    return resp_body;
}

bool AdfsSamlUtil::ValidateUrl(const std::string &url)
{
    const std::regex pattern(URL_PATTERN);

    if (!regex_match(url, pattern)) {
        LOG(ERROR) << "Invalid URL, failed to match ADFS URL pattern";
        return false;
    }
    return true;
}

std::vector<std::string> AdfsSamlUtil::GetInputTagsFromBody(const std::string &body)
{
    std::unordered_set<std::string> hash_set;
    std::vector<std::string> retval;

    std::smatch matches;
    const std::regex pattern(INPUT_TAG_PATTERN);
    std::string source = body;
    while (std::regex_search(source,matches, pattern)) {
        const std::string tag = matches.str(0);
        std::string tag_name = GetValueByKey(tag, std::string("name"));
        DLOG(INFO) << "Tag [" << tag << "], Tag Name [" << tag_name << "]";
        std::ranges::transform(tag_name, tag_name.begin(), [](const unsigned char c) {
            return std::tolower(c);
        });
        if (!tag_name.empty() && !hash_set.contains(tag_name)) {
            hash_set.insert(tag_name);
            retval.push_back(tag);
            DLOG(INFO) << "Saved input_tag: " << tag;
        }

        source = matches.suffix().str();
    }

    DLOG(INFO) << "Input tags vector size: " << retval.size();
    return retval;
}

std::string AdfsSamlUtil::GetValueByKey(const std::string &input, const std::string &key)
{
    std::string pattern("(");
    pattern += key;
    pattern += ")\\s*=\\s*\"(.*?)\"";

    if (std::smatch matches; std::regex_search(input, matches, std::regex(pattern))) {
        return HtmlUtil::EscapeHtmlEntity(matches.str(2));
    }
    return "";
}
