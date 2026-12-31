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

#ifndef SUBSTITUTE_CONNECT_ROUTING_H_
#define SUBSTITUTE_CONNECT_ROUTING_H_

#include <functional>
#include <memory>
#include <string>

#include "../../../../driver.h"
#include "../../../../util/concurrent_map.h"
#include "../../../../util/odbc_helper.h"
#include "../../blue_green_role.h"
#include "../../blue_green_status.h"
#include "base_connect_routing.h"

class SubstituteConnectRouting : public BaseConnectRouting {
public:
    SubstituteConnectRouting(
        std::string host_port,
        BlueGreenRole role,
        HostInfo substitute_info,
        std::vector<HostInfo> iam_hosts,
        std::function<void(const std::string&)> iam_connect_notify = nullptr)
        : substitute_info_{ substitute_info },
          iam_hosts_{ iam_hosts },
          iam_connect_notify_{ iam_connect_notify },
          BaseConnectRouting(host_port, role) { route_class_ = "SubstituteConnectRouting"; };

    SQLRETURN Connect(
        DBC* dbc,
        HostInfo info,
        std::shared_ptr<OdbcHelper> odbc_helper,
        std::shared_ptr<ConcurrentMap<std::string, BlueGreenStatus>> status_cache,
        const std::shared_ptr<BasePlugin>& plugin_chain) override;

protected:
    // Substitution targets read directly by the IAM-aware connect subclasses
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
    HostInfo substitute_info_;
    std::vector<HostInfo> iam_hosts_;
    std::function<void(const std::string&)> iam_connect_notify_;
    // NOLINTEND(misc-non-private-member-variables-in-classes)
};

#endif // SUBSTITUTE_CONNECT_ROUTING_H_
