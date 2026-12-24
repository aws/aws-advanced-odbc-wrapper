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

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "../../driver/dialect/dialect.h"
#include "../../driver/dialect/dialect_aurora_db_cluster_group.h"
#include "../../driver/dialect/dialect_aurora_mysql.h"
#include "../../driver/dialect/dialect_aurora_postgres.h"
#include "../../driver/util/connection_string_keys.h"

namespace {
    // SQLSTATEs on both sides of each prefix the dialects classify, and some they don't.
    const std::vector<std::string> SQL_STATES = {
        "28P01", "28000", "28001", "08001", "08S01", "08006", "53300", "57P01", "57P02", "57P03", "57014", "58030",
        "99999", "F0000", "XX000", "HYT00", "HY000", "HY001", "40001", "42883", "0A000", "",
    };

    const std::vector<std::string> ERROR_MESSAGES = {
        "",
        "FATAL: PAM authentication failed for user \"admin\"",
        "FATAL: password authentication failed for user \"admin\"",
        "Access denied for user 'admin'@'10.0.0.1'",
        "could not connect to server: Connection refused",
    };

    const std::vector<std::string> STATEMENTS = {
        "SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY",
        "SET SESSION CHARACTERISTICS AS TRANSACTION READ WRITE",
        "SET SESSION TRANSACTION READ ONLY",
        "SET SESSION TRANSACTION READ WRITE",
        "SELECT 1",
    };

    // The routing endpoint dialect behaves as the Aurora dialect of its engine wherever the engine decides.
    void ExpectSameEngineBehavior(Dialect& routing, Dialect& aurora) {
        EXPECT_EQ(aurora.GetDefaultPort(), routing.GetDefaultPort());
        EXPECT_EQ(aurora.GetSetReadOnlyQuery(), routing.GetSetReadOnlyQuery());
        EXPECT_EQ(aurora.GetSetReadWriteQuery(), routing.GetSetReadWriteQuery());
        for (const std::string& state : SQL_STATES) {
            EXPECT_EQ(aurora.IsSqlStateNetworkError(state.c_str()), routing.IsSqlStateNetworkError(state.c_str()))
                << state;
            EXPECT_EQ(aurora.IsSqlStateAccessError(state.c_str()), routing.IsSqlStateAccessError(state.c_str()))
                << state;
            for (const std::string& message : ERROR_MESSAGES) {
                EXPECT_EQ(aurora.IsSqlStateAccessError(state.c_str(), message),
                          routing.IsSqlStateAccessError(state.c_str(), message)) << state << ": " << message;
            }
        }
        for (const std::string& statement : STATEMENTS) {
            EXPECT_EQ(aurora.DoesStatementSetReadOnly(statement), routing.DoesStatementSetReadOnly(statement))
                << statement;
        }
    }

    // Nothing that queries the server for a topology, a role, a Blue/Green deployment or a better dialect.
    void ExpectNoTopology(const std::shared_ptr<Dialect>& dialect) {
        EXPECT_EQ("", dialect->GetTopologyQuery());
        EXPECT_EQ("", dialect->GetWriterIdQuery());
        EXPECT_EQ("", dialect->GetWriterIdColumnName());
        EXPECT_EQ("", dialect->GetReplicaSourceQuery());
        EXPECT_EQ("", dialect->GetNodeIdQuery());
        EXPECT_EQ("", dialect->GetIsReaderQuery());
        EXPECT_EQ(DatabaseDialectType::UNKNOWN_DIALECT, dialect->GetUpdateCandidate());
        EXPECT_EQ(nullptr, std::dynamic_pointer_cast<DialectBlueGreen>(dialect));
        EXPECT_EQ(nullptr, std::dynamic_pointer_cast<DialectLimitless>(dialect));
        EXPECT_EQ(nullptr, std::dynamic_pointer_cast<DialectMultiAzCluster>(dialect));
    }
}  // namespace

