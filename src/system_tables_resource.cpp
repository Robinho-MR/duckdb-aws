#include "system_tables_resource.hpp"

namespace duckdb_aws {

static constexpr const char *SYSTEM_TABLE_TYPE = "aws.system-table";

namespace {

//! The same SQL-adapter shape as s3tables_resource.cpp: every callback is a
//! query over the public aws_system_tables / s3tables_* functions.

struct AdapterBindData {
  explicit AdapterBindData(Value input_p) : input(std::move(input_p)) {}
  Value input; // params (list) or handle (status)
};

struct AdapterState {
  QueryRows rows;
  idx_t cursor = 0;
  bool ran = false;
};

void AdapterInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<AdapterState>();
}

void BindAdapterInput(TableFunction::BindInput &input) {
  input.SetBindData<AdapterBindData>(input.GetConstantArgument(0));
}

string SecretKwarg(Factory &factory, const string &secret_name,
                   bool leading_comma) {
  if (secret_name.empty()) {
    return string();
  }
  return string(leading_comma ? ", " : "") +
         "secret := " + SqlLiteral(factory, secret_name);
}

//! A table ARN,
//! arn:<partition>:s3tables:<region>:<account>:bucket/<bucket>/table/<id>,
//! split into the bucket ARN the listing functions take and the bucket name the
//! path starts with.
struct TableArn {
  string raw;
  string bucket_arn;
  string bucket;
};

TableArn ParseTableArn(const string &arn, const char *callback) {
  static const string bucket_marker = ":bucket/";
  static const string table_marker = "/table/";
  auto bucket_pos = arn.find(bucket_marker);
  auto table_pos = arn.find(table_marker);
  if (!StartsWith(arn, "arn:") || arn.find(":s3tables:") == string::npos ||
      bucket_pos == string::npos || table_pos == string::npos ||
      table_pos < bucket_pos || table_pos + table_marker.size() >= arn.size()) {
    throw InvalidInputException(
        Format("%s: expected a table ARN of the form "
               "'arn:<partition>:s3tables:<region>:<account>:bucket/<bucket>/"
               "table/<id>', got '%s'",
               callback, arn));
  }
  TableArn result;
  result.raw = arn;
  result.bucket_arn = arn.substr(0, table_pos);
  result.bucket = arn.substr(bucket_pos + bucket_marker.size(),
                             table_pos - bucket_pos - bucket_marker.size());
  return result;
}

//! The listing's row: the handle is the table ARN alone, the name is the path.
const char *ROW_SQL = "MAP {'arn': table_arn} AS handle, bucket || '/' || "
                      "namespace || '/' || name AS name, "
                      "table_arn AS reference, 'ready' AS state";

const char *METADATA_SQL =
    "MAP {'region': region, 'bucket': bucket, 'namespace': namespace, 'table': "
    "name, 'service': service, "
    "'type': coalesce(type, ''), 'managed_by_service': "
    "coalesce(managed_by_service, ''), "
    "'created_at': coalesce(created_at, ''), 'modified_at': "
    "coalesce(modified_at, '')} AS metadata";

void EmitStateRows(TableFunction::ExecInput &input, AdapterState &state) {
  auto output = input.GetOutputChunk();
  EmitRows(state.rows, state.cursor, output);
}

//===--------------------------------------------------------------------===//
// list(params MAP) -> TABLE(handle MAP, name VARCHAR, reference VARCHAR, state
// VARCHAR, metadata MAP)
//
// Every table of every aws-* bucket, in `region` or in all default regions. A
// region or bucket that could not be listed is left out: the list contract has
// no per-row error channel.
//===--------------------------------------------------------------------===//

void ListBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("handle", VarcharMapType(factory));
  input.AddResultColumn("name", VarcharType(factory));
  input.AddResultColumn("reference", VarcharType(factory));
  input.AddResultColumn("state", VarcharType(factory));
  input.AddResultColumn("metadata", VarcharMapType(factory));
}

void ListFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<AdapterState>();
  auto &bind = input.GetBindData<AdapterBindData>();
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  if (!state.ran) {
    auto region = MapLookup(bind.input, "region");
    auto secret = MapLookup(bind.input, "secret");
    auto source =
        "aws_system_tables(" +
        (region.empty() ? string()
                        : "region := " + SqlLiteral(factory, region)) +
        SecretKwarg(factory, secret, !region.empty()) + ")";
    state.rows = RunSQL(
        context,
        "SELECT " + string(ROW_SQL) + ", " + METADATA_SQL + " FROM " + source +
            " WHERE error IS NULL ORDER BY region, bucket, namespace, name",
        "aws.system-table list");
    state.ran = true;
  }
  EmitStateRows(input, state);
}

