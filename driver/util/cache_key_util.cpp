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

#include "cache_key_util.h"

#include <aws/core/auth/AWSCredentials.h>
#include <aws/core/utils/Array.h>
#include <aws/core/utils/HashingUtils.h>
#include <aws/core/utils/crypto/Factories.h>
#include <aws/core/utils/crypto/SecureRandom.h>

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

std::string Hmac(const std::string& value) {
    const Aws::Utils::ByteBuffer to_sign(
        reinterpret_cast<const unsigned char*>(value.data()), value.size());
    const Aws::Utils::ByteBuffer mac =
        Aws::Utils::HashingUtils::CalculateSHA256HMAC(to_sign, CacheKeyHmacSecret());
    return Aws::Utils::HashingUtils::Base64Encode(mac);
}
}  // namespace

namespace CacheKeyUtil {

std::string EscapeComponent(const std::string& component) {
    std::string str;
    for (const char c : component) {
        if (c == '\\' || c == ':') {
            str += '\\';
        }
        str += c;
    }
    return str;
}

std::string HashSecret(const std::string& value) {
    if (value.empty()) {
        return "";
    }
    return Hmac(value);
}

std::string CredentialsIdentity(const Aws::Auth::AWSCredentials& credentials) {
    std::string parts = credentials.GetAWSAccessKeyId();
    parts.push_back('\0');
    parts.append(credentials.GetAWSSecretKey());
    const std::string& session_token = credentials.GetSessionToken();
    if (!session_token.empty()) {
        parts.push_back('\0');
        parts.append(session_token);
    }
    return Hmac(parts);
}

std::string Build(const std::string& scope, const std::vector<std::string>& components) {
    std::string key = EscapeComponent(scope);
    for (const std::string& component : components) {
        key.append(":").append(EscapeComponent(component));
    }
    return key;
}

}  // namespace CacheKeyUtil
