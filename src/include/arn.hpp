#pragma once

#include <string>

namespace duckdb_aws {

//! arn:<partition>:<service>:<region>:<account>:<resource>
struct ParsedArn {
  std::string raw;
  std::string partition;
  std::string service;
  std::string region;
  std::string account_id;
  //! Everything after the 5th ':', may itself contain ':' or '/'
  std::string resource;

  //! Whether a path is spelled as an ARN (so that a backend reads region,
  //! account and resource from it)
  static bool IsArn(const std::string &path);
  //! Parse an ARN, lowercasing the service; throws when the shape is not an
  //! ARN. Sections after the service may be left out and are then empty
  static ParsedArn Parse(const std::string &arn);
};

} // namespace duckdb_aws
