#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

//! Table functions over the S3 Tables control plane: the three listing levels
//! (table buckets / namespaces / tables) plus the lifecycle calls a
//! DuckDB-managed table bucket needs (create and delete, with an explicit
//! cascade option).
struct S3TablesFunctions {
  static void Register(Extension &extension, Factory &factory);
};

} // namespace duckdb_aws
