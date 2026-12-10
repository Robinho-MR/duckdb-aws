#pragma once

#include "aws_cpp_util.hpp"

namespace duckdb_aws {

//! The options of a CREATE SECRET statement of an AWS provider, by lower-case
//! name, or the ones the default secret storage makes up for its own
//! resolution.
struct AwsSecretInput {
  string type;
  string provider;
  vector<string> scope;
  vector<std::pair<string, Value>> options;

  //! The option of the name, matched case-insensitively, or null when it was
  //! not passed
  const Value *Find(const string &name) const;
  //! An option as a string, or "" when it was not passed
  string GetString(const string &name) const;
};

//! Fills the secret of the credential_chain provider: its scope and keys. The
//! secret's type, provider and name are set.
void FillAWSSecretFromCredentialChain(Context &context,
                                      const AwsSecretInput &input,
                                      Secret &result);
//! Gives a secret of the type the default scope of the type, or `scope` when
//! given, and the keys every AWS secret has redacted; it holds no credentials
void FillAWSSecretWithoutCredentials(Secret &result,
                                     const vector<string> &scope);

struct CreateAwsSecretFunctions {
public:
  //! Register all secret functions
  static void Register(Extension &extension, Factory &factory);

  //! Detects the CA certificate file once per process
  static void InitializeCurlCertificates(Context &context);
};

} // namespace duckdb_aws
