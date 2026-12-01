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

#include "toxiproxy_helper.h"

#include <nlohmann/json.hpp>

#include <iostream>
#include <stdexcept>

#include "test_utils.h"

ToxiproxyHelper::ToxiproxyHelper() {}

int ToxiproxyHelper::ListenPort() const {
    return listen_port_;
}

void ToxiproxyHelper::CreateProxy(const std::string& upstream_host, const int upstream_port) {
    http_client_ = std::make_unique<TOXIPROXY::TOXIPROXY_HTTP_CLIENT>("http", host_, port_);
    http_client_->delete_path(ProxyPath());

    // The client returns an empty string value instead of throwing when the server cannot be reached.
    // Posting to /proxies instead of using client->create_proxy() due to bug in library which is using /proxies/ instead.
    const auto created = http_client_->post("/proxies", nlohmann::json{
        {"name", PROXY_NAME},
        {"listen", "127.0.0.1:" + std::to_string(listen_port_)},
        {"upstream", upstream_host + ":" + std::to_string(upstream_port)}});
    if (!created.is_object() || created.contains("error")) {
        throw std::runtime_error("Toxiproxy create proxy failed: " + created.dump());
    }
    proxy_created_ = true;

    api_client_ = std::make_unique<TOXIPROXY::TOXIPROXY_CLIENT>(host_, port_);
    proxy_ = api_client_->get_proxy(PROXY_NAME);
}

void ToxiproxyHelper::DisableConnectivity(const int duration_ms) const {
    const auto toxics = proxy_->get_toxics();

    if (toxics) {
        toxics->timeout(DOWNSTREAM_TOXIC, TOXIPROXY::TOXIC_DIRECTION::DOWNSTREAM, duration_ms);
        toxics->timeout(UPSTREAM_TOXIC, TOXIPROXY::TOXIC_DIRECTION::UPSTREAM, duration_ms);
    }
}

void ToxiproxyHelper::EnableConnectivity() const {
    const auto toxics = proxy_->get_toxics();

    if (toxics) {
        TOXIPROXY::TOXIC* downstream = toxics->get(DOWNSTREAM_TOXIC);
        TOXIPROXY::TOXIC* upstream = toxics->get(UPSTREAM_TOXIC);

        if (downstream) {
            downstream->remove();
        }
        if (upstream) {
            upstream->remove();
        }
    }
}

void ToxiproxyHelper::DeleteProxy() noexcept {
    try {
        if (http_client_ && proxy_created_) {
            http_client_->delete_path(ProxyPath());
            proxy_created_ = false;
        }
    } catch (const std::exception& e) {
        std::cout << "[Toxiproxy] Cleanup failed: " << e.what() << std::endl;
    }
}

std::string ToxiproxyHelper::ProxyPath() {
    return std::string("/proxies/") + PROXY_NAME;
}
