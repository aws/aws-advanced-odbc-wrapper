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

#include "rds_utils.h"

#include "windows_headers.h"

#include <regex>
#include <string>

#include "rds_strings.h"

namespace {
    const std::regex AURORA_DNS_PATTERN(
        R"#((.+)\.(proxy-|cluster-|cluster-ro-|cluster-custom-|shardgrp-)?([a-zA-Z0-9]+\.([a-zA-Z0-9\-]+)\.rds\.amazonaws\.com))#",
        std::regex_constants::icase);
    const std::regex AURORA_PROXY_DNS_PATTERN(R"#((.+)\.(proxy-)+([a-zA-Z0-9]+\.[a-zA-Z0-9\-]+\.rds\.amazonaws\.com))#", std::regex_constants::icase);
    const std::regex AURORA_CLUSTER_PATTERN(R"#((.+)\.(cluster-|cluster-ro-)+([a-zA-Z0-9]+\.[a-zA-Z0-9\-]+\.rds\.amazonaws\.com))#",
                                            std::regex_constants::icase);
    const std::regex AURORA_WRITER_CLUSTER_PATTERN(R"#((.+)\.(cluster-)+([a-zA-Z0-9]+\.[a-zA-Z0-9\-]+\.rds\.amazonaws\.com))#",
                                                   std::regex_constants::icase);
    const std::regex AURORA_READER_CLUSTER_PATTERN(R"#((.+)\.(cluster-ro-)+([a-zA-Z0-9]+\.[a-zA-Z0-9\-]+\.rds\.amazonaws\.com))#",
                                                   std::regex_constants::icase);
    const std::regex AURORA_CUSTOM_CLUSTER_PATTERN(R"#((.+)\.(cluster-custom-)+([a-zA-Z0-9]+\.[a-zA-Z0-9\-]+\.rds\.amazonaws\.com))#",
                                                   std::regex_constants::icase);
    const std::regex AURORA_CLUSTER_GROUP_DNS_PATTERN(
        R"#((.+)\.(rw-|ro-)([a-zA-Z0-9]+\.db-cluster-group\.([a-zA-Z0-9\-]+)\.rds\.amazonaws\.com))#",
        std::regex_constants::icase);
    const std::regex AURORA_CLUSTER_GROUP_WRITER_PATTERN(
        R"#((.+)\.(rw-)([a-zA-Z0-9]+\.db-cluster-group\.([a-zA-Z0-9\-]+)\.rds\.amazonaws\.com))#",
        std::regex_constants::icase);
    const std::regex AURORA_CLUSTER_GROUP_READER_PATTERN(
        R"#((.+)\.(ro-)([a-zA-Z0-9]+\.db-cluster-group\.([a-zA-Z0-9\-]+)\.rds\.amazonaws\.com))#",
        std::regex_constants::icase);
    const std::regex AURORA_DATA_GROUP_DNS_PATTERN(
        R"#((.+)\.(ro-)?([a-zA-Z0-9]+\.data-group\.([a-zA-Z0-9\-]+)\.rds\.amazonaws\.com))#",
        std::regex_constants::icase);
    const std::regex AURORA_LIMITLESS_CLUSTER_PATTERN(R"#((.+)\.(shardgrp-)+([a-zA-Z0-9]+\.[a-zA-Z0-9\-]+\.rds\.(amazonaws\.com|amazonaws\.com\.cn\.?|sc2s\.sgov\.gov\.?|c2s\.ic\.gov\.?)))#",
                                                   std::regex_constants::icase);
    const std::regex AURORA_CHINA_DNS_PATTERN(
        R"#((.+)\.(proxy-|cluster-|cluster-ro-|cluster-custom-|shardgrp-)?([a-zA-Z0-9]+\.(rds\.[a-zA-Z0-9\-]+|[a-zA-Z0-9\-]+\.rds)\.amazonaws\.com\.cn))#",
        std::regex_constants::icase);
    const std::regex AURORA_CHINA_PROXY_DNS_PATTERN(
        R"#((.+)\.(proxy-)+([a-zA-Z0-9]+\.(rds\.[a-zA-Z0-9\-]+|[a-zA-Z0-9\-]+\.rds)\.amazonaws\.com\.cn))#", std::regex_constants::icase);
    const std::regex AURORA_CHINA_CLUSTER_PATTERN(
        R"#((.+)\.(cluster-|cluster-ro-)+([a-zA-Z0-9]+\.(rds\.[a-zA-Z0-9\-]+|[a-zA-Z0-9\-]+\.rds)\.amazonaws\.com\.cn))#",
        std::regex_constants::icase);
    const std::regex AURORA_CHINA_WRITER_CLUSTER_PATTERN(
        R"#((.+)\.(cluster-)+([a-zA-Z0-9]+\.(rds\.[a-zA-Z0-9\-]+|[a-zA-Z0-9\-]+\.rds)\.amazonaws\.com\.cn))#", std::regex_constants::icase);
    const std::regex AURORA_CHINA_READER_CLUSTER_PATTERN(
        R"#((.+)\.(cluster-ro-)+([a-zA-Z0-9]+\.(rds\.[a-zA-Z0-9\-]+|[a-zA-Z0-9\-]+\.rds)\.amazonaws\.com\.cn))#", std::regex_constants::icase);
    const std::regex AURORA_CHINA_CUSTOM_CLUSTER_PATTERN(
        R"#((.+)\.(cluster-custom-)+([a-zA-Z0-9]+\.(rds\.[a-zA-Z0-9\-]+|[a-zA-Z0-9\-]+\.rds)\.amazonaws\.com\.cn))#", std::regex_constants::icase);
    const std::regex IPV4_PATTERN(
        R"#(^(([1-9]|[1-9][0-9]|1[0-9]{2}|2[0-4][0-9]|25[0-5])\.){1}(([0-9]|[1-9][0-9]|1[0-9]{2}|2[0-4][0-9]|25[0-5])\.){2}([0-9]|[1-9][0-9]|1[0-9]{2}|2[0-4][0-9]|25[0-5])$)#");
    const std::regex IPV6_PATTERN(R"#(^[0-9a-fA-F]{1,4}(:[0-9a-fA-F]{1,4}){7}$)#");
    const std::regex IPV6_COMPRESSED_PATTERN(R"#(^(([0-9A-Fa-f]{1,4}(:[0-9A-Fa-f]{1,4}){0,5})?)::(([0-9A-Fa-f]{1,4}(:[0-9A-Fa-f]{1,4}){0,5})?)$)#");

