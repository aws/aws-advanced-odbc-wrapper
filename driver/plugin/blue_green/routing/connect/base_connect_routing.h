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

#ifndef BASE_CONNECT_ROUTING_H_
#define BASE_CONNECT_ROUTING_H_

#include <memory>
#include <string>

#include "../../../../driver.h"
#include "../../../../host_info.h"
#include "../../../../util/concurrent_map.h"
#include "../../../../util/odbc_helper.h"
#include "../../blue_green_role.h"
#include "../../blue_green_status.h"
#include "../base_routing.h"

class BasePlugin;

class BaseConnectRouting : public BaseRouting {
public:
    BaseConnectRouting(std::string host_port, BlueGreenRole role) : BaseRouting(host_port, role) {};

    // plugin_chain is the chain of the connection the Blue/Green plugin belongs to. A route that opens a connection
    // does it through this chain: the DBC may be an internal one, e.g. a read write splitting reader, that only
    // borrows the PluginService and has no PluginManager of its own
    virtual SQLRETURN Connect(
        DBC* dbc,
        HostInfo info,
        std::shared_ptr<OdbcHelper> odbc_helper,
        std::shared_ptr<ConcurrentMap<std::string, BlueGreenStatus>> status_cache,
        const std::shared_ptr<BasePlugin>& plugin_chain);
};

#endif // BASE_CONNECT_ROUTING_H_
