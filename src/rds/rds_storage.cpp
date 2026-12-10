#include "arn.hpp"
#include "aws_http_client.hpp"
#include "rds/rds_utils.hpp"

#include "aws_client.hpp"
#include "utils/utils.hpp"

namespace duckdb_aws {

namespace {

using AttachInput = ForwardingDatabaseType::AttachInput;

//! ATTACH options that we consume ourselves. Everything else is forwarded to
//! the postgres extension, which rejects options it does not know.
struct RdsAttachOptions {
  string secret_name;
  string region;
  string db_name;
  string host;
  string port;
  string user;
};

RdsAttachOptions ParseAttachOptions(AttachInput &input) {
  RdsAttachOptions parsed;
  // Consumed options are removed, since postgres throws on any option it does
  // not recognize.
  for (auto &name : input.GetOptionNames()) {
    auto key = Lower(name);
    auto option = input.GetOption(name);
    auto value = option ? option->ToText() : string();
    if (key == "secret") {
      // Left in place: postgres looks the secret up by name, and it must find
      // one. See the note in RdsAttach.
      parsed.secret_name = value;
      continue;
    }
    if (key == "region") {
      parsed.region = value;
    } else if (key == "database" || key == "dbname") {
      parsed.db_name = value;
    } else if (key == "host") {
      parsed.host = value;
    } else if (key == "port") {
      parsed.port = value;
    } else if (key == "user") {
      parsed.user = value;
    } else {
      continue;
    }
    input.RemoveOption(name);
  }
  return parsed;
}

//! `ATTACH '<db-instance-id>' AS db (TYPE rds, SECRET <aws-or-s3-secret>)`.
//!
//! The DB instance identifier is all the user gives us, so we ask RDS for the
//! rest: DescribeDBInstances - the API behind `aws rds describe-db-instances
//! --db-instance-identifier` - supplies the endpoint host/port, the engine and
//! the default database name, and an IAM auth token signed with the AWS
//! identity behind the secret serves as the database password. Those are
//! assembled into a libpq connection string and handed to the postgres
//! extension's own attach.
//!
//! Only the Postgres-flavored engines can be attached this way; every other
//! engine (MySQL, MariaDB, Oracle, ...) is rejected up front.
void RdsAttach(AttachInput &input) {
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  if (!IsEnabledExternalAccess(context)) {
    throw PermissionException(
        "Attaching RDS databases is disabled through configuration");
  }
  AwsInstanceBinding aws_binding(context.GetInstanceRef());

  auto attach_options = ParseAttachOptions(input);

  // The path is a DB instance identifier, or an RDS DB instance ARN
  // (arn:aws:rds:<region>:<account>:db:<id>), which also settles the region
  auto path = input.GetPath();
  auto instance_id = path;
  string arn_region;
  if (ParsedArn::IsArn(path)) {
    auto arn = ParsedArn::Parse(path);
    static const string prefix = "db:";
    if (arn.service != "rds" || !StartsWith(arn.resource, prefix) ||
        arn.resource.size() == prefix.size()) {
      throw InvalidInputException(
          Format("Expected an RDS DB instance ARN with a resource of the form "
                 "'db:<instance-id>', got '%s'",
                 arn.raw));
    }
    if (arn.region.empty()) {
      throw InvalidInputException(Format(
          "RDS DB instance ARN '%s' does not specify a region", arn.raw));
    }
    if (!attach_options.region.empty()) {
      throw InvalidInputException("ATTACH option 'region' is derived from the "
                                  "ARN and cannot be set explicitly");
    }
    instance_id = arn.resource.substr(prefix.size());
    arn_region = arn.region;
  }
  if (instance_id.empty()) {
    throw BinderException(
        "No RDS DB instance identifier given. Pass it as the ATTACH path, e.g. "
        "ATTACH '<db-instance-id>' AS db (TYPE rds)");
  }

  auto secret = FindAwsSecret(context, attach_options.secret_name);

  // The ARN's region is final. Otherwise an s3 secret's region is the bucket
  // region, which need not be the instance's, so an explicit ATTACH region wins
  // over it. Past those two, fall back to the sources CREATE SECRET uses.
  auto explicit_region = !arn_region.empty() ? arn_region
                         : attach_options.region.empty()
                             ? GetSecretString(secret, "region")
                             : attach_options.region;
  auto region = ResolveAwsRegion(context, explicit_region, "");
  if (region.empty()) {
    throw InvalidConfigurationException(
        "No AWS region found for the RDS instance. Pass it to ATTACH, e.g. "
        "ATTACH '<db-instance-id>' AS db (TYPE rds, REGION '<region>'), set it "
        "on "
        "the secret, or configure the AWS_REGION environment variable");
  }

  auto provider = CredentialsProviderFromSecret(secret, "RDS");
  auto instance = Rds::DescribeDBInstance(provider, instance_id, region);

  // RDS runs engines DuckDB cannot speak to; only the Postgres ones have an
  // extension to hand off to. MySQL/MariaDB instances would need the mysql
  // extension, which does not take a connection string in the shape we build
  // below.
  if (!RdsEngineIsPostgres(instance.engine)) {
    throw NotImplementedException(Format(
        "RDS instance '%s' runs the '%s' engine, which cannot be attached. "
        "Only "
        "the Postgres engines ('postgres', 'aurora-postgresql') are supported",
        instance_id, instance.engine));
  }

  // Resolved after the engine check, so an unsupported engine does not first
  // demand postgres.
  RequirePostgresDatabaseType(context, "an RDS instance");

  // Anything ATTACH pins explicitly wins over what the instance reports.
  auto host = attach_options.host.empty() ? instance.endpoint_address
                                          : attach_options.host;
  auto db_name = attach_options.db_name.empty() ? instance.db_name
                                                : attach_options.db_name;
  if (db_name.empty()) {
    // An instance created without an initial database reports none, and libpq
    // then defaults dbname to the *user* name, which is never a database that
    // exists here. Every Postgres engine provisions 'postgres', and the engine
    // check above has established this is one.
    db_name = "postgres";
  }

  auto port = instance.endpoint_port;
  if (!attach_options.port.empty()) {
    port = Rds::ParsePort(attach_options.port);
  }

  // Unlike Redshift, RDS does not mint the user along with the password: the
  // IAM token is issued *for* a database user that must already exist. The
  // instance's master user is the only one we can guess at, so anything else
  // has to be named explicitly.
  auto user = attach_options.user.empty() ? instance.master_username
                                          : attach_options.user;
  if (user.empty()) {
    throw InvalidConfigurationException(Format(
        "No database user to connect to RDS instance '%s' as, and the instance "
        "reports no master username. Pass one to ATTACH, e.g. ATTACH '%s' AS "
        "db "
        "(TYPE rds, USER '<db-user>')",
        instance_id, instance_id));
  }

  // The token is only accepted when the instance has IAM database
  // authentication turned on, and the failure it produces otherwise is an
  // opaque password-authentication error.
  if (!instance.iam_auth_enabled) {
    throw InvalidConfigurationException(
        Format("RDS instance '%s' does not have IAM database authentication "
               "enabled, so its AWS identity cannot be used "
               "to log in. Enable it on the instance (`aws rds "
               "modify-db-instance --db-instance-identifier %s "
               "--enable-iam-database-authentication`) and grant the 'rds_iam' "
               "role to database user '%s'",
               instance_id, instance_id, user));
  }

  // The token is signed for a specific host/port/user triple, so it has to be
  // minted from the endpoint we are about to connect to rather than the one the
  // instance reported.
  auto token = Rds::GenerateAuthToken(provider, host, port, region, user);
  if (token.find("X-Amz-Algorithm") == std::string::npos) {
    throw InvalidConfigurationException(
        Format("Could not generate an RDS IAM authentication token for user "
               "'%s' on '%s'. The AWS credentials in "
               "the secret could not be resolved",
               user, host));
  }

  // RDS rejects an IAM login over an unencrypted connection.
  string connection_string = "host=" + EscapeConnectionValue(host) +
                             " port=" + EscapeConnectionValue(to_string(port)) +
                             " user=" + EscapeConnectionValue(user) +
                             " password=" + EscapeConnectionValue(token) +
                             " sslmode='require'" +
                             " dbname=" + EscapeConnectionValue(db_name);

  // Hand the postgres extension a plain connection string as the attach path.
  input.SetPath(connection_string);

  // The postgres catalog would otherwise identify this connection by the
  // connection string above, which holds the IAM token. Label it with the
  // instance it was attached as instead.
  input.SetOption("connect_display", VarcharValue(factory, instance_id));

  // Postgres must be given a secret name it can resolve: with none it falls
  // back to the implicit
  // '__default_postgres' secret, which it probes in the 'local_file' storage -
  // and that throws outright when persistent secrets are disabled. Naming the
  // aws/s3 secret we just used is safe, because postgres only harvests libpq
  // option names (host, port, user, ...) from a secret and an aws/s3 secret
  // holds none of them.
  input.SetOption("secret", VarcharValue(factory, secret.GetName()));

  try {
    input.Forward(POSTGRES_DATABASE_TYPE);
  } catch (std::exception &ex) {
    auto message = PostgresAttachErrorMessage(ex, token);
    auto error_message = Format("Unable to connect to RDS instance '%s': %s",
                                instance_id, message);
    if (Contains(message, "password authentication failed")) {
      // RDS hands the token to Postgres as an ordinary password, so a database
      // user that has not been switched over to IAM authentication rejects it
      // as one - and says nothing about IAM, because as far as it knows a
      // password simply did not match.
      error_message += Format(
          "\nCheck that user '%s' exists on the instance and has rds_iam "
          "privileges (`GRANT rds_iam TO \"%s\";`, run as the master user)."
          "\nThe AWS identity behind the secret must also be allowed "
          "'rds-db:connect' privileges as that user.",
          user, user);
    }
    throw IOException(error_message);
  }
}

} // namespace

void Rds::RegisterStorageExtension(Extension &extension, Factory &factory) {
  auto type = ForwardingDatabaseType::Create(factory);
  type.SetName("rds").SetAttachCallback(RdsAttach);
  extension.Register(type);
}

} // namespace duckdb_aws
