#include "s3tables_resource.hpp"

#include "utils/utils.hpp"

namespace duckdb_aws {

//! The external-resource type name, also stamped as a tag on every bucket this
//! recipe creates, so s3tables_table_bucket_tags shows which buckets DuckDB
//! made after the process that made them is gone.
static constexpr const char *S3TABLES_TYPE = "aws.s3tables.bucket";
static constexpr const char *RESOURCE_TYPE_TAG =
    "duckdb-external-resource-type";

namespace {

//! Thin native adapters over the public s3tables_* functions, run as SQL on an
//! internal connection — the same shape as
//! src/cloudformation_stack_resource.cpp, so a recipe stays readable as the
//! sequence of calls it is. Nothing here is a SQL macro: the type is registered
//! from C++, so `LOAD aws` is all a user needs.

struct AdapterBindData {
  explicit AdapterBindData(Value input_p) : input(std::move(input_p)) {}
  Value
      input; // params (create/list), handle (status/destroy) or name (resolve)
};

struct AdapterState {
  bool done = false;
};

void AdapterInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<AdapterState>();
}

//! The handle: one key, the ARN. It already encodes partition, region, account
//! and name, so there is nothing to keep in sync — and `list` can emit a
//! byte-identical handle, which is what lets discovery match an
//! externally-listed bucket against a locally managed one.
Value HandleForArn(Factory &factory, const string &arn) {
  return VarcharMap(factory, {{"arn", arn}});
}

string HandleArn(const Value &handle, const char *callback) {
  auto arn = MapLookup(handle, "arn");
  if (arn.empty()) {
    throw InvalidInputException(
        Format("%s: handle is missing 'arn'", callback));
  }
  return arn;
}

void BindAdapterInput(TableFunction::BindInput &input) {
  input.SetBindData<AdapterBindData>(input.GetConstantArgument(0));
}

//===--------------------------------------------------------------------===//
// create(params MAP) -> TABLE(handle MAP)
//
// CreateTableBucket is synchronous, so this returns the handle of a bucket that
// already exists. Params: `name` (defaults to duckdb-<rand>), `region`
// (defaults to the usual resolution order).
//===--------------------------------------------------------------------===//

void CreateBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  input.AddResultColumn("handle",
                        VarcharMapType(input.GetContext().GetFactory()));
}

void CreateFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<AdapterState>();
  if (state.done) {
    return;
  }
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  auto &bind = input.GetBindData<AdapterBindData>();

  auto name = MapLookup(bind.input, "name");
  if (name.empty()) {
    name = "duckdb-" + ShortRandHex();
  }
  auto region = MapLookup(bind.input, "region");
  // The namespace the attached catalog uses as its default schema (created on
  // attach if missing), so that `CREATE TABLE db.t ...` works on a fresh
  // bucket; NAMESPACE '' attaches with no default schema.
  string default_namespace = "default";
  for (auto &entry : MapEntries(bind.input)) {
    if (!entry.first.IsNull() && Lower(GetString(entry.first)) == "namespace") {
      default_namespace =
          entry.second.IsNull() ? string() : GetString(entry.second);
    }
  }

  auto tags = VarcharMap(factory, {{RESOURCE_TYPE_TAG, string(S3TABLES_TYPE)}});

  auto sql = "SELECT handle FROM s3tables_create_table_bucket(" +
             SqlLiteral(factory, name);
  if (!region.empty()) {
    sql += ", region := " + SqlLiteral(factory, region);
  }
  sql += ", tags := " + tags.ToSQLString() + ")";

  auto rows = RunSQL(context, sql, "s3tables create");
  auto &created = ResultCell(rows, 0, 0);
  auto arn = MapLookup(created, "arn");
  // An empty ARN can mean a shadowing SQL macro or a lost response body (e.g. a
  // 2xx PUT). Reject it here rather than passing an unusable handle to status.
  if (arn.empty()) {
    throw IOException(Format("s3tables create: s3tables_create_table_bucket "
                             "returned an empty ARN for '%s'. "
                             "If an AWS create request was sent, "
                             "the bucket may already exist; list it with "
                             "s3tables_table_buckets() and adopt it "
                             "with REGISTER "
                             "EXTERNAL RESOURCE",
                             name));
  }
  auto output = input.GetOutputChunk();
  if (!default_namespace.empty()) {
    SetOutput(
        output, 0, 0,
        VarcharMap(factory, {{"arn", arn}, {"namespace", default_namespace}}));
  } else {
    SetOutput(output, 0, 0, created);
  }
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// status(handle MAP) -> TABLE(state VARCHAR, result MAP)
//
// There is no provisioning to wait for: a table bucket either exists or it does
// not, so a successful GetTableBucket *is* 'ready'. The callback is not
// therefore pointless — it is the adoption path too, since REGISTER EXTERNAL
// RESOURCE skips create and resolves a user-supplied handle through here, and a
// bad ARN has to fail now rather than at first query.
//
// `uri` is the ARN and `attached_db_type` is 'arn': this extension registers
// the "arn" storage extension, so one front door decides how an S3 Tables ARN
// attaches (iceberg with endpoint_type=s3_tables) instead of that knowledge
// being duplicated here. The other keys are ATTACH options for the iceberg
// extension: a fresh table bucket has no namespace, so without them `CREATE
// TABLE db.t ...` on the attached catalog fails for lack of a schema. The
// handle's `namespace` (set at create, NAMESPACE param) becomes the default
// schema, created on attach if missing, and identifiers are lowercased so
// DuckDB's case-insensitive names match what S3 Tables stores.
//===--------------------------------------------------------------------===//

void StatusBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("state", VarcharType(factory));
  input.AddResultColumn("result", VarcharMapType(factory));
}

void StatusFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<AdapterState>();
  if (state.done) {
    return;
  }
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  auto &bind = input.GetBindData<AdapterBindData>();
  auto arn = HandleArn(bind.input, "s3tables status");
  auto default_namespace = MapLookup(bind.input, "namespace");

  string attach_options = "'identifier_case': 'lowercase'";
  if (!default_namespace.empty()) {
    attach_options +=
        ", 'default_schema': " + SqlLiteral(factory, default_namespace) +
        ", 'default_schema_policy': 'create'";
  }
  auto sql =
      "SELECT 'ready' AS state, MAP {'uri': arn, 'attached_db_type': 'arn', " +
      attach_options + "} AS result FROM s3tables_get_table_bucket(" +
      SqlLiteral(factory, arn) + ")";
  auto rows = RunSQL(context, sql, "s3tables status");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutput(output, 1, 0, ResultCell(rows, 0, 1));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// destroy(handle MAP) -> TABLE(status VARCHAR)
//
// DeleteTableBucket only succeeds on an empty bucket. Resource teardown never
// deletes tables or namespaces and never seals the bucket; cascading requires
// an explicit s3tables_delete_table_bucket call with cascade := true.
//===--------------------------------------------------------------------===//

void DestroyBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  input.AddResultColumn("status", VarcharType(input.GetContext().GetFactory()));
}

void DestroyFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<AdapterState>();
  if (state.done) {
    return;
  }
  auto &context = input.GetContext();
  auto &bind = input.GetBindData<AdapterBindData>();
  auto arn = HandleArn(bind.input, "s3tables destroy");

  auto sql = "SELECT status FROM s3tables_delete_table_bucket(" +
             HandleForArn(context.GetFactory(), arn).ToSQLString() +
             ", cascade := false)";
  auto rows = RunSQL(context, sql, "s3tables destroy");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// list(params MAP) -> TABLE(handle MAP, name VARCHAR, reference VARCHAR, state
// VARCHAR, metadata MAP)
//
// Every table bucket in the account, not just the ones DuckDB made — that
// asymmetry with aws.cloudformation.stack (which filters its stacks by
// provenance tag) is the point: for S3 Tables the pre-existing buckets are the
// interesting ones, and this is what makes them show up in SHOW ALL EXTERNAL
// RESOURCES as unmanaged rows ready to be REGISTERed.
//
// An optional `region` param lists one region; otherwise every default region
// is swept in parallel. Regions that answer with an error (S3 Tables is not
// offered everywhere, and opted-out regions deny outright) come back as
// sentinel rows and are dropped here — the framework's list contract has no
// per-row error channel to report them through.
//===--------------------------------------------------------------------===//

struct ListState {
  QueryRows rows;
  idx_t cursor = 0;
  bool ran = false;
};

void ListInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<ListState>();
}

void AddBucketRowColumns(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("handle", VarcharMapType(factory));
  input.AddResultColumn("name", VarcharType(factory));
  input.AddResultColumn("reference", VarcharType(factory));
  input.AddResultColumn("state", VarcharType(factory));
}

void ListBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  AddBucketRowColumns(input);
  input.AddResultColumn("metadata",
                        VarcharMapType(input.GetContext().GetFactory()));
}

