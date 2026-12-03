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

#ifndef TOXIPROXY_HELPER_H_
#define TOXIPROXY_HELPER_H_

#include <memory>
#include <string>

#include <toxiproxy/toxiproxy_client.h>
#include <toxiproxy/toxiproxy_http_client.h>

class ToxiproxyHelper {
public:
    ToxiproxyHelper();

    // Returns the port on which the proxy listens for connections from the driver.
    int ListenPort() const;

    // Replaces any proxy left behind by a previous run, then creates one that forwards to the upstream.
    // Throws std::exception if the Toxiproxy server is unreachable or rejects the request.
    void CreateProxy(const std::string& upstream_host, int upstream_port);

    // Disables connectivity by adding timeout toxics to simulate a network outage.
    // timeout_ms is the time until Toxiproxy closes the connection, in milliseconds.
    void DisableConnectivity(int timeout_ms) const;

    void EnableConnectivity() const;

    // Deleting the proxy also removes its toxics.
    void DeleteProxy() noexcept;

private:
    static constexpr const char* PROXY_NAME = "proxy";
    static constexpr const char* UPSTREAM_TOXIC = "UPSTREAM";
    static constexpr const char* DOWNSTREAM_TOXIC = "DOWNSTREAM";

    static std::string ProxyPath();

    // Toxiproxy server host and port, and the port on which the proxy listens for connections from the driver.
    std::string host_ = "127.0.0.1";
    int port_ = 8474;
    int listen_port_ = 18474;

    // Raw HTTP client, creates and deletes the proxy.
    std::unique_ptr<TOXIPROXY::TOXIPROXY_HTTP_CLIENT> http_client_;
    // Library client, looks up the proxy and its toxics.
    std::unique_ptr<TOXIPROXY::TOXIPROXY_CLIENT> api_client_;
    // The proxy object, used to create and delete toxics.
    TOXIPROXY::PROXY* proxy_ = nullptr;
};

#endif  // TOXIPROXY_HELPER_H_