    const std::regex BG_GREEN_HOST_PATTERN(R"#(.*(-green-[0-9a-z]{6})\..*)#", std::regex_constants::icase);
    const std::regex BG_GREEN_HOSTID_PATTERN(R"#((.*)-green-[0-9a-z]{6})#", std::regex_constants::icase);
    const std::regex BG_OLD_HOST_PATTERN(R"#(.*(-old1)\..*)#", std::regex_constants::icase);

    // <cluster-id>.dsql[-suffix].<region>.on.aws, the same pattern the Aurora DSQL connectors use.
    const std::regex DSQL_DNS_PATTERN(R"#(\.dsql[^.]*\.([^.]+)\.on\.aws$)#", std::regex_constants::icase);
} // anonymous namespace

bool RdsUtils::IsDnsPatternValid(const std::string& host) {
    return ( host.find('?') != std::string::npos);
}

bool RdsUtils::IsRdsDns(const std::string& host) {
    return std::regex_match(host, AURORA_CLUSTER_GROUP_DNS_PATTERN)
        || std::regex_match(host, AURORA_DATA_GROUP_DNS_PATTERN)
        || std::regex_match(host, AURORA_DNS_PATTERN)
        || std::regex_match(host, AURORA_CHINA_DNS_PATTERN);
}

