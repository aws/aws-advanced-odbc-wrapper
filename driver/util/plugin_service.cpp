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

#include "plugin_service.h"

#include <optional>

#include "../dialect/dialect.h"
#include "../dialect/dialect_aurora_db_cluster_group.h"
#include "../dialect/dialect_aurora_dsql.h"
#include "../dialect/dialect_aurora_mysql.h"
#include "../dialect/dialect_aurora_postgres.h"
#include "../driver.h"
#include "../host_list_providers/aurora_topology_util.h"
#include "../host_list_providers/host_list_provider.h"
#include "../host_list_providers/multi_az_topology_util.h"
#include "../host_list_providers/rds_host_list_provider.h"
#include "../host_selector/highest_weight_host_selector.h"
#include "../host_selector/random_host_selector.h"
#include "../host_selector/round_robin_host_selector.h"
#include "auth_provider.h"
#include "map_utils.h"
#include "number_utils.h"
#include "plugin_chain_builder.h"
#include "rds_utils.h"

PluginService::PluginService(const std::shared_ptr<RdsLibLoader>& lib_loader, std::map<std::string, std::string> original_conn_attr)
    : PluginService(lib_loader, nullptr, original_conn_attr, "") {}

PluginService::PluginService(const std::shared_ptr<RdsLibLoader>& lib_loader, const ENV* env, std::map<std::string, std::string> original_conn_attr)
    : PluginService(lib_loader, env, original_conn_attr, "") {}

PluginService::PluginService(const std::shared_ptr<RdsLibLoader>& lib_loader, const ENV* env, std::map<std::string, std::string> original_conn_attr, std::string original_conn_str) :
    original_conn_str_{ std::move(original_conn_str) },
    original_conn_attr_{ std::move(original_conn_attr) }
{
    this->initial_host_ = HostInfo(
        MapUtils::GetStringValue(original_conn_attr_, KEY_SERVER, ""),
        MapUtils::GetIntValue(original_conn_attr_, KEY_PORT, HostInfo::NO_PORT)
    );
    this->current_host_ = this->initial_host_;

    if (original_conn_attr_.contains(KEY_ENDPOINT_TEMPLATE)) {
        const std::string pattern = original_conn_attr_.at(KEY_ENDPOINT_TEMPLATE);
        const size_t colon_pos = pattern.rfind(':');
        const bool has_port_suffix = colon_pos != std::string::npos && colon_pos > pattern.rfind('.');
        if (has_port_suffix) {
            const std::string host_part = pattern.substr(0, colon_pos);
            const std::optional<int> port_part = NumberUtils::ParseInt(pattern.substr(colon_pos + 1));
            if (!port_part.has_value()) {
                LOG(WARNING) << "Invalid port in " << KEY_ENDPOINT_TEMPLATE << " \"" << pattern << "\"; using the connection port";
            }
            this->template_host_ = HostInfo(host_part, port_part.value_or(this->initial_host_.GetPort()));
        } else {
            this->template_host_ = HostInfo(pattern, this->initial_host_.GetPort());
        }
    } else {
        this->template_host_ = HostInfo(
            RdsUtils::GetRdsInstanceHostPattern(this->initial_host_.GetHost()),
            this->initial_host_.GetPort()
        );
    }
    this->cluster_id_ = InitClusterId(original_conn_attr_);
    this->host_selector_ = InitHostSelector(original_conn_attr_);
    this->dialect_ = InitDialect(original_conn_attr_);
    this->odbc_helper_ = std::make_shared<OdbcHelper>(lib_loader, env);

    const DatabaseDialectType dialect_type = this->dialect_->GetDialectType();
    if (dialect_type == DatabaseDialectType::MULTI_AZ_MYSQL || dialect_type == DatabaseDialectType::MULTI_AZ_PG) {
        this->topology_util_ = std::make_shared<MultiAzTopologyUtil>(this->odbc_helper_, this->dialect_);
    } else {
        this->topology_util_ = std::make_shared<AuroraTopologyUtil>(this->odbc_helper_, this->dialect_);
    }
}

PluginService::~PluginService()
{
    host_list_provider_ = nullptr;
    topology_util_ = nullptr;
    odbc_helper_ = nullptr;
    dialect_ = nullptr;
    host_selector_ = nullptr;
    plugin_chain_ = nullptr;
    delete monitor_dbc_;
}

std::string PluginService::GetClusterId() {
    return this->cluster_id_;
}

std::string PluginService::GetOriginalConnStr() {
    return this->original_conn_str_;
}

std::map<std::string, std::string> PluginService::GetOriginalConnAttr() {
    return this->original_conn_attr_;
}

