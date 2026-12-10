#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

//! The `aws.system-table` external-resource type: one AWS system table, a table
//! in an `aws-*` table bucket, named by its path (`aws-catalog/glue/tables`),
//! handled by its table ARN, attached as its bucket with the namespace as the
//! default schema.
struct SystemTablesResource {
  static void Register(Extension &extension, Factory &factory);
};

} // namespace duckdb_aws
