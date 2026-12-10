#include "system_tables_functions.hpp"

#include "utils/utils.hpp"

#include <array>

namespace duckdb_aws {

namespace {

//! Everything here is SQL over the s3tables_* functions, run on an internal
//! connection: the system tables are ordinary S3 tables in the account's
//! AWS-managed buckets, and composing by name keeps them mockable (a macro of
//! the same name stands in for AWS in tests) and consumable from other
//! extensions without linking anything.

string StringParam(FunctionBindInput &input, const char *key) {
  auto value = NamedArgument(input, key);
  if (value && !value->IsNull()) {
    return GetString(*value);
  }
  return string();
}

//! `, secret := '<name>'` when a secret was named, else nothing; appended
//! inside a call's parentheses.
string SecretKwarg(Factory &factory, const string &secret_name,
                   bool leading_comma) {
  if (secret_name.empty()) {
    return string();
  }
  return string(leading_comma ? ", " : "") +
         "secret := " + SqlLiteral(factory, secret_name);
}

//! AWS-managed table buckets are named aws-<service>: aws-s3, aws-catalog,
//! aws-athena, aws-redshift, ...
string ServiceOf(const string &bucket) {
  static const string prefix = "aws-";
  return StartsWith(bucket, prefix) ? bucket.substr(prefix.size()) : string();
}

//! A result value as the VARCHAR an output column of that type holds; nothing
//! for NULL.
std::optional<string> AsVarchar(Factory &factory, const Value &value) {
  if (value.IsNull()) {
    return std::nullopt;
  }
  return GetString(value.Cast(factory, VarcharType(factory)));
}

//===--------------------------------------------------------------------===//
// aws_system_tables([region := | regions := ] [, secret := ])
//
// Every table of every AWS-managed table bucket (ListTableBuckets type 'aws',
// then ListTables), one row per table, with `error` set instead on a region or
// bucket that could not be listed. `region` lists one region, its errors
// thrown; `regions` a list of them; neither sweeps the default regions, as
// s3tables_table_buckets does.
//===--------------------------------------------------------------------===//

static constexpr idx_t SYSTEM_TABLES_COLUMNS = 12;
using SystemTableRow = std::array<std::optional<string>, SYSTEM_TABLES_COLUMNS>;

struct SystemTablesBindData {
  //! Absent for the sweep, else the SQL literal of a VARCHAR region or a LIST
  //! of regions; passed through to s3tables_table_buckets
  std::optional<string> regions_sql;
  string secret_name;
};

struct SystemTablesState {
  vector<SystemTableRow> rows;
  idx_t cursor = 0;
  bool ran = false;
};

void SystemTablesInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<SystemTablesState>();
}

void SystemTablesBind(TableFunction::BindInput &input) {
  SystemTablesBindData result;
  for (auto key : {"region", "regions"}) {
    auto value = NamedArgument(input, key);
    if (value && !value->IsNull()) {
      if (result.regions_sql) {
        throw InvalidInputException(
            "aws_system_tables: pass either region := or regions :=, not both");
      }
      result.regions_sql = value->ToSQLString();
    }
  }
  result.secret_name = StringParam(input, "secret");

  auto varchar = VarcharType(input.GetContext().GetFactory());
  for (auto &col : {"region", "bucket", "bucket_arn", "service", "namespace",
                    "name", "table_arn", "type", "managed_by_service",
                    "created_at", "modified_at", "error"}) {
    input.AddResultColumn(col, varchar);
  }
  input.SetBindData<SystemTablesBindData>(std::move(result));
}

void SystemTablesFun(TableFunction::ExecInput &input) {
  auto &data = input.GetBindData<SystemTablesBindData>();
  auto &state = input.GetGlobalState<SystemTablesState>();
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();

  if (!state.ran) {
    state.ran = true;
    auto buckets_sql =
        "SELECT region, arn, name, error FROM s3tables_table_buckets(" +
        (data.regions_sql ? *data.regions_sql : string()) +
        SecretKwarg(factory, data.secret_name, data.regions_sql.has_value()) +
        ") WHERE error IS NOT NULL OR type = 'aws' ORDER BY region, name";
    auto buckets = RunSQL(context, buckets_sql, "aws_system_tables");
    for (auto &bucket_row : buckets) {
      auto region = AsVarchar(factory, bucket_row[0]);
      auto &arn = bucket_row[1];
      auto bucket = AsVarchar(factory, bucket_row[2]);
      auto error = AsVarchar(factory, bucket_row[3]);
      if (error) {
        SystemTableRow row;
        row[0] = region;
        row[11] = error;
        state.rows.push_back(std::move(row));
        continue;
      }
      // the bucket name of a bucket row without error is never NULL
      auto service = ServiceOf(bucket ? *bucket : string());
      auto tables_sql = "SELECT namespace, name, type, table_arn, "
                        "managed_by_service, created_at, modified_at "
                        "FROM s3tables_tables(" +
                        arn.ToSQLString() +
                        SecretKwarg(factory, data.secret_name, true) +
                        ") ORDER BY namespace, name";
      QueryRows tables;
      try {
        tables = RunSQL(context, tables_sql, "aws_system_tables");
      } catch (std::exception &ex) {
        // one bucket the caller may not read must not hide the others
        SystemTableRow row;
        row[0] = region;
        row[1] = bucket;
        row[2] = AsVarchar(factory, arn);
        row[3] = service;
        row[11] = RawMessage(ex);
        state.rows.push_back(std::move(row));
        continue;
      }
      for (auto &table_row : tables) {
        SystemTableRow row;
        row[0] = region;
        row[1] = bucket;
        row[2] = AsVarchar(factory, arn);
        row[3] = service;
        row[4] = AsVarchar(factory, table_row[0]);
        row[5] = AsVarchar(factory, table_row[1]);
        row[6] = AsVarchar(factory, table_row[3]);
        row[7] = AsVarchar(factory, table_row[2]);
        row[8] = AsVarchar(factory, table_row[4]);
        row[9] = AsVarchar(factory, table_row[5]);
        row[10] = AsVarchar(factory, table_row[6]);
        state.rows.push_back(std::move(row));
      }
    }
  }

  auto output = input.GetOutputChunk();
  idx_t count =
      std::min<idx_t>(state.rows.size() - state.cursor, output.GetCapacity());
  for (idx_t i = 0; i < count; i++) {
    auto &row = state.rows[state.cursor + i];
    for (idx_t col = 0; col < SYSTEM_TABLES_COLUMNS; col++) {
      SetOutput(output, col, i, OptionalVarchar(factory, row[col]));
    }
  }
  SetOutputSize(output, count);
  state.cursor += count;
}

//===--------------------------------------------------------------------===//
// aws_system_table(bucket, namespace, name [, region := , secret := ])
//
// Scans one system table: the bucket's current metadata location for the table,
// read with iceberg_scan. `bucket` is a bucket name, found in `region`
// (default: the usual region resolution), or a table bucket ARN, which carries
// its own region. The data files are plain S3 objects, so the S3 secret that
// signs the scan is the usual one.
//===--------------------------------------------------------------------===//

void SystemTableBindReplace(TableFunction::BindReplaceInput &input) {
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  for (idx_t i = 0; i < 3; i++) {
    if (input.GetConstantArgument(i).IsNull()) {
      throw InvalidInputException(
          "aws_system_table: bucket, namespace and name must not be NULL");
    }
  }
  auto bucket = GetString(input.GetConstantArgument(0));
  auto namespace_name = GetString(input.GetConstantArgument(1));
  auto name = GetString(input.GetConstantArgument(2));
  auto secret_name = StringParam(input, "secret");

  string bucket_arn;
  if (StartsWith(bucket, "arn:")) {
    bucket_arn = bucket;
  } else {
    auto region = ResolveAwsRegion(context, StringParam(input, "region"), "");
    if (region.empty()) {
      throw InvalidInputException(
          Format("aws_system_table: no region for bucket '%s': pass region := "
                 "'<region>' or set "
                 "s3_region, AWS_REGION or the profile's region",
                 bucket));
    }
    auto sql = "SELECT arn FROM s3tables_table_buckets(" +
               SqlLiteral(factory, region) +
               SecretKwarg(factory, secret_name, true) +
               ") WHERE name = " + SqlLiteral(factory, bucket);
    auto rows = RunSQL(context, sql, "aws_system_table");
    if (rows.empty()) {
      throw InvalidInputException(
          Format("aws_system_table: no table bucket '%s' in region '%s'",
                 bucket, region));
    }
    bucket_arn = ResultCell(rows, 0, 0).ToText();
  }

  auto sql = "SELECT metadata_location FROM s3tables_table_metadata_location(" +
             SqlLiteral(factory, bucket_arn) + ", " +
             SqlLiteral(factory, namespace_name) + ", " +
             SqlLiteral(factory, name) +
             SecretKwarg(factory, secret_name, true) + ")";
  auto rows = RunSQL(context, sql, "aws_system_table");
  auto &location = ResultCell(rows, 0, 0);
  if (location.IsNull()) {
    throw IOException(Format("aws_system_table: '%s.%s' in %s has no metadata "
                             "yet (the table is still being created)",
                             namespace_name, name, bucket_arn));
  }
  input.ReplaceWithQuery("SELECT * FROM iceberg_scan(" +
                         location.ToSQLString() + ")");
}

//! aws_system_table always replaces itself by a query, so these never run.
void SystemTableBind(TableFunction::BindInput &) {
  throw InternalException("aws_system_table: bind must not be reached, the "
                          "call is replaced by a query");
}

void SystemTableExec(TableFunction::ExecInput &) {
  throw InternalException("aws_system_table: exec must not be reached, the "
                          "call is replaced by a query");
}

//===--------------------------------------------------------------------===//
// aws_system_table_families()
//
// The known families of system tables: which service writes them, where they
// land, and which external resource type they are the inventory of. The enable
// callbacks are what a `CREATE EXTERNAL RESOURCE 'aws.system-table'` will run;
// none is filled in yet.
//===--------------------------------------------------------------------===//

struct FamilyRow {
  const char *family;
  const char *bucket;
  const char *namespace_pattern;
  const char *table_pattern;
  const char *resource_type;
  const char *enabled_by;
};

const FamilyRow FAMILIES[] = {
    {"glue-catalog-export", "aws-catalog", "glue", "%", "aws.glue",
     "glue PutDataCatalogExportConfiguration"},
    {"glue-catalog-export", "aws-catalog", "catalog_metadata", "%", "aws.glue",
     "glue PutDataCatalogExportConfiguration"},
    {"s3-metadata", "aws-s3", "b\\_%", "journal", "aws.s3.bucket",
     "s3 CreateBucketMetadataConfiguration"},
    {"s3-metadata", "aws-s3", "b\\_%", "inventory", "aws.s3.bucket",
     "s3 CreateBucketMetadataConfiguration"},
    {"s3-metadata", "aws-s3", "b\\_%", "annotation", "aws.s3.bucket",
     "s3 CreateBucketMetadataConfiguration"},
    {"athena-system-tables", "aws-athena", "metadata", "%", "aws.athena",
     "athena CreateSystemTableConfiguration"},
    {"redshift-system-tables", "aws-redshift", "%", "sys\\_%", "aws.redshift",
     "redshift EnableLogging s3table"},
    {"cloudwatch-logs", "aws-cloudwatch", "logs", "%", "aws.cloudwatch",
     "observabilityadmin CreateS3TableIntegration"},
};

struct FamiliesState {
  bool done = false;
};

void FamiliesInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<FamiliesState>();
}

