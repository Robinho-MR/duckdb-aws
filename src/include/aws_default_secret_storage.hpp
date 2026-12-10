#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

//! Holds the secrets the default AWS credential chain resolves to, the way the
//! AWS CLI finds credentials without configuration: one of type 'aws' for the
//! AWS identity (RDS, Redshift) and one of type 's3' for S3 paths. They are
//! listed with provider 'lazy' until the first lookup resolves the chain, to
//! 'credential_chain' or to 'none' when it finds no credentials. The tie-break
//! offset makes any explicit secret that matches a path win over them.
class AwsDefaultSecretStorage {
public:
  static constexpr const char *STORAGE_NAME = "aws_default";
  static constexpr const char *AWS_SECRET_NAME = "__aws_default";
  static constexpr const char *S3_SECRET_NAME = "__aws_default_s3";
  static constexpr int64_t TIE_BREAK_OFFSET = 1000000000000LL;

  static void Register(Extension &extension, Factory &factory);
  //! The default AWS identity, resolving the credential chain if needed;
  //! nothing when it is switched off
  static std::optional<Secret> GetDefaultAwsSecret(const Context &context);
  static bool IsDefaultSecret(const Secret &secret);
};

} // namespace duckdb_aws