TEST(DialectTest, ClusterGroupPostgres_EngineBehaviorOfAuroraPostgres) {
    DialectAuroraDbClusterGroupPostgres routing;
    DialectAuroraPostgres aurora;
    EXPECT_EQ(5432, routing.GetDefaultPort());
    EXPECT_TRUE(routing.IsSqlStateNetworkError("08S01"));
    EXPECT_FALSE(routing.IsSqlStateNetworkError("HY000"));
    EXPECT_TRUE(static_cast<Dialect&>(routing).IsSqlStateAccessError("08001", "PAM authentication failed"));
    ExpectSameEngineBehavior(routing, aurora);
}

TEST(DialectTest, ClusterGroupMySql_EngineBehaviorOfAuroraMySql) {
    DialectAuroraDbClusterGroupMySql routing;
    DialectAuroraMySql aurora;
    EXPECT_EQ(3306, routing.GetDefaultPort());
    EXPECT_TRUE(routing.IsSqlStateNetworkError("08S01"));
    EXPECT_TRUE(routing.IsSqlStateNetworkError("HY000"));
    EXPECT_TRUE(static_cast<Dialect&>(routing).IsSqlStateAccessError("28000", ""));
    ExpectSameEngineBehavior(routing, aurora);
}

TEST(DialectTest, ClusterGroupDialects_NoTopology) {
    const std::shared_ptr<Dialect> postgres = std::make_shared<DialectAuroraDbClusterGroupPostgres>();
    const std::shared_ptr<Dialect> mysql = std::make_shared<DialectAuroraDbClusterGroupMySql>();
    EXPECT_EQ(DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL, postgres->GetDialectType());
    EXPECT_EQ(DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL, mysql->GetDialectType());
    ExpectNoTopology(postgres);
    ExpectNoTopology(mysql);
    EXPECT_EQ(nullptr, std::dynamic_pointer_cast<DialectAuroraPostgres>(postgres));
    EXPECT_EQ(nullptr, std::dynamic_pointer_cast<DialectAuroraMySql>(mysql));
}

// The engine base dialects took over the engine behavior of the Aurora dialects, which still have their topology.
TEST(DialectTest, AuroraDialects_KeepEngineAndTopology) {
    const std::shared_ptr<Dialect> postgres = std::make_shared<DialectAuroraPostgres>();
    const std::shared_ptr<Dialect> mysql = std::make_shared<DialectAuroraMySql>();
    EXPECT_EQ(5432, postgres->GetDefaultPort());
    EXPECT_EQ(3306, mysql->GetDefaultPort());
    EXPECT_EQ("SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY", postgres->GetSetReadOnlyQuery());
    EXPECT_EQ("SET SESSION TRANSACTION READ WRITE", mysql->GetSetReadWriteQuery());
    EXPECT_FALSE(postgres->GetTopologyQuery().empty());
    EXPECT_FALSE(mysql->GetTopologyQuery().empty());
    EXPECT_EQ(DatabaseDialectType::MULTI_AZ_PG, postgres->GetUpdateCandidate());
    EXPECT_EQ(DatabaseDialectType::MULTI_AZ_MYSQL, mysql->GetUpdateCandidate());
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DialectBlueGreen>(postgres));
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<DialectBlueGreen>(mysql));
}

TEST(DialectTest, DatabaseDialectFromString_ClusterGroup) {
    EXPECT_EQ(DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL,
              Dialect::DatabaseDialectFromString(VALUE_DB_DIALECT_AURORA_DB_CLUSTER_GROUP_POSTGRESQL));
    EXPECT_EQ(DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL,
              Dialect::DatabaseDialectFromString(VALUE_DB_DIALECT_AURORA_DB_CLUSTER_GROUP_MYSQL));
    EXPECT_EQ(DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL,
              Dialect::DatabaseDialectFromString("Aurora_Db_Cluster_Group_MySQL"));
    EXPECT_EQ(DatabaseDialectType::UNKNOWN_DIALECT, Dialect::DatabaseDialectFromString("AURORA_DB_CLUSTER_GROUP"));
}