HostInfo PluginService::GetCurrentHostInfo() {
    const std::lock_guard<std::mutex> lock_guard(lock_);
    const std::vector<HostInfo> hosts = GetHosts();
    if (this->current_host_ != HostInfo{} || hosts.empty()) {
        return this->current_host_;
    }

    if (const HostInfo writer = topology_util_->GetWriter(hosts); writer != HostInfo{}) {
        this->current_host_ = writer;
        return writer;
    }

    this->current_host_ = hosts.at(0);
    return this->current_host_;
}

HostInfo PluginService::GetInitialHostInfo() {
    return this->initial_host_;
}

HostInfo PluginService::GetTemplateHostInfo() {
    return this->template_host_;
}

void PluginService::SetCurrentHostInfo(const HostInfo& info) {
    const std::lock_guard<std::mutex> lock_guard(lock_);
    this->current_host_ = info;
}

void PluginService::SetInitialHostInfo(const HostInfo& info) {
    this->initial_host_ = info;
}

void PluginService::SetTemplateHostInfo(const HostInfo& info) {
    this->template_host_ = info;
}

std::shared_ptr<HostSelector> PluginService::GetHostSelector() {
    return this->host_selector_;
}

std::shared_ptr<Dialect> PluginService::GetDialect() {
    return this->dialect_;
}

std::shared_ptr<OdbcHelper> PluginService::GetOdbcHelper() {
    return this->odbc_helper_;
}

std::shared_ptr<TopologyUtil> PluginService::GetTopologyUtil() {
    return this->topology_util_;
}

std::shared_ptr<HostListProvider> PluginService::GetHostListProvider() {
    if (host_list_provider_ == nullptr) {
        InitHostListProvider();
    }
    return this->host_list_provider_;
}

void PluginService::RefreshHosts() {
    if (!this->host_list_provider_) {
        InitHostListProvider();
    }
    const std::vector<HostInfo> new_hosts = this->host_list_provider_->Refresh();
    this->SetHosts(new_hosts);
}

void PluginService::ForceRefreshHosts(bool verify_writer, std::chrono::milliseconds timeout_ms) {
    if (!this->host_list_provider_) {
        InitHostListProvider();
    }
    const std::vector<HostInfo> new_hosts = this->host_list_provider_->ForceRefresh(verify_writer, timeout_ms);
    if (!new_hosts.empty()) {
        this->SetHosts(new_hosts);
    }
}

std::vector<HostInfo> PluginService::GetHosts() {
    return topology_map_->Get(this->cluster_id_).value_or(std::vector<HostInfo>{});
}

void PluginService::SetHosts(const std::vector<HostInfo>& hosts) {
    topology_map_->Put(this->cluster_id_, hosts);
}

std::vector<HostInfo> PluginService::GetFilteredHosts() {
    std::vector<HostInfo> hosts = topology_map_->Get(this->cluster_id_).value_or(std::vector<HostInfo>{});
    HostFilter host_filter = host_filter_map_->Get(this->initial_host_.GetHost()).value_or(HostFilter{});

    if (host_filter.allowed_host_ids.empty() && host_filter.blocked_host_ids.empty()) {
        return hosts;
    }

    std::vector<HostInfo> filtered_hosts;
    std::copy_if(hosts.begin(), hosts.end(), std::back_inserter(filtered_hosts),
        [&](const HostInfo& host) {
            const std::string host_id = host.GetHostId();
            if (!host_filter.allowed_host_ids.empty()) {
                return host_filter.allowed_host_ids.contains(host_id);
            }
            if (!host_filter.blocked_host_ids.empty()) {
                return !(host_filter.endpoint_type == "READER" && host.IsHostWriter())
                    && !host_filter.blocked_host_ids.contains(host_id);
            }
            return true;
        }
    );
    return filtered_hosts;
}

void PluginService::SetHostFilter(const HostFilter& filter) {
    SetEndpointHostFilter(this->initial_host_.GetHost(), filter);
}

void PluginService::SetEndpointHostFilter(const std::string& endpoint, const HostFilter& filter) {
    host_filter_map_->Put(endpoint, filter);
}

std::shared_ptr<BasePlugin> PluginService::GetPluginChain() {
    return this->plugin_chain_;
}

void PluginService::SetPluginChain(std::shared_ptr<BasePlugin> plugin_chain) {
    this->plugin_chain_ = std::move(plugin_chain);
}

