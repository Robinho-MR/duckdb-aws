cmake_minimum_required(VERSION 3.5...3.29)

# Set extension name here
set(TARGET_NAME aws)

project(${TARGET_NAME})
include_directories(src/include)
include_directories(${DUCKDB_MODULE_BASE_DIR}/tools/cpp)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)

# Capture the duckdb-aws extension's git short SHA at build time. Surfaced at
# runtime as the `created-by-version` auto-tag on every stack the
# cloudformation_* functions create.
execute_process(
  COMMAND git rev-parse --short HEAD
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  OUTPUT_VARIABLE DUCKDB_AWS_GIT_SHA
  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT DUCKDB_AWS_GIT_SHA)
  set(DUCKDB_AWS_GIT_SHA "unknown")
endif()
add_compile_definitions(DUCKDB_AWS_GIT_SHA="${DUCKDB_AWS_GIT_SHA}")

set(EXTENSION_SOURCES
    src/arn.cpp
    src/arn_storage.cpp
    src/aws_default_secret_storage.cpp
    src/aws_extension.cpp
    src/aws_http_client.cpp
    src/aws_secret.cpp
    src/cloudformation_functions.cpp
    src/create_aws_legacy_function_stubs.cpp
    src/rds/rds_utils.cpp
    src/rds/rds_storage.cpp
    src/cloudformation_stack_resource.cpp
    src/s3tables_functions.cpp
    src/s3_metadata_functions.cpp
    src/s3tables_resource.cpp
    src/system_tables_functions.cpp
    src/system_tables_resource.cpp
    src/redshift/redshift_utils.cpp
    src/redshift/redshift_serverless_utils.cpp
    src/redshift/redshift_storage.cpp
    src/s3_functions.cpp
    src/s3_resource.cpp
    src/utils/host_extension.cpp
    src/utils/utils.cpp)

# On wasm the loadable target is an archive and DuckDB produces the side module
# in a separate emcc step that links only what this variable names;
# target_link_libraries below does not reach it. Without the SDK archives the
# module imports every out-of-line Aws:: symbol from the host and fails to load.
if(EMSCRIPTEN)
  set(DUCKDB_EXTENSION_AWS_LINKED_LIBS
      "../../vcpkg_installed/${VCPKG_TARGET_TRIPLET}/lib/lib*.a")
endif()

# Weirdly we need to manually do this; otherwise, linking against
# ${AWSSDK_LINK_LIBRARIES} fails for some reason
find_package(ZLIB REQUIRED)
find_package(
  AWSSDK REQUIRED
  COMPONENTS core
             sso
             sts
             identity-management
             rds
             redshift
             redshift-serverless
             cloudformation
             s3tables
             s3)

# The extension is written against the stable C++ API, so it only has a loadable flavor
build_loadable_extension_capi_unstable(${TARGET_NAME} "" ${EXTENSION_SOURCES})
target_include_directories(${TARGET_NAME}_loadable_extension
                           PRIVATE $<BUILD_INTERFACE:${AWSSDK_INCLUDE_DIRS}>)
target_link_libraries(${TARGET_NAME}_loadable_extension duckdb_cpp_api_loadable
                      ${AWSSDK_LINK_LIBRARIES})
target_compile_definitions(${TARGET_NAME}_loadable_extension
                           PRIVATE DUCKDB_CPP_API_LOADABLE)