//! The columns list and resolve share. A table bucket exists or it does not, so
//! its state is always 'ready'.
const char *BUCKET_ROW_SQL =
    "MAP {'arn': arn} AS handle, name, arn AS reference, 'ready' AS state";

void ListFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<ListState>();
  auto &bind = input.GetBindData<AdapterBindData>();
  auto &context = input.GetContext();

  if (!state.ran) {
    auto region = MapLookup(bind.input, "region");
    string source = region.empty()
                        ? "s3tables_table_buckets()"
                        : "s3tables_table_buckets(" +
                              SqlLiteral(context.GetFactory(), region) + ")";
    auto sql = "SELECT " + string(BUCKET_ROW_SQL) +
               ",     MAP {'region': region, 'name': name, 'type': type, "
               "'created_at': created_at, "
               "            'owner_account_id': owner_account_id} AS metadata "
               "FROM " +
               source + " WHERE error IS NULL";
    state.rows = RunSQL(context, sql, "s3tables list");
    state.ran = true;
  }
  auto output = input.GetOutputChunk();
  EmitRows(state.rows, state.cursor, output);
}

//===--------------------------------------------------------------------===//
// resolve(name VARCHAR) -> TABLE(handle MAP, name VARCHAR, reference VARCHAR,
// state VARCHAR)
//
// The table buckets called `name`, so a bucket seen in SHOW ALL EXTERNAL
// RESOURCES can be REGISTERed by name. There is no get-by-name API and a bucket
// name is only unique within a region, so a bare name filters the sweep and can
// match several; an ARN names one bucket and is fetched directly.
//===--------------------------------------------------------------------===//

void ResolveBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  AddBucketRowColumns(input);
}

void ResolveFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<ListState>();
  auto &bind = input.GetBindData<AdapterBindData>();
  auto &context = input.GetContext();

  if (!state.ran) {
    if (bind.input.IsNull()) {
      throw InvalidInputException(
          "s3tables resolve: the name must not be NULL");
    }
    auto name = GetString(bind.input);
    auto name_sql = SqlLiteral(context.GetFactory(), name);
    string source =
        StartsWith(name, "arn:")
            ? "s3tables_get_table_bucket(" + name_sql + ")"
            : "s3tables_table_buckets() WHERE error IS NULL AND name = " +
                  name_sql;
    state.rows =
        RunSQL(context, "SELECT " + string(BUCKET_ROW_SQL) + " FROM " + source,
               "s3tables resolve");
    state.ran = true;
  }
  auto output = input.GetOutputChunk();
  EmitRows(state.rows, state.cursor, output);
}

void RegisterAdapter(Extension &extension, Factory &factory, const char *name,
                     const LogicalType &parameter_type,
                     TableFunction::BindCallback bind,
                     TableFunction::InitGlobalCallback init,
                     TableFunction::ExecCallback exec) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter(parameter_type);
  });
  function.SetBindCallback(bind).SetInitGlobalCallback(init).SetExecCallback(
      exec);
  extension.Register(function);
}

} // namespace

void S3TablesResource::Register(Extension &extension, Factory &factory) {
  auto map_vv = VarcharMapType(factory);
  RegisterAdapter(extension, factory, "__aws__s3tables__bucket__create", map_vv,
                  CreateBind, AdapterInit, CreateFun);
  RegisterAdapter(extension, factory, "__aws__s3tables__bucket__status", map_vv,
                  StatusBind, AdapterInit, StatusFun);
  RegisterAdapter(extension, factory, "__aws__s3tables__bucket__destroy",
                  map_vv, DestroyBind, AdapterInit, DestroyFun);
  RegisterAdapter(extension, factory, "__aws__s3tables__bucket__list", map_vv,
                  ListBind, ListInit, ListFun);
  RegisterAdapter(extension, factory, "__aws__s3tables__bucket__resolve",
                  VarcharType(factory), ResolveBind, ListInit, ResolveFun);

  auto type = ExternalResourceType::Create(factory);
  type.SetName(S3TABLES_TYPE)
      .SetKind("catalog")
      .SetCreateFunction("__aws__s3tables__bucket__create")
      .SetStatusFunction("__aws__s3tables__bucket__status")
      .SetDestroyFunction("__aws__s3tables__bucket__destroy")
      .SetResolveFunction("__aws__s3tables__bucket__resolve")
      .SetListFunction("__aws__s3tables__bucket__list");
  extension.Register(type);
}

} // namespace duckdb_aws
