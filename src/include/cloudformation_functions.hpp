#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

struct CloudFormationFunctions {
  //! Register the generic CloudFormation table functions (cloudformation_*).
  static void Register(Extension &extension, Factory &factory);
};

} // namespace duckdb_aws