void FamiliesBind(TableFunction::BindInput &input) {
  auto varchar = VarcharType(input.GetContext().GetFactory());
  for (auto &col : {"family", "bucket", "namespace_pattern", "table_pattern",
                    "resource_type", "enabled_by", "enable_function"}) {
    input.AddResultColumn(col, varchar);
  }
}

void FamiliesFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<FamiliesState>();
  if (state.done) {
    return;
  }
  auto &factory = input.GetContext().GetFactory();
  auto output = input.GetOutputChunk();
  idx_t count = sizeof(FAMILIES) / sizeof(FAMILIES[0]);
  for (idx_t i = 0; i < count; i++) {
    auto &f = FAMILIES[i];
    SetOutput(output, 0, i, VarcharValue(factory, f.family));
    SetOutput(output, 1, i, VarcharValue(factory, f.bucket));
    SetOutput(output, 2, i, VarcharValue(factory, f.namespace_pattern));
    SetOutput(output, 3, i, VarcharValue(factory, f.table_pattern));
    SetOutput(output, 4, i, VarcharValue(factory, f.resource_type));
    SetOutput(output, 5, i, VarcharValue(factory, f.enabled_by));
    SetOutputNull(output, 6, i);
  }
  SetOutputSize(output, count);
  state.done = true;
}

} // namespace