bool RdsUtils::IsRdsInstance(const std::string& host) {
    return !IsRdsClusterDns(host) && !IsClusterGroupWriterDns(host) && !IsClusterGroupReaderDns(host)
        && !IsDataGroupWriterDns(host) && !IsDataGroupReaderDns(host) && IsRdsDns(host);
}

bool RdsUtils::IsRdsClusterDns(const std::string& host) {
    return std::regex_match(host, AURORA_CLUSTER_PATTERN) || std::regex_match(host, AURORA_CHINA_CLUSTER_PATTERN);
}

bool RdsUtils::IsRdsProxyDns(const std::string& host) {
    return std::regex_match(host, AURORA_PROXY_DNS_PATTERN) || std::regex_match(host, AURORA_CHINA_PROXY_DNS_PATTERN);
}

bool RdsUtils::IsRdsWriterClusterDns(const std::string& host) {
    return std::regex_match(host, AURORA_WRITER_CLUSTER_PATTERN) || std::regex_match(host, AURORA_CHINA_WRITER_CLUSTER_PATTERN);
}

bool RdsUtils::IsRdsReaderClusterDns(const std::string& host) {
    return std::regex_match(host, AURORA_READER_CLUSTER_PATTERN) || std::regex_match(host, AURORA_CHINA_READER_CLUSTER_PATTERN);
}

bool RdsUtils::IsRdsCustomClusterDns(const std::string& host) {
    return std::regex_match(host, AURORA_CUSTOM_CLUSTER_PATTERN) || std::regex_match(host, AURORA_CHINA_CUSTOM_CLUSTER_PATTERN);
}

bool RdsUtils::IsLimitlessDbShardGroupDns(const std::string& host) {
    return std::regex_match(host, AURORA_LIMITLESS_CLUSTER_PATTERN);
}

bool RdsUtils::IsDsqlDns(const std::string& host) {
    return std::regex_search(host, DSQL_DNS_PATTERN);
}

bool RdsUtils::IsClusterGroupWriterDns(const std::string& host) {
    return std::regex_match(host, AURORA_CLUSTER_GROUP_WRITER_PATTERN);
}

bool RdsUtils::IsClusterGroupReaderDns(const std::string& host) {
    return std::regex_match(host, AURORA_CLUSTER_GROUP_READER_PATTERN);
}

bool RdsUtils::IsDataGroupWriterDns(const std::string& host) {
    std::smatch m;
    return std::regex_match(host, m, AURORA_DATA_GROUP_DNS_PATTERN) && m.str(2).empty();
}

bool RdsUtils::IsDataGroupReaderDns(const std::string& host) {
    std::smatch m;
    return std::regex_match(host, m, AURORA_DATA_GROUP_DNS_PATTERN) && !m.str(2).empty();
}

bool RdsUtils::IsNotOldInstance(const std::string& host) {
    return host.empty() || !std::regex_match(host, BG_OLD_HOST_PATTERN);
}

std::string RdsUtils::RemoveGreenInstancePrefix(const std::string& host) {
    if (host.empty()) {
        return host;
    }
    std::smatch match;
    if (!std::regex_match(host, match, BG_GREEN_HOST_PATTERN)) {
        std::smatch host_id_match;
        if (!std::regex_match(host, host_id_match, BG_GREEN_HOSTID_PATTERN)) {
            return host;
        }
        return host_id_match.size() > 1 ? host_id_match[1].str() : host;
    }
    const std::string prefix = match.size() > 1 ? match[1].str() : "";
    std::string converted_host = host;
    if (!prefix.empty()) {
        const std::string search = prefix + ".";
        const size_t begin_idx = host.find(search);
        if (begin_idx != std::string::npos) {
            converted_host = converted_host.replace(begin_idx, search.length(), ".");
        }
    }
    return converted_host;
}

