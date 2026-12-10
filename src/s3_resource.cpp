#include "s3_resource.hpp"

namespace duckdb_aws {

//! The external-resource type name, also stamped as a tag on every bucket this
//! recipe creates, so s3_bucket_tags shows which buckets DuckDB made after the
//! process that made them is gone.
static constexpr const char *S3_BUCKET_TYPE = "aws.s3.bucket";
static constexpr const char *RESOURCE_TYPE_TAG =
    "duckdb-external-resource-type";

namespace {

//! Thin native adapters over the public s3_* functions, run as SQL on an
//! internal connection: the same shape as s3tables_resource.cpp, so a recipe
//! reads as the sequence of calls it is.

struct AdapterBindData {
  explicit AdapterBindData(Value input_p) : input(std::move(input_p)) {}
  Value input; // params (create/list) or handle (status/destroy)
};

struct AdapterState {
  bool done = false;
};

void AdapterInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<AdapterState>();
}

//! The handle is `name` plus `region`: an S3 bucket ARN carries no region, and
//! every call after create needs one to start from. `list` emits the same two
//! keys, so discovery can match an externally-listed bucket against a locally
//! managed one.
Value HandleFor(Factory &factory, const string &name, const string &region) {
  return VarcharMap(
      factory, {{"name", name},
                {"region", region.empty() ? std::nullopt
                                          : std::optional<string>(region)}});
}

//! Rebuild the handle from the two keys the s3_* functions read, refusing one
//! without a name before any AWS call.
Value CheckedHandle(Factory &factory, const Value &handle,
                    const char *callback) {
  auto name = MapLookup(handle, "name");
  if (name.empty()) {
    throw InvalidInputException(
        Format("%s: handle is missing 'name'", callback));
  }
  return HandleFor(factory, name, MapLookup(handle, "region"));
}

void BindAdapterInput(TableFunction::BindInput &input) {
  input.SetBindData<AdapterBindData>(input.GetConstantArgument(0));
}

//===--------------------------------------------------------------------===//
// create(params MAP) -> TABLE(handle MAP)
//
// CreateBucket is synchronous, so this returns the handle of a bucket that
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

  auto tags =
      VarcharMap(factory, {{RESOURCE_TYPE_TAG, string(S3_BUCKET_TYPE)}});

  auto sql = "SELECT handle FROM s3_create_bucket(" + SqlLiteral(factory, name);
  if (!region.empty()) {
    sql += ", region := " + SqlLiteral(factory, region);
  }
  sql += ", tags := " + tags.ToSQLString() + ")";

  auto rows = RunSQL(context, sql, "s3 create");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// status(handle MAP) -> TABLE(state VARCHAR, result MAP)
//
// There is no provisioning to wait for: a bucket either exists or it does not,
// so a successful HeadBucket *is* 'ready'. This is also the adoption path:
// REGISTER EXTERNAL RESOURCE skips create and resolves a user-supplied handle
// through here, so a wrong name has to fail now. The `uri` is what a DuckDB
// reader puts in front of a key; nothing attaches a bucket, so there is no
// `attached_db_type`.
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
  auto &bind = input.GetBindData<AdapterBindData>();
  auto handle = CheckedHandle(context.GetFactory(), bind.input, "s3 status");

  auto sql = "SELECT 'ready' AS state, "
             "MAP {'uri': 's3://' || name || '/', 'arn': arn, 'region': "
             "region} AS result "
             "FROM s3_get_bucket(" +
             handle.ToSQLString() + ")";
  auto rows = RunSQL(context, sql, "s3 status");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutput(output, 1, 0, ResultCell(rows, 0, 1));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// destroy(handle MAP) -> TABLE(status VARCHAR)
//
// DeleteBucket only succeeds on an empty bucket. Resource teardown never
// empties a bucket; deleting its contents requires an explicit s3_delete_bucket
// call with cascade := true.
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
  auto handle = CheckedHandle(context.GetFactory(), bind.input, "s3 destroy");

  auto sql = "SELECT status FROM s3_delete_bucket(" + handle.ToSQLString() +
             ", cascade := false)";
  auto rows = RunSQL(context, sql, "s3 destroy");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// list(params MAP) -> TABLE(handle MAP, reference VARCHAR, state VARCHAR,
// metadata MAP)
//
// Every bucket the account owns, not just the ones DuckDB made: the
// pre-existing buckets are the interesting ones, and this is what makes them
// show up in SHOW ALL EXTERNAL RESOURCES as unmanaged rows ready to be
// REGISTERed. An optional `region` param filters to one region.
//===--------------------------------------------------------------------===//

struct ListState {
  QueryRows rows;
  idx_t cursor = 0;
  bool ran = false;
};

void ListInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<ListState>();
}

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
  auto &state = input.GetGlobalState<ListState>();
  auto &bind = input.GetBindData<AdapterBindData>();
  auto &context = input.GetContext();

  if (!state.ran) {
    auto region = MapLookup(bind.input, "region");
    string source = region.empty()
                        ? "s3_buckets()"
                        : "s3_buckets(region := " +
                              SqlLiteral(context.GetFactory(), region) + ")";
    auto sql = "SELECT MAP {'name': name, 'region': region} AS handle, name, "
               "'s3://' || name || '/' AS reference, "
               "       'ready' AS state, "
               "       MAP {'region': region, 'created_at': "
               "created_at::VARCHAR} AS metadata "
               "FROM " +
               source;
    state.rows = RunSQL(context, sql, "s3 list");
    state.ran = true;
  }

  auto output = input.GetOutputChunk();
  EmitRows(state.rows, state.cursor, output);
}

void RegisterAdapter(Extension &extension, Factory &factory, const char *name,
                     TableFunction::BindCallback bind,
                     TableFunction::InitGlobalCallback init,
                     TableFunction::ExecCallback exec) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter(VarcharMapType(factory));
  });
  function.SetBindCallback(bind).SetInitGlobalCallback(init).SetExecCallback(
      exec);
  extension.Register(function);
}

} // namespace

void S3Resource::Register(Extension &extension, Factory &factory) {
  RegisterAdapter(extension, factory, "__aws__s3__bucket__create", CreateBind,
                  AdapterInit, CreateFun);
  RegisterAdapter(extension, factory, "__aws__s3__bucket__status", StatusBind,
                  AdapterInit, StatusFun);
  RegisterAdapter(extension, factory, "__aws__s3__bucket__destroy", DestroyBind,
                  AdapterInit, DestroyFun);
  RegisterAdapter(extension, factory, "__aws__s3__bucket__list", ListBind,
                  ListInit, ListFun);

  auto type = ExternalResourceType::Create(factory);
  type.SetName(S3_BUCKET_TYPE)
      .SetKind("storage")
      .SetCreateFunction("__aws__s3__bucket__create")
      .SetStatusFunction("__aws__s3__bucket__status")
      .SetDestroyFunction("__aws__s3__bucket__destroy")
      .SetListFunction("__aws__s3__bucket__list");
  extension.Register(type);
}

} // namespace duckdb_aws
