#include "arn_storage.hpp"
#include "aws_default_secret_storage.hpp"
#include "aws_http_client.hpp"
#include "aws_secret.hpp"
#include "cloudformation_functions.hpp"
#include "cloudformation_stack_resource.hpp"
#include "create_aws_legacy_function_stubs.hpp"
#include "duckdb_cpp_extension.hpp"
#include "rds/rds_utils.hpp"
#include "redshift/redshift_utils.hpp"
#include "s3_functions.hpp"
#include "s3_metadata_functions.hpp"
#include "s3_resource.hpp"
#include "s3tables_functions.hpp"
#include "s3tables_resource.hpp"
#include "system_tables_functions.hpp"
#include "system_tables_resource.hpp"

#include <aws/core/Aws.h>
#include <mutex>

namespace duckdb_aws {

//! LOAD can run for several databases of one process at the same time
//! (duckdb/duckdb#28518). The SDK's initialization is process state and is not
//! thread safe, so it happens exactly once per process; the extension never
//! shuts it down.
static void InitAwsSdkOnce() {
  static std::once_flag initialized;
  std::call_once(initialized, [] {
    Aws::SDKOptions options;
    Aws::InitAPI(options);
  });
}

static void LoadInternal(Extension &extension, Context &context) {
  auto &factory = context.GetFactory();
  InitAwsSdkOnce();

  // Opt-in on native, where the default keeps the AWS SDK's own HTTP client;
  // defaults to true under wasm, where the bridge is the only path and the
  // setting is otherwise ignored. Registered as GLOBAL: the client factory
  // reads this off the DatabaseInstance, which never sees a session-scoped
  // value, so the default SESSION scope would make a plain SET silently do
  // nothing.
  auto network_option = CustomOption::Create(factory);
  network_option.SetName(NETWORK_VIA_DUCKDB_SETTING)
      .SetDescription("Route all AWS SDK network calls through DuckDB's HTTP "
                      "layer (httpfs transport) "
                      "instead of the AWS SDK's own HTTP client. On native it "
                      "avoids statically linking "
                      "libcurl and patching its CA-certificate path; defaults "
                      "to false. Always on under "
                      "WebAssembly, where it defaults to true.")
      .SetType(factory.ParseType("BOOLEAN"))
      .SetDefaultValue(BoolValue(factory, AWS_NETWORK_VIA_DUCKDB_DEFAULT))
      .SetDefaultScope(SettingScope::GLOBAL);
  extension.Register(network_option);

  // Must run before any AWS client is constructed. The factory reads the
  // setting per client, so the toggle stays live.
  RegisterDuckDBAwsHttpClientFactory(context.GetInstanceRef());

  CreateAwsSecretFunctions::InitializeCurlCertificates(context);
  CreateAwsLegacyFunctionStubs::Register(extension, factory);
  CreateAwsSecretFunctions::Register(extension, factory);
  AwsDefaultSecretStorage::Register(extension, factory);

  // `TYPE redshift_postgres`: this extension's Redshift-over-Postgres attach,
  // by cluster id or ARN.
  Redshift::RegisterStorageExtension(extension, factory);

  // `TYPE rds`: by instance id or ARN; also where RDS ARNs are dispatched to.
  Rds::RegisterStorageExtension(extension, factory);

  // `ATTACH 'arn:aws:...'` dispatches to the type serving the ARN's service;
  // `TYPE redshift` is the redshift extension from aws.amazon.com, loaded on
  // first use.
  ArnStorage::RegisterStorageExtension(extension, context);

  CloudFormationFunctions::Register(extension, factory);
  S3Functions::Register(extension, factory);
  // The aws.s3.bucket external-resource type, built on those functions.
  S3Resource::Register(extension, factory);
  CloudFormationStackResource::Register(extension, factory);

  // Listing + lifecycle over the S3 Tables control plane.
  S3TablesFunctions::Register(extension, factory);
  // The aws.s3tables.bucket external-resource type, built on those functions.
  S3TablesResource::Register(extension, factory);

  // The AWS system tables: Iceberg tables AWS services write into the account's
  // aws-* table buckets, and the S3 Metadata configuration that produces the
  // aws-s3 ones.
  S3MetadataFunctions::Register(extension, factory);
  SystemTablesFunctions::Register(extension, factory);
  SystemTablesResource::Register(extension, factory);
}

} // namespace duckdb_aws

DUCKDB_CPP_EXTENSION_ENTRYPOINT(duckdb::cxx::Extension &extension,
                                duckdb::cxx::Context &context) {
  duckdb_aws::LoadInternal(extension, context);
}