std::string RdsUtils::GetRdsClusterHostUrl(const std::string& host) {
    const auto f = [&host](const std::regex& pattern) {
        std::smatch m;
        if (std::regex_search(host, m, pattern) && m.size() > 1) {
            const std::string gr1 = m.size() > 1 ? m.str(1) : std::string("");
            const std::string gr2 = m.size() > 2 ? m.str(2) : std::string("");
            const std::string gr3 = m.size() > 3 ? m.str(3) : std::string("");
            if (!gr1.empty() && !gr3.empty() &&
                (STR_ICMP(gr2.c_str(), "cluster-") == 0 || STR_ICMP(gr2.c_str(), "cluster-ro-") == 0)) {
                std::string result;
                result.assign(gr1);
                result.append(".cluster-");
                result.append(gr3);

                return result;
            }
        }
        return std::string();
    };

    auto result = f(AURORA_CLUSTER_PATTERN);
    if (!result.empty()) {
        return result;
    }

    return f(AURORA_CHINA_CLUSTER_PATTERN);
}

std::string RdsUtils::GetRdsClusterId(const std::string& host) {
    const auto f = [&host](const std::regex& pattern) {
        std::smatch m;
        if (std::regex_search(host, m, pattern) && m.size() > 1 && !m.str(2).empty()) {
            return m.str(1);
        }
        return std::string();
    };

    auto result = f(AURORA_CLUSTER_GROUP_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    std::smatch data_group_match;
    if (std::regex_match(host, data_group_match, AURORA_DATA_GROUP_DNS_PATTERN)) {
        return data_group_match.str(1);
    }

    result = f(AURORA_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    return f(AURORA_CHINA_DNS_PATTERN);
}

std::string RdsUtils::GetRdsInstanceId(const std::string& host) {
    const auto f = [&host](const std::regex& pattern) {
        std::smatch m;
        if (std::regex_search(host, m, pattern) && m.size() > 1 && m.str(2).empty()) {
            return m.str(1);
        }
        return std::string();
    };

    auto result = f(AURORA_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    return f(AURORA_CHINA_DNS_PATTERN);
}

std::string RdsUtils::GetRdsInstanceHostPattern(const std::string& host) {
    const auto f = [&host](const std::regex& pattern) {
        std::smatch m;
        if (std::regex_search(host, m, pattern) && m.size() > 4 && !m.str(3).empty()) {
            std::string result("?.");
            result.append(m.str(3));

            return result;
        }
        return std::string();
    };

    auto result = f(AURORA_CLUSTER_GROUP_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    result = f(AURORA_DATA_GROUP_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    result = f(AURORA_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    return f(AURORA_CHINA_DNS_PATTERN);
}

std::string RdsUtils::GetRdsRegion(const std::string& host) {
    const auto f = [&host](const std::regex& pattern) {
        std::smatch m;
        if (std::regex_search(host, m, pattern) && m.size() > 4 && !m.str(4).empty()) {
            return m.str(4);
        }
        return std::string();
    };

    auto result = f(AURORA_CLUSTER_GROUP_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    result = f(AURORA_DATA_GROUP_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    result = f(AURORA_DNS_PATTERN);
    if (!result.empty()) {
        return result;
    }

    return f(AURORA_CHINA_DNS_PATTERN);
}

bool RdsUtils::IsIpv4(const std::string& host) {
    return std::regex_match(host, IPV4_PATTERN);
}

bool RdsUtils::IsIpv6(const std::string& host) {
    return std::regex_match(host, IPV6_PATTERN) || std::regex_match(host, IPV6_COMPRESSED_PATTERN);
}

std::string RdsUtils::GetDsqlRegion(const std::string& host) {
    std::smatch m;
    if (!std::regex_search(host, m, DSQL_DNS_PATTERN)) {
        return "";
    }
    // SigV4 region names are lowercase; a token signed for "US-EAST-1" never authenticates.
    return AsciiLower(m.str(1));
}
