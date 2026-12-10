#include "create_aws_legacy_function_stubs.hpp"

namespace duckdb_aws {

namespace {

static constexpr const char *REMOVED_MESSAGE =
    "load_aws_credentials is no longer supported. Configure AWS credentials "
    "with "
    "`CREATE SECRET cfg (TYPE S3, PROVIDER credential_chain)`. "
    "To use a named profile, add `CHAIN 'config', PROFILE 'profile_name'`. "
    "See https://duckdb.org/docs/current/core_extensions/aws.";

void LoadAWSCredentialsBind(TableFunction::BindInput &) {
  throw InvalidInputException(REMOVED_MESSAGE);
}

void LoadAWSCredentialsFunction(TableFunction::ExecInput &) {
  throw InvalidInputException(REMOVED_MESSAGE);
}

void AddOptions(FunctionSignature &signature, Factory &factory) {
  auto boolean = factory.ParseType("BOOLEAN");
  signature.AddTypedKwarg("options", "set_region", boolean)
      .AddTypedKwarg("options", "redact_secret", boolean);
}

} // namespace

void CreateAwsLegacyFunctionStubs::Register(Extension &extension,
                                            Factory &factory) {
  auto base_fun = TableFunction::Create(factory);
  base_fun.SetName("load_aws_credentials");
  base_fun.WithSignature(
      [&](FunctionSignature &signature) { AddOptions(signature, factory); });
  base_fun.SetBindCallback(LoadAWSCredentialsBind)
      .SetExecCallback(LoadAWSCredentialsFunction);
  extension.Register(base_fun);

  auto profile_fun = TableFunction::Create(factory);
  profile_fun.SetName("load_aws_credentials");
  profile_fun.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter("profile", factory.ParseType("VARCHAR"));
    AddOptions(signature, factory);
  });
  profile_fun.SetBindCallback(LoadAWSCredentialsBind)
      .SetExecCallback(LoadAWSCredentialsFunction);
  extension.Register(profile_fun);
}

} // namespace duckdb_aws