void PluginService::InitHostListProvider() {
    if (this->host_list_provider_) {
        return;
    }

    switch (this->dialect_->GetDialectType()) {
        case DatabaseDialectType::AURORA_POSTGRESQL:
        case DatabaseDialectType::AURORA_POSTGRESQL_LIMITLESS:
        case DatabaseDialectType::AURORA_MYSQL:
        case DatabaseDialectType::MULTI_AZ_MYSQL:
        case DatabaseDialectType::MULTI_AZ_PG:
        {
            std::map<std::string, std::string> monitoring_map = this->original_conn_attr_;
            std::string monitoring_cluster_id = MapUtils::GetStringValue(monitoring_map, KEY_CLUSTER_ID, "<empty>");
            monitoring_cluster_id = monitoring_cluster_id + "-monitor";
            monitoring_map.insert_or_assign(KEY_CLUSTER_ID, monitoring_cluster_id);

            delete monitor_dbc_;
            monitor_dbc_ = new DBC();
            monitor_dbc_->conn_attr = monitoring_map;
            const std::shared_ptr<PluginService> monitor_plugin_service = std::make_shared<PluginService>(this->odbc_helper_->GetLibLoader(), monitoring_map);
            const std::shared_ptr<BasePlugin> plugin_head = PluginChainBuilder::MonitoringBuild(monitor_dbc_, monitor_plugin_service);
            monitor_plugin_service->SetPluginChain(plugin_head);
            this->host_list_provider_ = std::make_shared<RdsHostListProvider>(
                this->topology_util_,
                monitor_plugin_service
            );
            break;
        }
        default:
            this->host_list_provider_ = std::make_shared<HostListProvider>(this->cluster_id_);
    }
}

void PluginService::ReleaseHostListProvider() {
    host_list_provider_ = nullptr;
    delete monitor_dbc_;
    monitor_dbc_ = nullptr;
}

std::shared_ptr<HostSelector> PluginService::InitHostSelector(const std::map<std::string, std::string>& conn_info) {
    HostSelectorStrategies selector_strategy = RANDOM_HOST;
    if (conn_info.contains(KEY_HOST_SELECTOR_STRATEGY)) {
        selector_strategy = HostSelector::GetHostSelectorStrategy(conn_info.at(KEY_HOST_SELECTOR_STRATEGY));
    }

    switch (selector_strategy) {
        case ROUND_ROBIN:
            return std::make_shared<RoundRobinHostSelector>();
        case HIGHEST_WEIGHT:
            return std::make_shared<HighestWeightHostSelector>();
        case RANDOM_HOST:
        case UNKNOWN_STRATEGY:
        default:
            return std::make_shared<RandomHostSelector>();
    }
}

std::string PluginService::InitClusterId(std::map<std::string, std::string>& conn_info) {
    // The cluster ID is not derived from the host. A host can be an IP address, a custom domain,
    // a custom endpoint or a proxy, so it cannot reliably identify the cluster behind it.
    // Applications connecting to more than one cluster must set a distinct CLUSTER_ID for each.
    if (const auto itr = conn_info.find(KEY_CLUSTER_ID); itr != conn_info.end() && !itr->second.empty()) {
        return itr->second;
    }
    LOG(INFO) << KEY_CLUSTER_ID << " not set, using the default cluster ID: " << DEFAULT_CLUSTER_ID;
    conn_info.insert_or_assign(KEY_CLUSTER_ID, DEFAULT_CLUSTER_ID);
    return DEFAULT_CLUSTER_ID;
}

