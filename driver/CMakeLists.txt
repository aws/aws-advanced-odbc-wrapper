# Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

cmake_minimum_required(VERSION 3.22 FATAL_ERROR)
project("aws-advanced-odbc-wrapper")

# Configuration ----------------------------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_SHARED_LIBRARY_PREFIX "")
list(APPEND CMAKE_BUILD_RPATH "@loader_path;$ORIGIN")
set(BUILD_ANSI OFF CACHE BOOL "Toggle to build with Ansi Wrapper")
set(BUILD_UNICODE OFF CACHE BOOL "Toggle to build with Unicode Wrapper")
set(BUILD_UNIT_TEST OFF CACHE BOOL "Toggle to build Unit Tests")
set(USE_ASAN OFF CACHE BOOL "Toggle to use Address Sanitizer")

# Sources ----------------------------------------------------------------------------------------------------
set(INC
    # Host List Providers
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/aurora_topology_util.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/cluster_topology_monitor.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/host_list_provider.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/multi_az_topology_util.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/rds_host_list_provider.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/topology_util.h

    # Host Selectors
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/highest_weight_host_selector.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/host_selector.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/random_host_selector.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/round_robin_host_selector.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/round_robin_property.h

    # Plugins
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/base_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/base_token_auth_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/default_plugin.h
    ## Aurora Initial Connection Strategy
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/aurora_initial_connection_strategy/aurora_initial_connection_strategy_plugin.h
    ## Blue Green
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/base_connect_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/reject_connect_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/substitute_connect_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/suspend_connect_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/suspend_until_node_found_connect_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/execute/base_execute_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/execute/close_connection_execute_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/execute/suspend_execute_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/base_routing.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_hasher.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_interim_status.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_monitor.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_phase.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_role.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_status_provider.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_status.h
    ## Connection Lifetime
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/connection_lifetime/connection_lifetime_plugin.h
    ## Custom Endpoint
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/custom_endpoint/custom_endpoint_monitor.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/custom_endpoint/custom_endpoint_plugin.h
    ## Failover
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/failover/failover_plugin.h
    ## Federated
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/adfs_auth_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/aws_sso_auth_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/base_saml_auth_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/browser_auth_flow.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/html_util.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/okta_auth_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/saml_util.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/sso_browser_login_util.h
    ## DSQL
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_auth_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_compatibility_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_occ_retry_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_plugin_helper.h
    ## IAM
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/iam/iam_auth_plugin.h
    ## Secrets Manager
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/secrets_manager/secrets_manager_plugin.h
    ## Limitless
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_query_helper.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_router_monitor.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_router_service.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_plugin.h
    ## RW Splitting
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/read_write_splitting/abstract_read_write_splitting_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/read_write_splitting/read_write_splitting_plugin.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/read_write_splitting/simple_read_write_splitting_plugin.h

    # Utils
    ${CMAKE_CURRENT_SOURCE_DIR}/util/attribute_validator.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/auth_provider.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/aws_sdk_helper.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/cluster_helper.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/concurrent_map.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/concurrent_stack.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/connection_lifetime_tracker.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/connection_string_helper.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/connection_string_keys.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/core_service.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/dsql_auth_provider.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/dsql_connection_lifetime.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/dsql_connection_validator.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/logger_wrapper.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/map_utils.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/monitoring/monitor_service.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/number_utils.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/occ_retry_config.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/odbc_dsn_helper.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/odbc_helper.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/plugin_chain_builder.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/plugin_service.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/rds_lib_loader.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/rds_strings.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/rds_utils.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/secure_wipe.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/sliding_cache_map.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/sql_query_analyzer.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/thread_guard.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/storage/storage_service.h
    ${CMAKE_CURRENT_SOURCE_DIR}/util/windows_headers.h

    # Dialects
    ${CMAKE_CURRENT_SOURCE_DIR}/dialect/dialect_aurora_dsql.h
    ${CMAKE_CURRENT_SOURCE_DIR}/dialect/dialect_aurora_mysql.h
    ${CMAKE_CURRENT_SOURCE_DIR}/dialect/dialect_aurora_postgres.h
    ${CMAKE_CURRENT_SOURCE_DIR}/dialect/dialect.h

    # Core
    ${CMAKE_CURRENT_SOURCE_DIR}/driver.h
    ${CMAKE_CURRENT_SOURCE_DIR}/error.h
    ${CMAKE_CURRENT_SOURCE_DIR}/host_info.h
    ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi.h
    ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_guard.h
    ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_rds_helper.h

    # Webserver
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/AddrInformation.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/HtmlResponse.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/Parser.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/Selector.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/Socket.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/SocketStream.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/SocketSupport.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/WEBServer.h
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/WEBServer_utils.h
)

