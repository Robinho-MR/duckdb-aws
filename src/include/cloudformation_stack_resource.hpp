#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

//! Registers the `aws.cloudformation.stack` external resource type and its
//! native create/status/destroy/list/ resolve callbacks (thin adapters over the
//! generic cloudformation_* table functions). Called from the aws extension's
//! Load so that `LOAD aws;` makes the type available with no user-authored SQL.
struct CloudFormationStackResource {
  static void Register(Extension &extension, Factory &factory);
};

} // namespace duckdb_aws
