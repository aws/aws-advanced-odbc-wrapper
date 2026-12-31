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
project("unit-test")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(USE_ASAN OFF CACHE BOOL "Toggle to use Address Sanitizer")

# Sources ----------------------------------------------------------------------------------------------------
set(TEST_UTILITIES
    ${CMAKE_CURRENT_SOURCE_DIR}/../common/connection_string_builder.h
    ${CMAKE_CURRENT_SOURCE_DIR}/auth_mock_objects.h
    ${CMAKE_CURRENT_SOURCE_DIR}/common_mock_objects.h
    ${CMAKE_CURRENT_SOURCE_DIR}/custom_endpoint_mocks.h
    ${CMAKE_CURRENT_SOURCE_DIR}/failover_mock_objects.h
    ${CMAKE_CURRENT_SOURCE_DIR}/limitless_mock_objects.h
    ${CMAKE_CURRENT_SOURCE_DIR}/rw_splitting_mock_objects.h
    ${CMAKE_CURRENT_SOURCE_DIR}/scoped_env_vars.h
)

set(TEST_SUITE
    ${CMAKE_CURRENT_SOURCE_DIR}/adfs_auth_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/adfs_saml_util_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/attribute_validator_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/aurora_initial_connection_strategy_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/auth_provider_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/aws_sso_auth_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/base_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/blue_green_status_provider_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/browser_auth_flow_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cluster_topology_monitor_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/concurrent_map_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/concurrent_stack_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/connection_string_helper_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/core_service_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/custom_endpoint_monitor_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/custom_endpoint_monitor_delay_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/custom_endpoint_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/default_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/disconnect_free_stmt_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dsql_auth_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dsql_auth_provider_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dsql_compatibility_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dsql_connection_validator_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dsql_occ_retry_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/exception_guard_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/failover_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/full_service_container_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/highest_weight_host_selector_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/iam_auth_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/map_utils_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/null_wrapped_handle_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/number_utils_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/odbc_helper_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/okta_auth_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/okta_saml_util_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/plugin_service_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/put_data_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/random_host_selector_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/read_write_splitting_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rds_lib_loader_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rds_utils_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rds_strings_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/round_robin_host_selector_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/secrets_manager_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/secure_wipe_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/simple_read_write_splitting_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/sliding_cache_map_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/sql_query_analyzer_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/sso_browser_login_util_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/substitute_connect_routing_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/transaction_tracking_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/topology_util_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/utf_conversion_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/error_handling_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/html_util_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/limitless_plugin_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/limitless_router_service_test.cpp
)

set(TEST_RUNNER
    ${CMAKE_CURRENT_SOURCE_DIR}/../common/test_runner.cpp
)

# Configure Build Defines ------------------------------------------------------------------------------------
if(BUILD_UNICODE)
    set(WRAPPER_NAME "aws-advanced-odbc-wrapper-w")
else()
    set(WRAPPER_NAME "aws-advanced-odbc-wrapper-a")
endif()

# Fetch External Libraries ----------------------------------------------------------------------------------
include(FetchContent)
# -- Google Test --
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.zip
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
list(APPEND EXTERNAL_LIBRARIES gtest_main)
list(APPEND EXTERNAL_LIBRARIES gmock_main)

# -- AWS SDK --
if(UNIX)
    message("Unix - Adding ZLIB explicitly for AWS SDK")
    find_package(ZLIB REQUIRED)
endif()

# Path to built AWS SDK
set(AWS_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../aws_sdk/install")
list(APPEND CMAKE_PREFIX_PATH ${AWS_SDK_DIR})

find_package(AWSSDK REQUIRED COMPONENTS core rds secretsmanager sts sso sso-oidc)
list(APPEND EXTERNAL_LIBRARIES ${AWSSDK_LINK_LIBRARIES})

# -- ODBC --
if(APPLE)
    # Use UnixODBC instead of iODBC
    set(ODBC_INCLUDE_DIR /opt/homebrew/opt/unixodbc/include)
endif()

find_package(ODBC REQUIRED)
list(APPEND EXTERNAL_LIBRARIES ODBC::ODBC)

if(USE_ASAN)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")

    if(WIN32)
        add_compile_definitions(_DISABLE_STRING_ANNOTATION=1)
        add_compile_definitions(_DISABLE_VECTOR_ANNOTATION=1)
    endif()
endif()

# Build Executable ------------------------------------------------------------------------------------------
if(WIN32)
    add_compile_definitions(${PROJECT_NAME} PRIVATE
        WIN32_LEAN_AND_MEAN # Exclude rarely-used declarations, including WinSock 1.1
        NOMINMAX            # Suppress the min()/max() macros, which break std::min/std::max
    )
endif()

if(BUILD_UNICODE)
    add_compile_definitions(${COMPILE_FILE_NAME} PRIVATE
        UNICODE
        _UNICODE
    )
else()
    add_compile_definitions(${COMPILE_FILE_NAME} PRIVATE
        SQL_NOUNICODEMAP
    )
endif()

enable_testing()
add_executable(
    ${PROJECT_NAME}

    ${TEST_UTILITIES}
    ${TEST_SUITE}
    ${TEST_RUNNER}
)
include(GoogleTest)

# Link ------------------------------------------------------------------------------------------------------
target_include_directories(
    ${PROJECT_NAME}
    PRIVATE

    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../common
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    ${WRAPPER_NAME}-static
    ${EXTERNAL_LIBRARIES}
)

# Path to the committed AWS config fixture read by tests in auth_provider_test.cpp.
target_compile_definitions(${PROJECT_NAME} PRIVATE
    AWS_PROFILE_TEST_RESOURCES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources"
)

gtest_discover_tests(${PROJECT_NAME})

# Copy External Dependencies -------------------------------------------------------------------------------------
if(MSVC)
    set(OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_BUILD_TYPE})
else()
    set(OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR})
endif()
message("Copying Libraries to: ${OUTPUT_DIR}")

list(APPEND SERVICE_LIST rds secretsmanager sts sso sso-oidc)
AWSSDK_CPY_DYN_LIBS(SERVICE_LIST "" ${OUTPUT_DIR})