set(SRC
    # Host List Providers
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/aurora_topology_util.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/cluster_topology_monitor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/multi_az_topology_util.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/rds_host_list_provider.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host_list_providers/topology_util.cpp

    # Host Selectors
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/highest_weight_host_selector.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/random_host_selector.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host_selector/round_robin_host_selector.cpp

    # Plugins
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/aurora_initial_connection_strategy/aurora_initial_connection_strategy_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/base_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/base_token_auth_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/default_plugin.cpp
    ## Blue Green
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/reject_connect_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/substitute_connect_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/suspend_connect_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/suspend_until_node_found_connect_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/execute/close_connection_execute_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/execute/suspend_execute_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/base_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/connect/base_connect_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/routing/execute/base_execute_routing.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_hasher.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_interim_status.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_monitor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_phase.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_role.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_status_provider.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/blue_green/blue_green_status.cpp
    ## Connection Lifetime
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/connection_lifetime/connection_lifetime_plugin.cpp
    ## Custom Endpoint
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/custom_endpoint/custom_endpoint_monitor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/custom_endpoint/custom_endpoint_plugin.cpp
    ## Failover
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/failover/failover_plugin.cpp
    ## Federated Auth
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/adfs_auth_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/aws_sso_auth_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/base_saml_auth_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/browser_auth_flow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/html_util.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/okta_auth_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/saml_util.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/sso_browser_login_util.cpp
    ## DSQL
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_auth_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_compatibility_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_occ_retry_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/dsql/dsql_plugin_helper.cpp
    ## IAM
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/iam/iam_auth_plugin.cpp
    ## Secrets Manager
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/secrets_manager/secrets_manager_plugin.cpp
    ## Limitless
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_query_helper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_router_monitor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_router_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/limitless/limitless_plugin.cpp
    ## RW Splitting
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/read_write_splitting/abstract_read_write_splitting_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/read_write_splitting/read_write_splitting_plugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/read_write_splitting/simple_read_write_splitting_plugin.cpp

    # Utils
    ${CMAKE_CURRENT_SOURCE_DIR}/util/attribute_validator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/auth_provider.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/aws_sdk_helper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/cache_key_util.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/cluster_helper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/connection_lifetime_tracker.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/connection_string_helper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/core_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/dsql_auth_provider.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/dsql_connection_lifetime.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/dsql_connection_validator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/logger_wrapper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/map_utils.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/number_utils.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/occ_retry_config.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/odbc_dsn_helper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/odbc_helper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/plugin_chain_builder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/plugin_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/rds_lib_loader.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/rds_utils.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/sql_query_analyzer.cpp

    # Core
    ${CMAKE_CURRENT_SOURCE_DIR}/driver.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host_info.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_common.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_rds_helper.cpp

    # Webserver
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/AddrInformation.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/Parser.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/Selector.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/Socket.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/SocketStream.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/WEBServer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin/federated/http/WEBServer_utils.cpp
)

# GUI
if(WIN32)
    list(APPEND INC
        ${CMAKE_CURRENT_SOURCE_DIR}/gui/resource.h
        ${CMAKE_CURRENT_SOURCE_DIR}/gui/odbcsetup.rc
        ${CMAKE_CURRENT_SOURCE_DIR}/gui/setup.h
    )
    list(APPEND SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/gui/setup.cpp
    )
endif()

# Configure Build Defines ------------------------------------------------------------------------------------
# WRAPPER_VERSION is defined by the repository root CMakeLists.txt. Fail loudly rather than
# baking an empty DRIVER_VERSION into the driver (reported through SQLGetInfo).
if(NOT DEFINED WRAPPER_VERSION OR WRAPPER_VERSION STREQUAL "")
    message(FATAL_ERROR "WRAPPER_VERSION is not set. Configure the build from the repository root CMakeLists.txt, which defines it.")
endif()

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/driver_version.h.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/driver_version.h
    @ONLY
)

add_compile_definitions(
    ODBCVER=0x0380
)

if(WIN32)
    add_compile_definitions(
        WIN32_LEAN_AND_MEAN # Exclude rarely-used declarations, including WinSock 1.1
        NOMINMAX            # Suppress the min()/max() macros, which break std::min/std::max
    )
endif()

