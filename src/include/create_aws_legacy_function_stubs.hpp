#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

struct CreateAwsLegacyFunctionStubs {
  static void Register(Extension &extension, Factory &factory);
};

} // namespace duckdb_aws
