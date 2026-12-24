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

#ifndef DIALECT_AURORA_DB_CLUSTER_GROUP_H
#define DIALECT_AURORA_DB_CLUSTER_GROUP_H

#include "dialect.h"
#include "dialect_mysql.h"
#include "dialect_postgres.h"

// The routing endpoints of an Aurora DB cluster group (rw- and ro- under db-cluster-group). The routing layer forwards
// each statement to a member cluster, so the router has no instance topology of its own: a topology query would
// describe a member cluster, not the router. These dialects keep the engine's port, error classes and read-only
// statements, and have no topology, Blue/Green or detection queries: UpdateDialect queries nothing, and PluginService
// gives them the plain HostListProvider, so no topology monitor starts.

// codechecker_suppress [misc-multiple-inheritance]
class DialectAuroraDbClusterGroupPostgres : public DialectPostgres {
public:
    DatabaseDialectType GetDialectType() override { return DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL; };
};

// codechecker_suppress [misc-multiple-inheritance]
class DialectAuroraDbClusterGroupMySql : public DialectMySql {
public:
    DatabaseDialectType GetDialectType() override { return DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL; };
};

#endif  // DIALECT_AURORA_DB_CLUSTER_GROUP_H