# Unicode
if(BUILD_UNICODE OR NOT BUILD_ANSI)
    ## Configure
    set(COMPILE_FILE_NAME_UNICODE ${PROJECT_NAME}-w)
    set(COMPILE_FILE_NAME ${COMPILE_FILE_NAME_UNICODE})
    message("Building for Unicode as: ${COMPILE_FILE_NAME_UNICODE}")
    list(APPEND COMPILE_DEFINITIONS_UNICODE
        UNICODE
        _UNICODE
    )
    set(CHAR_ENCODING "W")
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/driver.def.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/driver${CHAR_ENCODING}.def
        @ONLY
    )

    ## Build
    add_library(${COMPILE_FILE_NAME_UNICODE} SHARED
        ${INC}
        ${SRC}
        ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_unicode.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/driver${CHAR_ENCODING}.def
    )
    target_compile_definitions(${COMPILE_FILE_NAME_UNICODE} PRIVATE
        ${COMPILE_DEFINITIONS_UNICODE}
    )
    if(BUILD_UNIT_TEST) # Static Library for Unit Tests
        add_library(${COMPILE_FILE_NAME_UNICODE}-static STATIC
            ${INC}
            ${SRC}
            ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_unicode.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/driver${CHAR_ENCODING}.def
        )
        target_compile_definitions(${COMPILE_FILE_NAME_UNICODE}-static PRIVATE
            ${COMPILE_DEFINITIONS_UNICODE}
        )
    endif()
endif()

# Ansi
if(BUILD_ANSI OR NOT BUILD_UNICODE)
    ## Configure
    set(COMPILE_FILE_NAME_ANSI ${PROJECT_NAME}-a)
    set(COMPILE_FILE_NAME ${COMPILE_FILE_NAME_ANSI})
    message("Building for Ansi as: ${COMPILE_FILE_NAME_ANSI}")
    list(APPEND COMPILE_DEFINITIONS_ANSI
        SQL_NOUNICODEMAP
    )
    set(CHAR_ENCODING "")
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/driver.def.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/driver${CHAR_ENCODING}.def
        @ONLY
    )

    ## Build
    add_library(${COMPILE_FILE_NAME_ANSI} SHARED
        ${INC}
        ${SRC}
        ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_ansi.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/driver${CHAR_ENCODING}.def
    )
    target_compile_definitions(${COMPILE_FILE_NAME_ANSI} PRIVATE
        ${COMPILE_DEFINITIONS_ANSI}
    )
    if(BUILD_UNIT_TEST) # Static Library for Unit Tests
        add_library(${COMPILE_FILE_NAME_ANSI}-static STATIC
            ${INC}
            ${SRC}
            ${CMAKE_CURRENT_SOURCE_DIR}/odbcapi_ansi.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/driver${CHAR_ENCODING}.def
        )
        target_compile_definitions(${COMPILE_FILE_NAME_ANSI}-static PRIVATE
            ${COMPILE_DEFINITIONS_ANSI}
        )
    endif()
endif()

if(USE_ASAN)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")

    if(WIN32)
        add_compile_definitions(_DISABLE_STRING_ANNOTATION=1)
        add_compile_definitions(_DISABLE_VECTOR_ANNOTATION=1)
    endif()
endif()

# Link External Library ------------------------------------------------------------------------------------------
list(APPEND SERVICE_LIST rds secretsmanager sts sso sso-oidc)
if(MSVC)
    set(OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_BUILD_TYPE})
else()
    set(OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR})
endif()
message("Copying Libraries to: ${OUTPUT_DIR}")

message("Linking External Libraries: [${EXTERNAL_LIBRARIES}]")
foreach(target ${COMPILE_FILE_NAME_UNICODE} ${COMPILE_FILE_NAME_ANSI})
    # Link External Dependencies ---------------------------------------------------------------------------------
    target_link_libraries(${target} PRIVATE ${EXTERNAL_LIBRARIES})

    # Static library to run unit tests against -------------------------------------------------------------------
    if(BUILD_UNIT_TEST)
        target_link_libraries(${target}-static PRIVATE ${EXTERNAL_LIBRARIES})
    endif()
endforeach()

# Copy External Dependencies -------------------------------------------------------------------------------------
if(MSVC)
    list(APPEND SERVICE_LIST rds secretsmanager sts sso sso-oidc)
    AWSSDK_CPY_DYN_LIBS(SERVICE_LIST "" ${OUTPUT_DIR})
else()
    set(CMAKE_BUILD_WITH_INSTALL_RPATH true)
    set(CMAKE_INSTALL_RPATH "$ORIGIN/")
    foreach(dynlib IN LISTS AWS_DYN_LIBS)
        message("Working on: ${dynlib}")
        unset(LIB_PATH CACHE)
        find_library(LIB_PATH "aws-cpp-sdk-${dynlib}" "${AWSSDK_LIB_DIR}/${CONFIG}" NO_DEFAULT_PATH)
        if (NOT LIB_PATH)
            find_library(LIB_PATH "${dynlib}" "${AWSSDK_LIB_DIR}/${CONFIG}" NO_DEFAULT_PATH)
            if (NOT LIB_PATH)
                message(FATAL_ERROR "Couldn't find library aws-cpp-sdk-${dynlib} or ${dynlib}")
            endif()
        endif()
        file(COPY ${LIB_PATH} DESTINATION ${OUTPUT_DIR} FOLLOW_SYMLINK_CHAIN)
        message("Copied: ${LIB_PATH} to ${OUTPUT_DIR}")
    endforeach()
endif()