std::shared_ptr<Dialect> PluginService::InitDialect(const std::map<std::string, std::string>& conn_info) {
    DatabaseDialectType dialect = DatabaseDialectType::UNKNOWN_DIALECT;
    if (conn_info.contains(KEY_DATABASE_DIALECT)) {
        dialect = Dialect::DatabaseDialectFromString(conn_info.at(KEY_DATABASE_DIALECT));
    }

    if (dialect == DatabaseDialectType::UNKNOWN_DIALECT) {
        // TODO - Dialect from host
        // For release, we are only supporting Aurora PostgreSQL and Aurora PostgreSQL Limitless
        const std::string host = MapUtils::GetStringValue(conn_info, KEY_SERVER, "");
        const std::string driver_upper = RDS_STR_UPPER(MapUtils::GetStringValue(conn_info, KEY_DRIVER, ""));

        static const std::vector<std::string> PG_IDENTIFIERS = {"POSTGRES", "PODBC", "PSQL"};
        static const std::vector<std::string> MYSQL_IDENTIFIERS = {"MYSQL","MYODBC"};

        for (const auto& id : PG_IDENTIFIERS) {
            if (driver_upper.find(id) != std::string::npos) {
                dialect = DatabaseDialectType::AURORA_POSTGRESQL;
                break;
            }
        }

        if (dialect == DatabaseDialectType::UNKNOWN_DIALECT) {
            for (const auto& id : MYSQL_IDENTIFIERS) {
                if (driver_upper.find(id) != std::string::npos) {
                    dialect = DatabaseDialectType::AURORA_MYSQL;
                    break;
                }
            }
        }

        if (RdsUtils::IsLimitlessDbShardGroupDns(host)) {
            dialect = DatabaseDialectType::AURORA_POSTGRESQL_LIMITLESS;
        }

        // An Aurora DB cluster group routing endpoint has no instance topology, so it gets the engine's routing
        // endpoint dialect instead of the Aurora one, which would start a topology monitor. Without an engine from the
        // driver name, the base dialect stays: it has no topology either.
        if (RdsUtils::IsClusterGroupWriterDns(host) || RdsUtils::IsClusterGroupReaderDns(host)) {
            if (dialect == DatabaseDialectType::AURORA_POSTGRESQL) {
                dialect = DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL;
            } else if (dialect == DatabaseDialectType::AURORA_MYSQL) {
                dialect = DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL;
            }
        }

        // Aurora DSQL has no topology. Detect it, from the endpoint or the auth type, before the psqlODBC
        // driver-name default (Aurora PostgreSQL) starts a topology monitor. The endpoint is the host psqlODBC connects
        // to: SERVERNAME when it's set, since it comes after SERVER in the connection string.
        const char* dsql_host_key = conn_info.contains(ALIAS_KEY_SERVER_1) ? ALIAS_KEY_SERVER_1 : KEY_SERVER;
        const std::string dsql_host = MapUtils::GetStringValue(conn_info, dsql_host_key, "");
        if (RdsUtils::IsDsqlDns(dsql_host)
            || AuthProvider::AuthTypeFromString(MapUtils::GetStringValue(conn_info, KEY_AUTH_TYPE, "")) == AuthType::DSQL)
        {
            dialect = DatabaseDialectType::AURORA_DSQL;
        }
    }

    switch (dialect) {
        case DatabaseDialectType::AURORA_POSTGRESQL:
            return std::make_shared<DialectAuroraPostgres>();
        case DatabaseDialectType::AURORA_POSTGRESQL_LIMITLESS:
            return std::make_shared<DialectAuroraPostgresLimitless>();
        case DatabaseDialectType::AURORA_MYSQL:
            return std::make_shared<DialectAuroraMySql>();
        case DatabaseDialectType::MULTI_AZ_PG:
            return std::make_shared<DialectMultiAzClusterPostgres>();
        case DatabaseDialectType::MULTI_AZ_MYSQL:
            return std::make_shared<DialectMultiAzClusterMySql>();
        case DatabaseDialectType::AURORA_DSQL:
            return std::make_shared<DialectAuroraDsql>();
        case DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_POSTGRESQL:
            return std::make_shared<DialectAuroraDbClusterGroupPostgres>();
        case DatabaseDialectType::AURORA_DB_CLUSTER_GROUP_MYSQL:
            return std::make_shared<DialectAuroraDbClusterGroupMySql>();
        default:
            return std::make_shared<Dialect>();
    }
}

void PluginService::UpdateDialect(DBC* dbc) {
    // Dialects without a topology query, such as the base dialect, have nothing to discover.
    if (this->dialect_->GetTopologyQuery().empty()) {
        return;
    }

    const DatabaseDialectType update_candidate = this->dialect_->GetUpdateCandidate();
    std::shared_ptr<Dialect> new_dialect;
    switch (update_candidate) {
        case DatabaseDialectType::MULTI_AZ_MYSQL:
            new_dialect = std::make_shared<DialectMultiAzClusterMySql>();
            break;
        case DatabaseDialectType::MULTI_AZ_PG:
            new_dialect = std::make_shared<DialectMultiAzClusterPostgres>();
            break;
        default:
            break;
    }

    if (new_dialect != nullptr && new_dialect->IsDialect(dbc, this->odbc_helper_)) {
        this->dialect_ = std::move(new_dialect);
        this->topology_util_ = std::make_shared<MultiAzTopologyUtil>(this->odbc_helper_, this->dialect_);

        if (this->host_list_provider_) {
            this->host_list_provider_->UpdateDialect(this->topology_util_, this->dialect_);
        }

        // Fetch topology directly using the main DBC
        const std::vector<HostInfo> hosts = this->topology_util_->QueryTopology(dbc, this->initial_host_, this->template_host_);
        if (!hosts.empty()) {
            this->SetHosts(hosts);
        }
   } else {
        // Fetch topology directly using the main DBC if not already cached.
        if (this->GetHosts().empty()) {
            const std::vector<HostInfo> hosts = this->topology_util_->QueryTopology(dbc, this->initial_host_, this->template_host_);
            if (!hosts.empty()) {
                this->SetHosts(hosts);
            }
        }
    }
}
