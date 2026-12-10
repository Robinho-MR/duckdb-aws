#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

struct ArnStorage {
  //! Register the 'arn' database type, dispatching `ATTACH 'arn:aws:...'`
  //! to the database type serving the ARN's service.
  static void RegisterStorageExtension(Extension &extension, Context &context);
};

} // namespace duckdb_aws
