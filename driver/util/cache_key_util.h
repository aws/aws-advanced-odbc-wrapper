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

#ifndef CACHE_KEY_UTIL_H_
#define CACHE_KEY_UTIL_H_

#include <string>
#include <vector>

// Forward Declarations
namespace Aws::Auth {
    class AWSCredentials;
}

// Builds the cache keys for credentials and tokens that are only valid for one AWS identity.
// Entries keyed without the identity can be served to a connection that signs with different
// credentials, which lets that connection authenticate without its own permissions being evaluated.
namespace CacheKeyUtil {

// Escapes ':' and '\\' so that two different component lists cannot produce the same key, for
// example a user named "a:b" and a user "a" whose next component is "b".
std::string EscapeComponent(const std::string& component);

// A keyed hash of a secret, such as a password, so it can be part of a key without being kept in
// it. The key is random per process, so a cache key that reaches a log can neither be reversed nor
// confirmed against a guess. An empty value hashes to an empty string.
std::string HashSecret(const std::string& value);

// A keyed hash of the access key id, the secret access key and, for temporary credentials, the
// session token, so it changes whenever different credentials are used. The secret is included
// because the access key id alone is not secret: without it, a connection presenting the right
// access key id and a wrong secret would be handed a token signed with the real secret.
std::string CredentialsIdentity(const Aws::Auth::AWSCredentials& credentials);

// Joins a scope, which names the owner of the entry so that two owners never share one, with the
// components that identify what the entry is valid for.
std::string Build(const std::string& scope, const std::vector<std::string>& components);

}  // namespace CacheKeyUtil

#endif // CACHE_KEY_UTIL_H_
