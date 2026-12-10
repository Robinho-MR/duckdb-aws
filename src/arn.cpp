#include "arn.hpp"

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

bool ParsedArn::IsArn(const std::string &path) {
  return CIStartsWith(path, "arn:");
}

ParsedArn ParsedArn::Parse(const std::string &arn) {
  // Sections after the service may be left out; the resource keeps its own ':'.
  //! NOTE: we can't use Split because it doesn't keep empty items
  std::string fields[6];
  idx_t field = 0;
  idx_t start = 0;
  for (idx_t i = 0; i < arn.size() && field < 5; i++) {
    if (arn[i] == ':') {
      fields[field++] = arn.substr(start, i - start);
      start = i + 1;
    }
  }
  fields[field] = arn.substr(start);
  if (field < 2 || fields[0] != "arn") {
    throw InvalidInputException(Format(
        "Expected an AWS ARN of the form "
        "'arn:<partition>:<service>:<region>:<account>:<resource>', got '%s'",
        arn));
  }

  ParsedArn result;
  result.raw = arn;
  result.partition = fields[1];
  if (result.partition.empty()) {
    throw InvalidInputException(
        Format("Invalid PARTITION Section of ARN: '%s'", result.partition));
  }
  // All valid service identifiers are lowercase,
  // let's be helpful and lowercase instead of throwing an error for
  // non-lowercase service components.
  result.service = Lower(fields[2]);
  result.region = fields[3];
  result.account_id = fields[4];
  result.resource = fields[5];
  return result;
}

} // namespace duckdb_aws