//===--------------------------------------------------------------------===//
// create(params MAP) -> TABLE(handle MAP)
//
// Enables a family of system tables: `type` names the resource type the family
// is the inventory of (see aws_system_table_families), `region` is required and
// names the one region it is enabled in, and a family may need a scope,
// `bucket` for S3 Metadata. The handle is the family, its region and scope.
// Only the S3 Metadata family can be enabled with the AWS SDK this extension
// links; the Glue catalog export and Athena need
// PutDataCatalogExportConfiguration and CreateSystemTableConfiguration, which
// arrived in aws-sdk-cpp after the version the vcpkg port pins.
//===--------------------------------------------------------------------===//

const char *S3_METADATA_FAMILY = "s3-metadata";
const char *S3_BUCKET_TYPE = "aws.s3.bucket";

void CreateBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  input.AddResultColumn("handle",
                        VarcharMapType(input.GetContext().GetFactory()));
}

Value FamilyHandle(Factory &factory, const string &family, const string &type,
                   const string &region, const string &bucket,
                   const string &secret) {
  vector<std::pair<string, std::optional<string>>> entries{
      {"family", family}, {"type", type}, {"region", region}};
  if (!bucket.empty()) {
    entries.emplace_back("bucket", bucket);
  }
  if (!secret.empty()) {
    entries.emplace_back("secret", secret);
  }
  return VarcharMap(factory, entries);
}

void CreateFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<AdapterState>();
  auto &bind = input.GetBindData<AdapterBindData>();
  if (state.ran) {
    return;
  }
  state.ran = true;
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  auto type = MapLookup(bind.input, "type");
  auto region = MapLookup(bind.input, "region");
  auto bucket = MapLookup(bind.input, "bucket");
  auto secret = MapLookup(bind.input, "secret");
  if (type.empty()) {
    throw InvalidInputException("aws.system-table create: TYPE is required, "
                                "the resource type whose system tables "
                                "to enable (see aws_system_table_families())");
  }
  if (region.empty()) {
    throw InvalidInputException("aws.system-table create: REGION is required, "
                                "system tables are enabled per region");
  }
  if (type != S3_BUCKET_TYPE) {
    auto known = RunSQL(context,
                        "SELECT count(*) FROM aws_system_table_families() "
                        "WHERE resource_type = " +
                            SqlLiteral(factory, type),
                        "aws.system-table create");
    if (ResultCell(known, 0, 0).Get<int64_t>() == 0) {
      throw InvalidInputException(Format(
          "aws.system-table create: no system tables are known for type '%s'; "
          "aws_system_table_families() lists the known ones",
          type));
    }
    throw NotImplementedException(Format(
        "aws.system-table create: enabling the system tables of '%s' needs an "
        "AWS SDK "
        "newer than the one this extension was built with; enable them in the "
        "owning "
        "service (see aws_system_table_families()) and they are listed by "
        "SHOW ALL EXTERNAL RESOURCES",
        type));
  }
  if (bucket.empty()) {
    throw InvalidInputException(
        Format("aws.system-table create: BUCKET is required for '%s', the "
               "general purpose bucket "
               "whose objects the journal and inventory tables describe",
               type));
  }
  string sql =
      "SELECT table_bucket_arn FROM s3_create_bucket_metadata_configuration(" +
      SqlLiteral(factory, bucket) +
      ", region := " + SqlLiteral(factory, region) +
      SecretKwarg(factory, secret, true) + ")";
  RunSQL(context, sql, "aws.system-table create");
  auto output = input.GetOutputChunk();
  SetOutput(
      output, 0, 0,
      FamilyHandle(factory, S3_METADATA_FAMILY, type, region, bucket, secret));
  SetOutputSize(output, 1);
}

//===--------------------------------------------------------------------===//
// status(handle MAP) -> TABLE(state VARCHAR, result MAP)
//
// A table handle (`arn`): the table exists or it does not; found, it is
// 'ready'. A family handle
// (`family`, `region`, scope): 'enabling' while the service is still creating
// or backfilling its tables, 'ready' once the journal table is ACTIVE, with the
// state of each table in the result. Either attaches as the aws-* bucket
// through the 'arn' storage route (iceberg, endpoint_type s3_tables) with the
// namespace as the default schema, so `ATTACH TO EXTERNAL RESOURCE t AS c`
// makes the tables reachable as c.<name>.
//===--------------------------------------------------------------------===//

void StatusBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("state", VarcharType(factory));
  input.AddResultColumn("result", VarcharMapType(factory));
}

void StatusFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<AdapterState>();
  auto &bind = input.GetBindData<AdapterBindData>();
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  if (!state.ran) {
    auto arn_string = MapLookup(bind.input, "arn");
    auto secret = MapLookup(bind.input, "secret");
    if (arn_string.empty()) {
      if (MapLookup(bind.input, "family") != S3_METADATA_FAMILY) {
        throw InvalidInputException("aws.system-table status: handle has "
                                    "neither 'arn' nor a known 'family'");
      }
      auto bucket = MapLookup(bind.input, "bucket");
      auto region = MapLookup(bind.input, "region");
      // the journal table is what the configuration always creates: ACTIVE
      // means the family is usable; the inventory, when enabled, keeps
      // BACKFILLING for a while and is reported, not waited for
      auto sql = "SELECT CASE WHEN journal_status = 'ACTIVE' THEN 'ready' ELSE "
                 "'enabling' END AS state, "
                 "MAP {'uri': table_bucket_arn, 'attached_db_type': 'arn', "
                 "'default_schema': namespace, "
                 "'journal': coalesce(journal_status, ''), 'inventory': "
                 "coalesce(inventory_status, 'disabled')} "
                 "AS result FROM s3_bucket_metadata_configuration(" +
                 SqlLiteral(factory, bucket) +
                 ", region := " + SqlLiteral(factory, region) +
                 SecretKwarg(factory, secret, true) + ")";
      state.rows = RunSQL(context, sql, "aws.system-table status");
      if (state.rows.empty()) {
        throw IOException(Format("aws.system-table status: bucket '%s' in '%s' "
                                 "has no S3 Metadata configuration "
                                 "(destroyed outside DuckDB?)",
                                 bucket, region));
      }
      state.ran = true;
      EmitStateRows(input, state);
      return;
    }
    auto arn = ParseTableArn(arn_string, "aws.system-table status");
    auto sql = "SELECT 'ready' AS state, MAP {'uri': " +
               SqlLiteral(factory, arn.bucket_arn) +
               ", 'attached_db_type': 'arn', 'default_schema': namespace} AS "
               "result FROM s3tables_tables(" +
               SqlLiteral(factory, arn.bucket_arn) +
               SecretKwarg(factory, secret, true) +
               ") WHERE table_arn = " + SqlLiteral(factory, arn.raw);
    state.rows = RunSQL(context, sql, "aws.system-table status");
    if (state.rows.empty()) {
      throw IOException(Format(
          "aws.system-table status: no table with ARN '%s' in bucket '%s'",
          arn.raw, arn.bucket));
    }
    state.ran = true;
  }
  EmitStateRows(input, state);
}

//===--------------------------------------------------------------------===//
// destroy(handle MAP) -> TABLE(status VARCHAR)
//
// Turns a family off so that there is no system table for it anymore: for S3
// Metadata that is DeleteBucketMetadataConfiguration, and S3 deletes the
// bucket's journal and inventory tables with it. The objects in the general
// purpose bucket are untouched, as is everything else in aws-s3. A table
// handle, a row found by SHOW ALL EXTERNAL RESOURCES, is refused: a system
// table is not deleted on its own, its family is.
//===--------------------------------------------------------------------===//

void DestroyBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  input.AddResultColumn("status", VarcharType(input.GetContext().GetFactory()));
}

void DestroyFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<AdapterState>();
  auto &bind = input.GetBindData<AdapterBindData>();
  if (state.ran) {
    return;
  }
  state.ran = true;
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  if (!MapLookup(bind.input, "arn").empty()) {
    throw InvalidInputException("aws.system-table destroy: a system table is "
                                "not deleted on its own; destroy the "
                                "resource that enabled its family, or disable "
                                "the family in the owning service");
  }
  if (MapLookup(bind.input, "family") != S3_METADATA_FAMILY) {
    throw InvalidInputException(
        "aws.system-table destroy: handle has no known 'family'");
  }
  auto sql =
      "SELECT status FROM s3_delete_bucket_metadata_configuration(" +
      SqlLiteral(factory, MapLookup(bind.input, "bucket")) +
      ", region := " + SqlLiteral(factory, MapLookup(bind.input, "region")) +
      SecretKwarg(factory, MapLookup(bind.input, "secret"), true) + ")";
  auto rows = RunSQL(context, sql, "aws.system-table destroy");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutputSize(output, 1);
}

void RegisterAdapter(Extension &extension, Factory &factory, const char *name,
                     TableFunction::BindCallback bind,
                     TableFunction::ExecCallback exec) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter(VarcharMapType(factory));
  });
  function.SetBindCallback(bind)
      .SetInitGlobalCallback(AdapterInit)
      .SetExecCallback(exec);
  extension.Register(function);
}

} // namespace

void SystemTablesResource::Register(Extension &extension, Factory &factory) {
  RegisterAdapter(extension, factory, "__aws__system_table__create", CreateBind,
                  CreateFun);
  RegisterAdapter(extension, factory, "__aws__system_table__status", StatusBind,
                  StatusFun);
  RegisterAdapter(extension, factory, "__aws__system_table__list", ListBind,
                  ListFun);
  RegisterAdapter(extension, factory, "__aws__system_table__destroy",
                  DestroyBind, DestroyFun);

  // No resolve: the account is the registry of these tables, and a bucket
  // attaches by ARN without a local name.
  auto type = ExternalResourceType::Create(factory);
  type.SetName(SYSTEM_TABLE_TYPE)
      .SetKind("catalog")
      .SetCreateFunction("__aws__system_table__create")
      .SetStatusFunction("__aws__system_table__status")
      .SetDestroyFunction("__aws__system_table__destroy")
      .SetListFunction("__aws__system_table__list");
  extension.Register(type);
}

} // namespace duckdb_aws
