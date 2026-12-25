#pragma once

// Registration of the aws_sdk_call SQL surface (the aws_sdk_models library's functions and the
// aws_sdk_models_source setting) on the stable C++ API. Stable-API world only.

#include "duckdb_cpp.hpp"

namespace duckdb_aws {

//! aws_sdk_call, its companions and the aws_sdk_models_source setting.
void RegisterAwsSdkCallFunctions(duckdb::cxx::Extension &extension, duckdb::cxx::Context &context);
//! The fixed test suites; a no-op unless built with AWS_SDK_CALL_TEST_FUNCTIONS.
void RegisterAwsSdkCallTestFunctions(duckdb::cxx::Extension &extension, duckdb::cxx::Context &context);

} // namespace duckdb_aws
