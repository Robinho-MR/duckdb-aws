#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

//! The `aws.s3tables.bucket` external-resource type: an S3 Tables table bucket,
//! which is the one level of S3 Tables that maps one-to-one onto an attachable
//! DuckDB catalog.
struct S3TablesResource {
  static void Register(Extension &extension, Factory &factory);
};

} // namespace duckdb_aws