void SystemTablesFunctions::Register(Extension &extension, Factory &factory) {
  const string category = "system-tables";
  auto varchar = VarcharType(factory);

  auto tables_fn = TableFunction::Create(factory);
  tables_fn.SetName("aws_system_tables");
  tables_fn.WithSignature([&](FunctionSignature &signature) {
    signature.AddTypedKwarg("options", "region", varchar)
        .AddTypedKwarg("options", "regions", factory.ParseType("VARCHAR[]"))
        .AddTypedKwarg("options", "secret", varchar);
  });
  tables_fn.SetBindCallback(SystemTablesBind)
      .SetInitGlobalCallback(SystemTablesInit)
      .SetExecCallback(SystemTablesFun);
  DocumentTableFunction(
      tables_fn,
      "Lists every table of every AWS-managed `aws-*` table bucket, one row "
      "per table with its region, bucket, "
      "service, namespace, name, ARN, type and timestamps. Without an argument "
      "it sweeps the default regions; "
      "`regions` lists those regions; `region` lists one and throws its "
      "errors. Otherwise a region or bucket that "
      "cannot be listed becomes one row with `error` set.",
      "FROM aws_system_tables(regions := ['us-east-1', 'eu-central-1'])",
      category);
  extension.Register(tables_fn);

  auto table_fn = TableFunction::Create(factory);
  table_fn.SetName("aws_system_table");
  table_fn.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter("bucket", varchar)
        .AddParameter("namespace", varchar)
        .AddParameter("name", varchar)
        .AddTypedKwarg("options", "region", varchar)
        .AddTypedKwarg("options", "secret", varchar);
  });
  table_fn.SetBindReplaceCallback(SystemTableBindReplace)
      .SetBindCallback(SystemTableBind)
      .SetExecCallback(SystemTableExec);
  DocumentTableFunction(table_fn,
                        "Scans one system table through `iceberg_scan`, from "
                        "the table's current metadata location. `bucket` is a "
                        "table bucket name, looked up in `region` or the "
                        "region the usual resolution yields, or a table bucket "
                        "ARN, which carries its own region. Fails while the "
                        "table is still being created and has no metadata.",
                        "FROM aws_system_table('aws-catalog', 'glue', "
                        "'tables', region := 'us-east-1')",
                        category);
  extension.Register(table_fn);

  auto families_fn = TableFunction::Create(factory);
  families_fn.SetName("aws_system_table_families");
  families_fn.SetBindCallback(FamiliesBind)
      .SetInitGlobalCallback(FamiliesInit)
      .SetExecCallback(FamiliesFun);
  DocumentTableFunction(
      families_fn,
      "Lists the known families of system tables: the `aws-*` bucket each "
      "lands in, its namespace and table "
      "patterns, the external-resource type it is the inventory of and the AWS "
      "call that enables it. Static; "
      "no AWS call.",
      "FROM aws_system_table_families()", category);
  extension.Register(families_fn);
}

} // namespace duckdb_aws
