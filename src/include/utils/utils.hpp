#pragma once

#include "aws_cpp_util.hpp"

#include <aws/core/auth/AWSCredentialsProvider.h>
#include <memory>

namespace duckdb_aws {

//! Resolve the AWS region to use, taking the first of these that yields a
//! value:
//!
//!   1. `explicit_region`, i.e. whatever the statement itself specified
//!   2. DuckDB's `s3_region` setting (SET s3_region='us-east-1')
//!   3. the AWS_REGION / AWS_DEFAULT_REGION environment variables
//!   4. the region configured on the AWS profile (the 'default' profile when
//!   unnamed)
//!
//! Returns "" when no source supplies one. The SDK requires a region for every
//! client, so callers must either supply a default or fail; see
//! https://docs.aws.amazon.com/sdkref/latest/guide/feature-region.html
string ResolveAwsRegion(const Context &context, const string &explicit_region,
                        const string &profile_name);

//! The default-enabled commercial AWS regions, used as the sweep set for
//! multi-region listing functions (e.g. the no-argument
//! cloudformation_describe_stacks). Hardcoded for now — see the FIXME in
//! utils.cpp.
const vector<string> &GetDefaultAwsRegions();

//! Secret types that carry an AWS identity, in the order they should be
//! preferred: 'aws' is the generic one, 's3' holds the same credentials
//! alongside bucket settings.
const vector<string> &AwsSecretTypes();

//! Whether a secret of this type can be used to authenticate an AWS API call.
bool IsAwsSecretType(const string &type);

//! Find the secret holding the AWS identity to authenticate with. A named
//! secret must be one of AwsSecretTypes(); when unnamed, secrets are scored by
//! scope against `target_path` — the object the call acts on (e.g.
//! "s3://<bucket>" for a bucket-level operation), or the type's root path when
//! empty, as account-level calls have no narrower target. The longest matching
//! scope of the most-preferred type wins; the lazy default secrets are the
//! fallback. Throws rather than returning nothing.
Secret FindAwsSecret(const Context &context, const string &secret_name,
                     const string &target_path = string());

//! Read a string field out of a key-value secret, "" when the field is not set.
string GetSecretString(const Secret &secret, const string &key);

//! A credentials provider for the AWS identity the secret resolved to.
//! `service` only names the caller in SDK allocation tags. Throws when the
//! secret carries no credentials.
std::shared_ptr<Aws::Auth::AWSCredentialsProvider>
CredentialsProviderFromSecret(const Secret &secret, const string &service);

//! Whether `enable_external_access` is on for the context.
bool IsEnabledExternalAccess(const Context &context);

//! The value of a setting of the context, or nothing when no setting goes by
//! the name (e.g. its extension is not loaded).
std::optional<Value> TryGetSetting(const Context &context, const string &name);

//! A setting read as a boolean, `default_value` when it is not set or NULL.
bool BooleanSetting(const Context &context, const string &name,
                    bool default_value);

//! Documents a table function as `duckdb_functions()` reports it, the same for
//! every overload.
void DocumentTableFunction(TableFunction &function, const string &description,
                           const string &example, const string &category);

//! Quote a value for a libpq connection string. Backslashes and single quotes
//! must be escaped with a backslash; quoting the whole value keeps empty values
//! and embedded spaces valid.
string EscapeConnectionValue(const string &value);

//! The name of the postgres extension, for autoloading it.
extern const char *const POSTGRES_EXTENSION_NAME;
//! The database type the postgres extension registers, which "postgres" aliases
//! to.
extern const char *const POSTGRES_DATABASE_TYPE;

//! Autoloads the postgres extension and checks it registered its database type.
//! Redshift and RDS's postgres engines speak the Postgres wire protocol, so
//! attaching one hands off to postgres once the endpoint is resolved.
//! `attach_type` only names the caller in the error thrown when it cannot be
//! loaded.
void RequirePostgresDatabaseType(const Context &context,
                                 const string &attach_type);

//! The message to report for a failed postgres attach. Postgres quotes the
//! entire connection string back, which buries the server's own diagnostic and
//! puts `password` - for Redshift and RDS a live, AWS-generated credential - in
//! the error and in whatever log it lands in. Returns the server's message
//! alone when the connection got far enough to produce one, and otherwise the
//! full message with the password redacted.
string PostgresAttachErrorMessage(const std::exception &ex,
                                  const string &password);

//! A copy of a secret, created through `factory`.
Secret CopySecret(Factory &factory, const Secret &secret);

} // namespace duckdb_aws
