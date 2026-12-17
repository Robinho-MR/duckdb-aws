#include "s3tables_functions.hpp"
#include "aws_client.hpp"
#include "aws_http_client.hpp"
#include "utils/utils.hpp"

#include <aws/core/utils/DateTime.h>
#include <aws/s3tables/S3TablesClient.h>
#include <aws/s3tables/model/CreateTableBucketRequest.h>
#include <aws/s3tables/model/DeleteNamespaceRequest.h>
#include <aws/s3tables/model/DeleteTableBucketPolicyRequest.h>
#include <aws/s3tables/model/DeleteTableBucketRequest.h>
#include <aws/s3tables/model/DeleteTableRequest.h>
#include <aws/s3tables/model/GetTableBucketPolicyRequest.h>
#include <aws/s3tables/model/GetTableBucketRequest.h>
#include <aws/s3tables/model/GetTableMetadataLocationRequest.h>
#include <aws/s3tables/model/ListNamespacesRequest.h>
#include <aws/s3tables/model/ListTableBucketsRequest.h>
#include <aws/s3tables/model/ListTablesRequest.h>
#include <aws/s3tables/model/ListTagsForResourceRequest.h>
#include <aws/s3tables/model/PutTableBucketPolicyRequest.h>
#include <aws/s3tables/model/TableBucketType.h>
#include <aws/s3tables/model/TableType.h>
#include <aws/s3tables/model/TagResourceRequest.h>

#include <memory>

namespace duckdb_aws {

namespace {

//! See the identically-named helper in cloudformation_functions.cpp: copying by
//! range is exact whether or not the SDK was built with
//! USE_AWS_MEMORY_MANAGEMENT.
string FromAws(const Aws::String &s) { return {s.data(), s.size()}; }

string IsoTime(const Aws::Utils::DateTime &dt) {
  return FromAws(dt.ToGmtString(Aws::Utils::DateFormat::ISO_8601));
}

//===--------------------------------------------------------------------===//
// Shared plumbing
//===--------------------------------------------------------------------===//

//! A table bucket ARN, split into the parts the API and the client config need:
//! arn:<partition>:s3tables:<region>:<account>:bucket/<name>
struct TableBucketArn {
  string raw;
  string region;
  string account_id;
  string name;
};

//! Parse and validate a table bucket ARN. Deliberately stricter than
//! arn_storage.cpp's generic ParseArn: every one of these functions needs the
//! region (to build the client) and can only act on a *bucket* resource, so a
//! table ARN or a foreign service is rejected up front with a message naming
//! the function, rather than surfacing later as an opaque AWS error.
TableBucketArn ParseTableBucketArn(const string &arn, const string &fn_name) {
  auto parts = Split(arn, ':');
  // arn : partition : service : region : account : resource — the resource may
  // itself contain ':'
  if (parts.size() < 6 || parts[0] != "arn") {
    throw InvalidInputException(Format(
        "%s: expected a table bucket ARN of the form "
        "'arn:<partition>:s3tables:<region>:<account>:bucket/<name>', got '%s'",
        fn_name, arn));
  }
  if (Lower(parts[2]) != "s3tables") {
    throw InvalidInputException(
        Format("%s: '%s' is an ARN for service '%s', not 's3tables'", fn_name,
               arn, parts[2]));
  }
  TableBucketArn result;
  result.raw = arn;
  result.region = parts[3];
  result.account_id = parts[4];
  if (result.region.empty()) {
    throw InvalidInputException(Format(
        "%s: table bucket ARN '%s' does not specify a region", fn_name, arn));
  }

  static const string prefix = "bucket/";
  auto resource = parts[5];
  if (!StartsWith(resource, prefix) || resource.size() == prefix.size()) {
    throw InvalidInputException(Format("%s: expected a table *bucket* ARN "
                                       "(resource 'bucket/<name>'), got '%s'",
                                       fn_name, arn));
  }
  result.name = resource.substr(prefix.size());
  // A table ARN is '<bucket-arn>/table/<id>' — same resource prefix, so catch
  // it here rather than silently treating the whole tail as a bucket name.
  if (result.name.find('/') != string::npos) {
    throw InvalidInputException(Format(
        "%s: '%s' names an object inside a table bucket, not the bucket itself",
        fn_name, arn));
  }
  return result;
}

//! Credentials for an S3 Tables call, resolved exactly as the cloudformation_*
//! functions and ATTACH of an s3tables ARN do, so browsing and attaching never
//! disagree: a named `secret` must resolve; unnamed, the explicit AWS secret
//! whose scope matches, else the default credential-chain secret. FindAwsSecret
//! throws when it finds nothing.
std::shared_ptr<Aws::Auth::AWSCredentialsProvider>
ResolveProvider(Context &context, const string &secret_name) {
  auto secret = FindAwsSecret(context, secret_name);
  return CredentialsProviderFromSecret(secret, "S3Tables");
}

Aws::S3Tables::S3TablesClient
MakeClient(const std::shared_ptr<Aws::Auth::AWSCredentialsProvider> &provider,
           const string &region) {
  auto cfg = BuildClientConfigWithCa();
  cfg.region = region.c_str();
  return Aws::S3Tables::S3TablesClient(provider, cfg);
}

//! Uniform "the AWS call failed" error. The exception name is kept because it
//! is what distinguishes the cases callers act on (NotFoundException vs
//! AccessDeniedException vs ConflictException).
template <class OUTCOME>
[[noreturn]] void ThrowAwsError(const char *call, const OUTCOME &outcome) {
  const auto &err = outcome.GetError();
  throw IOException(Format("S3 Tables %s failed: %s - %s", call,
                           FromAws(err.GetExceptionName()),
                           FromAws(err.GetMessage())));
}

//! Read the optional `secret` named parameter shared by every function here.
string SecretParam(FunctionBindInput &input) {
  auto value = NamedArgument(input, "secret");
  if (value && !value->IsNull()) {
    return GetString(*value);
  }
  return string();
}

bool BoolParam(FunctionBindInput &input, const char *key, bool default_value) {
  auto value = NamedArgument(input, key);
  if (value && !value->IsNull()) {
    return value->Get<bool>();
  }
  return default_value;
}

//! S3 Tables namespaces are a list in the API but single-level in the service
//! today. Joining with
//! '.' keeps one VARCHAR column that reads like the schema name it becomes once
//! attached, and is what every other API here wants back as the `namespace`
//! argument.
string JoinNamespace(const Aws::Vector<Aws::String> &parts) {
  vector<string> converted;
  for (auto &p : parts) {
    converted.push_back(FromAws(p));
  }
  return Join(converted, ".");
}

void AddVarcharColumns(TableFunction::BindInput &input,
                       std::initializer_list<const char *> columns) {
  auto varchar = VarcharType(input.GetContext().GetFactory());
  for (auto &column : columns) {
    input.AddResultColumn(column, varchar);
  }
}

//! The table bucket ARN in argument 0, which must not be NULL.
TableBucketArn BindArn(TableFunction::BindInput &input, const char *fn_name) {
  auto value = input.GetConstantArgument(0);
  if (value.IsNull()) {
    throw InvalidInputException(
        Format("%s: the table bucket ARN must not be NULL", fn_name));
  }
  return ParseTableBucketArn(GetString(value), fn_name);
}

//===--------------------------------------------------------------------===//
// s3tables_table_buckets([region | region_list])
//
// ListTableBuckets, paginated. Three overloads mirroring
// cloudformation_describe_stacks: no argument sweeps the default regions in
// parallel, a single VARCHAR is one region (its error is thrown), a
// LIST(VARCHAR) is those regions in parallel. S3 Tables is not offered in every
// region, so a sweep *will* hit regions that answer with an error - those
// become one sentinel row each (region + error set, everything else NULL)
// instead of failing the whole listing.
//===--------------------------------------------------------------------===//

struct TableBucketRow {
  string region;
  string arn;
  string name;
  string owner_account_id;
  string table_bucket_id;
  string type;
  string created_at;
  string error;
};

void ListRegionTableBuckets(
    const InstanceRef &instance,
    const std::shared_ptr<Aws::Auth::AWSCredentialsProvider> &provider,
    const string &region, vector<TableBucketRow> &out) {
  // Fan-out threads do not inherit the caller's AwsInstanceBinding, so bind
  // here; see the same in DescribeRegionStacks.
  AwsInstanceBinding aws_binding(instance);
  auto client = MakeClient(provider, region);

  Aws::String token;
  do {
    Aws::S3Tables::Model::ListTableBucketsRequest req;
    if (!token.empty()) {
      req.SetContinuationToken(token);
    }
    auto outcome = client.ListTableBuckets(req);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("ListTableBuckets", outcome);
    }
    const auto &res = outcome.GetResult();
    for (const auto &bucket : res.GetTableBuckets()) {
      TableBucketRow row;
      row.region = region;
      row.arn = FromAws(bucket.GetArn());
      row.name = FromAws(bucket.GetName());
      row.owner_account_id = FromAws(bucket.GetOwnerAccountId());
      row.table_bucket_id = FromAws(bucket.GetTableBucketId());
      row.type = FromAws(Aws::S3Tables::Model::TableBucketTypeMapper::
                             GetNameForTableBucketType(bucket.GetType()));
      row.created_at = IsoTime(bucket.GetCreatedAt());
      out.push_back(std::move(row));
    }
    token = res.GetContinuationToken();
  } while (!token.empty());
}

//! One region's listing as a parallel task. It catches its own error, so one
//! region's failure becomes its sentinel row rather than aborting the whole
//! sweep — see the same pattern in cloudformation_functions.cpp.
void ListRegionTask(
    const InstanceRef &instance,
    const std::shared_ptr<Aws::Auth::AWSCredentialsProvider> &provider,
    const string &region, vector<TableBucketRow> &slot) {
  auto emit_error = [&](const string &message) {
    slot.clear();
    TableBucketRow err;
    err.region = region;
    err.error = message;
    slot.push_back(std::move(err));
  };
  try {
    ListRegionTableBuckets(instance, provider, region, slot);
  } catch (const std::exception &e) {
    emit_error(EngineErrorText(e));
  } catch (...) {
    emit_error("unknown error");
  }
}

struct TableBucketsBindData {
  vector<string> regions;
  bool throw_on_region_error =
      false; // true only for the single-VARCHAR overload
  string secret_name;
};

struct TableBucketsState {
  //! One slot per region, filled by the fan-out tasks
  vector<vector<TableBucketRow>> slots;
  vector<TableBucketRow> rows;
  idx_t cursor = 0;
  bool ran = false;
};

void TableBucketsInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<TableBucketsState>();
}

void TableBucketsBind(TableFunction::BindInput &input) {
  TableBucketsBindData result;
  result.secret_name = SecretParam(input);

  if (input.GetArgumentCounts().positional_fixed == 0) {
    result.regions = GetDefaultAwsRegions();
  } else if (input.GetArgType(0).GetTypeId() == LogicalTypeId::LIST) {
    auto list = input.GetConstantArgument(0);
    if (list.IsNull()) {
      throw InvalidInputException(
          "s3tables_table_buckets: region list must not be NULL");
    }
    for (auto &child : ListElements(list)) {
      if (child.IsNull()) {
        continue;
      }
      auto r = GetString(child);
      if (!r.empty()) {
        result.regions.push_back(r);
      }
    }
    if (result.regions.empty()) {
      throw InvalidInputException(
          "s3tables_table_buckets: region list must not be empty");
    }
  } else {
    auto region = input.GetConstantArgument(0);
    if (region.IsNull()) {
      throw InvalidInputException(
          "s3tables_table_buckets: region must not be NULL");
    }
    auto r = GetString(region);
    if (r.empty()) {
      throw InvalidInputException(
          "s3tables_table_buckets: region must not be empty");
    }
    result.regions.push_back(r);
    result.throw_on_region_error = true;
  }

  AddVarcharColumns(input, {"region", "arn", "name", "owner_account_id",
                            "table_bucket_id", "type", "created_at", "error"});
  input.SetBindData<TableBucketsBindData>(std::move(result));
}

void TableBucketsFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  auto instance = context.GetInstanceRef();
  AwsInstanceBinding aws_binding(instance);
  auto &data = input.GetBindData<TableBucketsBindData>();
  auto &state = input.GetGlobalState<TableBucketsState>();

  if (!state.ran) {
    if (data.throw_on_region_error) {
      auto provider = ResolveProvider(context, data.secret_name);
      ListRegionTableBuckets(instance, provider, data.regions[0], state.rows);
    } else if (state.slots.empty()) {
      // One task per region on the engine's scheduler; the scan is invoked
      // again once they have all run. `slots` is sized once, so the tasks'
      // references into it stay valid.
      auto provider = ResolveProvider(context, data.secret_name);
      state.slots.resize(data.regions.size());
      for (idx_t i = 0; i < data.regions.size(); i++) {
        auto &slot = state.slots[i];
        auto region = data.regions[i];
        input.AddTask([instance, provider, region, &slot]() {
          ListRegionTask(instance, provider, region, slot);
        });
      }
      return;
    } else {
      for (auto &slot : state.slots) {
        for (auto &row : slot) {
          state.rows.push_back(std::move(row));
        }
      }
      state.slots.clear();
    }
    state.ran = true;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min<idx_t>(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    auto &r = state.rows[state.cursor + i];
    // arn is always set for a real bucket and empty on an error sentinel, so
    // empty -> NULL distinguishes the two row kinds without a separate flag
    // column.
    SetOutput(output, 0, i, VarcharValue(factory, r.region));
    SetOutput(output, 1, i, VarcharOrNull(factory, r.arn));
    SetOutput(output, 2, i, VarcharOrNull(factory, r.name));
    SetOutput(output, 3, i, VarcharOrNull(factory, r.owner_account_id));
    SetOutput(output, 4, i, VarcharOrNull(factory, r.table_bucket_id));
    SetOutput(output, 5, i, VarcharOrNull(factory, r.type));
    SetOutput(output, 6, i, VarcharOrNull(factory, r.created_at));
    SetOutput(output, 7, i, VarcharOrNull(factory, r.error));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

//===--------------------------------------------------------------------===//
// s3tables_namespaces(table_bucket_arn)
//
// ListNamespaces, paginated. A namespace is what a schema of the attached
// catalog maps to.
//===--------------------------------------------------------------------===//

struct NamespaceRow {
  string namespace_name;
  string namespace_id;
  string created_at;
  string created_by;
  string owner_account_id;
};

void ListAllNamespaces(Aws::S3Tables::S3TablesClient &client,
                       const string &bucket_arn, vector<NamespaceRow> &out) {
  Aws::String token;
  do {
    Aws::S3Tables::Model::ListNamespacesRequest req;
    req.SetTableBucketARN(bucket_arn.c_str());
    if (!token.empty()) {
      req.SetContinuationToken(token);
    }
    auto outcome = client.ListNamespaces(req);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("ListNamespaces", outcome);
    }
    const auto &res = outcome.GetResult();
    for (const auto &ns : res.GetNamespaces()) {
      NamespaceRow row;
      row.namespace_name = JoinNamespace(ns.GetNamespace());
      row.namespace_id = FromAws(ns.GetNamespaceId());
      row.created_at = IsoTime(ns.GetCreatedAt());
      row.created_by = FromAws(ns.GetCreatedBy());
      row.owner_account_id = FromAws(ns.GetOwnerAccountId());
      out.push_back(std::move(row));
    }
    token = res.GetContinuationToken();
  } while (!token.empty());
}

struct ArnBindData {
  TableBucketArn arn;
  string namespace_filter;
  string secret_name;
};

struct NamespacesState {
  vector<NamespaceRow> rows;
  idx_t cursor = 0;
  bool ran = false;
};

void NamespacesInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<NamespacesState>();
}

void NamespacesBind(TableFunction::BindInput &input) {
  ArnBindData result;
  result.arn = BindArn(input, "s3tables_namespaces");
  result.secret_name = SecretParam(input);
  AddVarcharColumns(input, {"namespace", "namespace_id", "created_at",
                            "created_by", "owner_account_id"});
  input.SetBindData<ArnBindData>(std::move(result));
}

void NamespacesFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<ArnBindData>();
  auto &state = input.GetGlobalState<NamespacesState>();

  if (!state.ran) {
    auto provider = ResolveProvider(context, data.secret_name);
    auto client = MakeClient(provider, data.arn.region);
    ListAllNamespaces(client, data.arn.raw, state.rows);
    state.ran = true;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min<idx_t>(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    auto &r = state.rows[state.cursor + i];
    SetOutput(output, 0, i, VarcharValue(factory, r.namespace_name));
    SetOutput(output, 1, i, VarcharOrNull(factory, r.namespace_id));
    SetOutput(output, 2, i, VarcharOrNull(factory, r.created_at));
    SetOutput(output, 3, i, VarcharOrNull(factory, r.created_by));
    SetOutput(output, 4, i, VarcharOrNull(factory, r.owner_account_id));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

//===--------------------------------------------------------------------===//
// s3tables_tables(table_bucket_arn [, namespace])
//
// ListTables. With a namespace it is one paginated call; without, every
// namespace is enumerated first and then listed in turn (the API has no
// all-namespaces form).
//===--------------------------------------------------------------------===//

struct TableRow {
  string namespace_name;
  string name;
  string type;
  string table_arn;
  string created_at;
  string modified_at;
  string managed_by_service;
  string namespace_id;
};

void ListNamespaceTables(Aws::S3Tables::S3TablesClient &client,
                         const string &bucket_arn, const string &ns,
                         vector<TableRow> &out) {
  Aws::String token;
  do {
    Aws::S3Tables::Model::ListTablesRequest req;
    req.SetTableBucketARN(bucket_arn.c_str());
    req.SetNamespace(ns.c_str());
    if (!token.empty()) {
      req.SetContinuationToken(token);
    }
    auto outcome = client.ListTables(req);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("ListTables", outcome);
    }
    const auto &res = outcome.GetResult();
    for (const auto &table : res.GetTables()) {
      TableRow row;
      row.namespace_name = JoinNamespace(table.GetNamespace());
      row.name = FromAws(table.GetName());
      row.type =
          FromAws(Aws::S3Tables::Model::TableTypeMapper::GetNameForTableType(
              table.GetType()));
      row.table_arn = FromAws(table.GetTableARN());
      row.created_at = IsoTime(table.GetCreatedAt());
      row.modified_at = IsoTime(table.GetModifiedAt());
      row.managed_by_service = FromAws(table.GetManagedByService());
      row.namespace_id = FromAws(table.GetNamespaceId());
      out.push_back(std::move(row));
    }
    token = res.GetContinuationToken();
  } while (!token.empty());
}

//! Every table in the bucket, or just one namespace's when `ns_filter` is set.
void ListBucketTables(Aws::S3Tables::S3TablesClient &client,
                      const string &bucket_arn, const string &ns_filter,
                      vector<TableRow> &out) {
  if (!ns_filter.empty()) {
    ListNamespaceTables(client, bucket_arn, ns_filter, out);
    return;
  }
  vector<NamespaceRow> namespaces;
  ListAllNamespaces(client, bucket_arn, namespaces);
  for (auto &ns : namespaces) {
    ListNamespaceTables(client, bucket_arn, ns.namespace_name, out);
  }
}

struct TablesState {
  vector<TableRow> rows;
  idx_t cursor = 0;
  bool ran = false;
};

void TablesInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<TablesState>();
}

void TablesBind(TableFunction::BindInput &input) {
  ArnBindData result;
  result.arn = BindArn(input, "s3tables_tables");
  if (input.GetArgumentCounts().positional_fixed > 1) {
    auto ns = input.GetConstantArgument(1);
    if (ns.IsNull()) {
      throw InvalidInputException(
          "s3tables_tables: the namespace must not be NULL");
    }
    result.namespace_filter = GetString(ns);
    if (result.namespace_filter.empty()) {
      throw InvalidInputException(
          "s3tables_tables: the namespace must not be empty");
    }
  }
  result.secret_name = SecretParam(input);
  AddVarcharColumns(input,
                    {"namespace", "name", "type", "table_arn", "created_at",
                     "modified_at", "managed_by_service", "namespace_id"});
  input.SetBindData<ArnBindData>(std::move(result));
}

void TablesFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<ArnBindData>();
  auto &state = input.GetGlobalState<TablesState>();

  if (!state.ran) {
    auto provider = ResolveProvider(context, data.secret_name);
    auto client = MakeClient(provider, data.arn.region);
    ListBucketTables(client, data.arn.raw, data.namespace_filter, state.rows);
    state.ran = true;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min<idx_t>(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    auto &r = state.rows[state.cursor + i];
    SetOutput(output, 0, i, VarcharValue(factory, r.namespace_name));
    SetOutput(output, 1, i, VarcharValue(factory, r.name));
    SetOutput(output, 2, i, VarcharOrNull(factory, r.type));
    SetOutput(output, 3, i, VarcharOrNull(factory, r.table_arn));
    SetOutput(output, 4, i, VarcharOrNull(factory, r.created_at));
    SetOutput(output, 5, i, VarcharOrNull(factory, r.modified_at));
    SetOutput(output, 6, i, VarcharOrNull(factory, r.managed_by_service));
    SetOutput(output, 7, i, VarcharOrNull(factory, r.namespace_id));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

//===--------------------------------------------------------------------===//
// s3tables_create_table_bucket(name [, region := , dry_run := ])
//
// CreateTableBucket is synchronous: it returns the ARN of a bucket that exists.
// The `handle` column is the MAP the external-resource framework would carry —
// a single 'arn' key, because the ARN already encodes partition, region,
// account and name, and a handle with redundant fields cannot drift out of sync
// with what a listing returns.
//===--------------------------------------------------------------------===//

struct CreateBucketBindData {
  string name;
  string region;
  string secret_name;
  vector<std::pair<string, string>> tags;
  bool dry_run = false;
};

struct OnceState {
  bool done = false;
};

void OnceInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<OnceState>();
}

void CreateBucketBind(TableFunction::BindInput &input) {
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  CreateBucketBindData result;
  auto name = input.GetConstantArgument(0);
  if (name.IsNull()) {
    throw InvalidInputException(
        "s3tables_create_table_bucket: the bucket name must not be NULL");
  }
  result.name = GetString(name);
  if (result.name.empty()) {
    throw InvalidInputException(
        "s3tables_create_table_bucket: the bucket name must not be empty");
  }
  result.secret_name = SecretParam(input);
  result.dry_run = BoolParam(input, "dry_run", false);
  auto region = NamedArgument(input, "region");
  if (region && !region->IsNull()) {
    result.region = GetString(*region);
  }
  auto tags = NamedArgument(input, "tags");
  if (tags && !tags->IsNull()) {
    for (auto &entry : MapEntries(*tags)) {
      if (entry.first.IsNull()) {
        continue;
      }
      result.tags.emplace_back(GetString(entry.first),
                               entry.second.IsNull() ? string()
                                                     : GetString(entry.second));
    }
  }
  // Unlike cloudformation_create_stack (where region is mandatory), fall back
  // to the usual resolution order — an s3tables user has normally already set a
  // region for the S3 secret.
  if (result.region.empty()) {
    result.region = ResolveAwsRegion(context, "", "");
  }
  if (result.region.empty()) {
    throw InvalidInputException("s3tables_create_table_bucket: no region — "
                                "pass region := (the REGION option of an "
                                "'aws.s3tables.bucket' external resource) or "
                                "set s3_region / AWS_REGION");
  }

  input.AddResultColumn("handle", VarcharMapType(factory));
  AddVarcharColumns(input, {"arn", "name", "region"});
  input.SetBindData<CreateBucketBindData>(std::move(result));
}

Value HandleForArn(Factory &factory, const string &arn) {
  return VarcharMap(factory, {{"arn", arn}});
}

void CreateBucketFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<CreateBucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();

  string arn;
  if (data.dry_run) {
    // Nothing above this point mutates; stop here and leave the ARN NULL, since
    // no bucket exists to name (the same contract cloudformation_create_stack's
    // dry_run has).
    state.done = true;
    SetOutputNull(output, 0, 0);
    SetOutputNull(output, 1, 0);
    SetOutput(output, 2, 0, VarcharValue(factory, data.name));
    SetOutput(output, 3, 0, VarcharValue(factory, data.region));
    SetOutputSize(output, 1);
    return;
  }

  auto provider = ResolveProvider(context, data.secret_name);
  auto client = MakeClient(provider, data.region);
  Aws::S3Tables::Model::CreateTableBucketRequest req;
  req.SetName(data.name.c_str());
  // Provenance, so a bucket can say what made it long after this instance is
  // gone — the external-resource manager's own view of "managed" is in-memory
  // and dies with the process. Caller-supplied tags win, so a recipe can stamp
  // its own resource-type tag.
  Aws::Map<Aws::String, Aws::String> tags;
  tags["created-by"] = "duckdb";
  tags["duckdb-version"] = LibraryVersion();
  for (auto &tag : data.tags) {
    tags[tag.first.c_str()] = tag.second.c_str();
  }
  req.SetTags(tags);
  auto outcome = client.CreateTableBucket(req);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("CreateTableBucket", outcome);
  }
  arn = FromAws(outcome.GetResult().GetArn());

  SetOutput(output, 0, 0, HandleForArn(factory, arn));
  SetOutput(output, 1, 0, VarcharValue(factory, arn));
  SetOutput(output, 2, 0, VarcharValue(factory, data.name));
  SetOutput(output, 3, 0, VarcharValue(factory, data.region));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// s3tables_get_table_bucket(table_bucket_arn)
//
// GetTableBucket: the singular of s3tables_table_buckets, and the cheapest
// "does this exist and can I reach it" probe there is — which is what the
// resource recipe's status callback needs.
//===--------------------------------------------------------------------===//

void GetBucketBind(TableFunction::BindInput &input) {
  ArnBindData result;
  result.arn = BindArn(input, "s3tables_get_table_bucket");
  result.secret_name = SecretParam(input);
  AddVarcharColumns(input, {"arn", "name", "region", "owner_account_id",
                            "table_bucket_id", "type", "created_at"});
  input.SetBindData<ArnBindData>(std::move(result));
}

void GetBucketFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<ArnBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  auto provider = ResolveProvider(context, data.secret_name);
  auto client = MakeClient(provider, data.arn.region);
  Aws::S3Tables::Model::GetTableBucketRequest req;
  req.SetTableBucketARN(data.arn.raw.c_str());
  auto outcome = client.GetTableBucket(req);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("GetTableBucket", outcome);
  }
  const auto &res = outcome.GetResult();
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, VarcharValue(factory, FromAws(res.GetArn())));
  SetOutput(output, 1, 0, VarcharValue(factory, FromAws(res.GetName())));
  SetOutput(output, 2, 0, VarcharValue(factory, data.arn.region));
  SetOutput(output, 3, 0,
            VarcharValue(factory, FromAws(res.GetOwnerAccountId())));
  SetOutput(output, 4, 0,
            VarcharValue(factory, FromAws(res.GetTableBucketId())));
  SetOutput(
      output, 5, 0,
      VarcharValue(factory,
                   FromAws(Aws::S3Tables::Model::TableBucketTypeMapper::
                               GetNameForTableBucketType(res.GetType()))));
  SetOutput(output, 6, 0, VarcharValue(factory, IsoTime(res.GetCreatedAt())));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// s3tables_table_metadata_location(table_bucket_arn, namespace, name)
//
// GetTableMetadataLocation: where the table's current Iceberg metadata file is,
// which is all an Iceberg reader needs to scan it without going through a
// catalog. The system tables of the aws-* buckets are read this way (see
// aws_system_table).
//===--------------------------------------------------------------------===//

struct MetadataLocationBindData {
  TableBucketArn arn;
  string namespace_name;
  string name;
  string secret_name;
};

void MetadataLocationBind(TableFunction::BindInput &input) {
  MetadataLocationBindData result;
  for (idx_t i = 0; i < 3; i++) {
    if (input.GetConstantArgument(i).IsNull()) {
      throw InvalidInputException(
          "s3tables_table_metadata_location: arguments must not be NULL");
    }
  }
  result.arn = ParseTableBucketArn(GetString(input.GetConstantArgument(0)),
                                   "s3tables_table_metadata_location");
  result.namespace_name = GetString(input.GetConstantArgument(1));
  result.name = GetString(input.GetConstantArgument(2));
  if (result.namespace_name.empty() || result.name.empty()) {
    throw InvalidInputException("s3tables_table_metadata_location: the "
                                "namespace and name must not be empty");
  }
  result.secret_name = SecretParam(input);
  AddVarcharColumns(
      input, {"metadata_location", "warehouse_location", "version_token"});
  input.SetBindData<MetadataLocationBindData>(std::move(result));
}

void MetadataLocationFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<MetadataLocationBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  auto provider = ResolveProvider(context, data.secret_name);
  auto client = MakeClient(provider, data.arn.region);
  Aws::S3Tables::Model::GetTableMetadataLocationRequest req;
  req.SetTableBucketARN(data.arn.raw.c_str());
  req.SetNamespace(data.namespace_name.c_str());
  req.SetName(data.name.c_str());
  auto outcome = client.GetTableMetadataLocation(req);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("GetTableMetadataLocation", outcome);
  }
  const auto &res = outcome.GetResult();
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0,
            VarcharOrNull(factory, FromAws(res.GetMetadataLocation())));
  SetOutput(output, 1, 0,
            VarcharValue(factory, FromAws(res.GetWarehouseLocation())));
  SetOutput(output, 2, 0,
            VarcharValue(factory, FromAws(res.GetVersionToken())));
  SetOutputSize(output, 1);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// s3tables_table_bucket_tags(table_bucket_arn)
//
// ListTagsForResource as (key, value) rows. Tags are how a table bucket carries
// provenance that outlives the process — see the resource-type tag the s3tables
// recipe stamps at create.
//===--------------------------------------------------------------------===//

struct TagsState {
  vector<std::pair<string, string>> rows;
  idx_t cursor = 0;
  bool ran = false;
};

void TagsInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<TagsState>();
}

void TagsBind(TableFunction::BindInput &input) {
  ArnBindData result;
  result.arn = BindArn(input, "s3tables_table_bucket_tags");
  result.secret_name = SecretParam(input);
  AddVarcharColumns(input, {"key", "value"});
  input.SetBindData<ArnBindData>(std::move(result));
}

void TagsFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<ArnBindData>();
  auto &state = input.GetGlobalState<TagsState>();

  if (!state.ran) {
    auto provider = ResolveProvider(context, data.secret_name);
    auto client = MakeClient(provider, data.arn.region);
    Aws::S3Tables::Model::ListTagsForResourceRequest req;
    req.SetResourceArn(data.arn.raw.c_str());
    auto outcome = client.ListTagsForResource(req);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("ListTagsForResource", outcome);
    }
    for (const auto &tag : outcome.GetResult().GetTags()) {
      state.rows.emplace_back(FromAws(tag.first), FromAws(tag.second));
    }
    state.ran = true;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min<idx_t>(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    auto &r = state.rows[state.cursor + i];
    SetOutput(output, 0, i, VarcharValue(factory, r.first));
    SetOutput(output, 1, i, VarcharValue(factory, r.second));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

//===--------------------------------------------------------------------===//
// s3tables_delete_table_bucket(arn | handle [, cascade := , seal := , dry_run
// := ])
//
// DeleteTableBucket only succeeds on an empty bucket — AWS offers no force flag
// — so emptying it is necessarily a client-side cascade, in three steps:
//
//   1. SEAL: put a resource policy that Denies the data-mutating actions, so no
//   concurrent writer
//      can add a table between the enumeration and the final delete (the race
//      that otherwise makes step 3 fail intermittently).
//   2. EMPTY: delete every table, then every namespace.
//   3. DELETE: DeleteTableBucket, which also takes the seal policy with it.
//
// Two deliberate choices in the seal:
//   - It denies *writes* only, never Delete*/List*/Get*/…Policy actions. A seal
//   that denied
//     everything would be atomic, but a crash between steps 1 and 3 would leave
//     a bucket nobody — including its owner — can empty or unlock. Failing open
//     on an unknown write action is much cheaper than bricking the resource.
//   - If the bucket already carries a resource policy, it is NOT sealed:
//   overwriting a policy
//      someone else wrote is not ours to do. The delete proceeds unsealed and
//      says so.
// On any failure after we installed the seal, it is removed again, so a bucket
// that survives a failed teardown is left exactly as it was found.
//===--------------------------------------------------------------------===//

//! The data-mutating action set. Kept as data (not a wildcard) precisely so a
//! future action we do not know about fails open — see the header comment.
const char *const SEAL_DENIED_ACTIONS[] = {
    "s3tables:CreateNamespace",
    "s3tables:CreateTable",
    "s3tables:PutTableData",
    "s3tables:UpdateTableMetadataLocation",
    "s3tables:RenameTable",
    "s3tables:PutTableBucketReplication",
    "s3tables:PutTableReplication",
    "s3tables:PutTablePolicy",
    "s3tables:PutTableBucketMaintenanceConfiguration",
    "s3tables:PutTableMaintenanceConfiguration"};

string SealPolicy(const TableBucketArn &arn) {
  string actions;
  for (auto &action : SEAL_DENIED_ACTIONS) {
    if (!actions.empty()) {
      actions += ", ";
    }
    actions += "\"" + string(action) + "\"";
  }
  // The bucket itself and everything under it: a table's ARN is
  // '<bucket-arn>/table/<id>'.
  return "{\"Version\":\"2012-10-17\",\"Statement\":[{"
         "\"Sid\":\"DuckDBTeardownSeal\","
         "\"Effect\":\"Deny\","
         "\"Principal\":\"*\","
         "\"Action\":[" +
         actions +
         "],"
         "\"Resource\":[\"" +
         arn.raw + "\",\"" + arn.raw + "/table/*\"]}]}";
}

//! True when the bucket has no resource policy (so ours can be installed
//! without clobbering one). A NotFoundException is the "no policy" answer, not
//! an error.
bool HasBucketPolicy(Aws::S3Tables::S3TablesClient &client,
                     const string &bucket_arn) {
  Aws::S3Tables::Model::GetTableBucketPolicyRequest req;
  req.SetTableBucketARN(bucket_arn.c_str());
  auto outcome = client.GetTableBucketPolicy(req);
  if (outcome.IsSuccess()) {
    return true;
  }
  auto name = FromAws(outcome.GetError().GetExceptionName());
  if (Contains(name, "NotFound")) {
    return false;
  }
  ThrowAwsError("GetTableBucketPolicy", outcome);
}

struct DeleteBucketBindData {
  TableBucketArn arn;
  string secret_name;
  bool cascade = false;
  bool seal = true;
  bool dry_run = false;
};

//! Read the ARN out of either a plain VARCHAR or the resource framework's
//! handle MAP.
string ArnFromInput(const Value &input, const LogicalType &type,
                    const string &fn_name) {
  if (input.IsNull()) {
    throw InvalidInputException(
        Format("%s: the table bucket ARN must not be NULL", fn_name));
  }
  if (type.GetTypeId() != LogicalTypeId::MAP) {
    return GetString(input);
  }
  for (auto &entry : MapEntries(input)) {
    if (!entry.first.IsNull() && GetString(entry.first) == "arn" &&
        !entry.second.IsNull()) {
      return GetString(entry.second);
    }
  }
  throw InvalidInputException(Format("%s: handle is missing 'arn'", fn_name));
}

void DeleteBucketBind(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  DeleteBucketBindData result;
  result.arn = ParseTableBucketArn(ArnFromInput(input.GetConstantArgument(0),
                                                input.GetArgType(0),
                                                "s3tables_delete_table_bucket"),
                                   "s3tables_delete_table_bucket");
  result.secret_name = SecretParam(input);
  result.cascade = BoolParam(input, "cascade", false);
  result.seal = BoolParam(input, "seal", true);
  result.dry_run = BoolParam(input, "dry_run", false);

  input.AddResultColumn("status", VarcharType(factory));
  input.AddResultColumn("sealed", factory.ParseType("BOOLEAN"));
  input.AddResultColumn("deleted_tables", factory.ParseType("BIGINT"));
  input.AddResultColumn("deleted_namespaces", factory.ParseType("BIGINT"));
  input.AddResultColumn("warning", VarcharType(factory));
  input.SetBindData<DeleteBucketBindData>(std::move(result));
}

//! Steps 1-2: seal, then delete every table and namespace. Returns via the
//! out-params so the caller can report partial progress on the error path.
void EmptyTableBucket(Aws::S3Tables::S3TablesClient &client,
                      const TableBucketArn &arn, idx_t &deleted_tables,
                      idx_t &deleted_namespaces) {
  vector<NamespaceRow> namespaces;
  ListAllNamespaces(client, arn.raw, namespaces);
  for (auto &ns : namespaces) {
    vector<TableRow> tables;
    ListNamespaceTables(client, arn.raw, ns.namespace_name, tables);
    for (auto &table : tables) {
      Aws::S3Tables::Model::DeleteTableRequest req;
      req.SetTableBucketARN(arn.raw.c_str());
      req.SetNamespace(ns.namespace_name.c_str());
      req.SetName(table.name.c_str());
      auto outcome = client.DeleteTable(req);
      if (!outcome.IsSuccess()) {
        ThrowAwsError("DeleteTable", outcome);
      }
      deleted_tables++;
    }
    Aws::S3Tables::Model::DeleteNamespaceRequest req;
    req.SetTableBucketARN(arn.raw.c_str());
    req.SetNamespace(ns.namespace_name.c_str());
    auto outcome = client.DeleteNamespace(req);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("DeleteNamespace", outcome);
    }
    deleted_namespaces++;
  }
}

void WriteDeleteRow(Factory &factory, DataChunk &output, const char *status,
                    bool sealed, idx_t deleted_tables, idx_t deleted_namespaces,
                    const string &warning) {
  SetOutput(output, 0, 0, VarcharValue(factory, status));
  SetOutput(output, 1, 0, BoolValue(factory, sealed));
  SetOutput(output, 2, 0,
            BigIntValue(factory, static_cast<int64_t>(deleted_tables)));
  SetOutput(output, 3, 0,
            BigIntValue(factory, static_cast<int64_t>(deleted_namespaces)));
  SetOutput(output, 4, 0, VarcharOrNull(factory, warning));
  SetOutputSize(output, 1);
}

void DeleteBucketFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<DeleteBucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();

  auto provider = ResolveProvider(context, data.secret_name);
  auto client = MakeClient(provider, data.arn.region);

  idx_t deleted_tables = 0;
  idx_t deleted_namespaces = 0;
  bool sealed = false;
  string warning;

  if (data.dry_run) {
    // Count what a cascade would remove, touching nothing.
    vector<NamespaceRow> namespaces;
    ListAllNamespaces(client, data.arn.raw, namespaces);
    deleted_namespaces = namespaces.size();
    for (auto &ns : namespaces) {
      vector<TableRow> tables;
      ListNamespaceTables(client, data.arn.raw, ns.namespace_name, tables);
      deleted_tables += tables.size();
    }
    if (!data.cascade && (deleted_tables > 0 || deleted_namespaces > 0)) {
      warning =
          "bucket is not empty and cascade := false, so the delete would fail";
    }
    WriteDeleteRow(factory, output, "dry_run", false, deleted_tables,
                   deleted_namespaces, warning);
    state.done = true;
    return;
  }

  if (data.cascade) {
    if (data.seal) {
      if (HasBucketPolicy(client, data.arn.raw)) {
        warning = "table bucket already has a resource policy, so it was not "
                  "sealed: a concurrent writer "
                  "could add a table while it is being emptied";
      } else {
        Aws::S3Tables::Model::PutTableBucketPolicyRequest req;
        req.SetTableBucketARN(data.arn.raw.c_str());
        req.SetResourcePolicy(SealPolicy(data.arn).c_str());
        auto outcome = client.PutTableBucketPolicy(req);
        if (outcome.IsSuccess()) {
          sealed = true;
        } else {
          // The seal is an optimisation, not a correctness requirement: without
          // it the cascade still empties the bucket, it just races a concurrent
          // writer.
          warning = "could not seal the table bucket (" +
                    FromAws(outcome.GetError().GetExceptionName()) +
                    "): emptying it unsealed";
        }
      }
    }
    try {
      EmptyTableBucket(client, data.arn, deleted_tables, deleted_namespaces);
    } catch (...) {
      // Leave a surviving bucket exactly as it was found.
      if (sealed) {
        Aws::S3Tables::Model::DeleteTableBucketPolicyRequest unseal;
        unseal.SetTableBucketARN(data.arn.raw.c_str());
        client.DeleteTableBucketPolicy(unseal);
      }
      throw;
    }
  }

  Aws::S3Tables::Model::DeleteTableBucketRequest req;
  req.SetTableBucketARN(data.arn.raw.c_str());
  auto outcome = client.DeleteTableBucket(req);
  if (!outcome.IsSuccess()) {
    if (sealed) {
      Aws::S3Tables::Model::DeleteTableBucketPolicyRequest unseal;
      unseal.SetTableBucketARN(data.arn.raw.c_str());
      client.DeleteTableBucketPolicy(unseal);
    }
    ThrowAwsError("DeleteTableBucket", outcome);
  }

  WriteDeleteRow(factory, output, "deleted", sealed, deleted_tables,
                 deleted_namespaces, warning);
  state.done = true;
}

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

using KwargList = std::vector<std::pair<const char *, const char *>>;

//! One overload: positional-only parameters, the typed kwargs `options`, and
//! the shared docs.
void RegisterOverload(Extension &extension, Factory &factory, const char *name,
                      const KwargList &positional, FunctionParameterKind kind,
                      const KwargList &kwargs, TableFunction::BindCallback bind,
                      TableFunction::InitGlobalCallback init,
                      TableFunction::ExecCallback exec, const char *description,
                      const char *example) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    for (auto &parameter : positional) {
      signature.AddParameter(parameter.first,
                             factory.ParseType(parameter.second), kind);
    }
    for (auto &kwarg : kwargs) {
      signature.AddTypedKwarg("options", kwarg.first,
                              factory.ParseType(kwarg.second));
    }
  });
  function.SetBindCallback(bind).SetInitGlobalCallback(init).SetExecCallback(
      exec);
  DocumentTableFunction(function, description, example, "s3tables");
  extension.Register(function);
}

} // namespace

void S3TablesFunctions::Register(Extension &extension, Factory &factory) {
  // Every function takes the optional `secret` kwarg; see ResolveProvider.
  const KwargList with_secret{{"secret", "VARCHAR"}};
  const auto positional_only = FunctionParameterKind::POSITIONAL_ONLY;
  const auto standard = FunctionParameterKind::STANDARD;

  // s3tables_table_buckets() | (region) | (region_list) — bind dispatches on
  // the argument shape.
  const char *buckets_description =
      "Lists S3 Tables table buckets: in one region, in a list of regions, or "
      "without an argument in every "
      "default region in parallel. A region that answers with an error becomes "
      "one row with `error` set.";
  const char *buckets_example = "FROM s3tables_table_buckets('eu-central-1')";
  RegisterOverload(extension, factory, "s3tables_table_buckets", {},
                   positional_only, with_secret, TableBucketsBind,
                   TableBucketsInit, TableBucketsFun, buckets_description,
                   buckets_example);
  RegisterOverload(extension, factory, "s3tables_table_buckets",
                   {{"region", "VARCHAR"}}, positional_only, with_secret,
                   TableBucketsBind, TableBucketsInit, TableBucketsFun,
                   buckets_description, buckets_example);
  RegisterOverload(extension, factory, "s3tables_table_buckets",
                   {{"regions", "VARCHAR[]"}}, positional_only, with_secret,
                   TableBucketsBind, TableBucketsInit, TableBucketsFun,
                   buckets_description, buckets_example);

  RegisterOverload(extension, factory, "s3tables_namespaces",
                   {{"table_bucket_arn", "VARCHAR"}}, standard, with_secret,
                   NamespacesBind, NamespacesInit, NamespacesFun,
                   "Lists the namespaces of a table bucket; a namespace is "
                   "what a schema of the attached catalog maps "
                   "to.",
                   "FROM "
                   "s3tables_namespaces('arn:aws:s3tables:eu-central-1:"
                   "123456789012:bucket/my-table-bucket')");

  // s3tables_tables(table_bucket_arn) | (table_bucket_arn, namespace)
  const char *tables_description =
      "Lists the tables of a table bucket, in one namespace or across all of "
      "them, with each table's type, ARN "
      "and timestamps.";
  const char *tables_example = "FROM "
                               "s3tables_tables('arn:aws:s3tables:eu-central-1:"
                               "123456789012:bucket/my-table-bucket', 'sales')";
  RegisterOverload(extension, factory, "s3tables_tables",
                   {{"table_bucket_arn", "VARCHAR"}}, positional_only,
                   with_secret, TablesBind, TablesInit, TablesFun,
                   tables_description, tables_example);
  RegisterOverload(extension, factory, "s3tables_tables",
                   {{"table_bucket_arn", "VARCHAR"}, {"namespace", "VARCHAR"}},
                   positional_only, with_secret, TablesBind, TablesInit,
                   TablesFun, tables_description, tables_example);

  // dry_run is typed BOOLEAN rather than a string: a value that failed to parse
  // would fall through to false and create a real bucket.
  RegisterOverload(extension, factory, "s3tables_create_table_bucket",
                   {{"name", "VARCHAR"}}, standard,
                   {{"region", "VARCHAR"},
                    {"tags", "MAP(VARCHAR, VARCHAR)"},
                    {"secret", "VARCHAR"},
                    {"dry_run", "BOOLEAN"}},
                   CreateBucketBind, OnceInit, CreateBucketFun,
                   "Creates an S3 Tables table bucket in `region`, tagged with "
                   "`created-by = duckdb` plus `tags`, and returns "
                   "its ARN and a handle MAP. `dry_run` resolves region and "
                   "credentials and makes no AWS call.",
                   "FROM s3tables_create_table_bucket('my-table-bucket', "
                   "region := 'eu-central-1')");

  RegisterOverload(extension, factory, "s3tables_get_table_bucket",
                   {{"table_bucket_arn", "VARCHAR"}}, standard, with_secret,
                   GetBucketBind, OnceInit, GetBucketFun,
                   "Returns one row for a table bucket given by ARN: name, "
                   "region, owner account, bucket id, type and creation "
                   "time. Fails with NotFoundException when it does not exist.",
                   "FROM "
                   "s3tables_get_table_bucket('arn:aws:s3tables:eu-central-1:"
                   "123456789012:bucket/my-table-bucket')");

  RegisterOverload(extension, factory, "s3tables_table_metadata_location",
                   {{"table_bucket_arn", "VARCHAR"},
                    {"namespace", "VARCHAR"},
                    {"name", "VARCHAR"}},
                   standard, with_secret, MetadataLocationBind, OnceInit,
                   MetadataLocationFun,
                   "Returns where a table's current Iceberg metadata file is, "
                   "with the warehouse location and version token: "
                   "all an Iceberg reader needs to scan the table without a "
                   "catalog. `metadata_location` is NULL while the "
                   "table is still being created.",
                   "FROM "
                   "s3tables_table_metadata_location('arn:aws:s3tables:us-east-"
                   "1:123456789012:bucket/aws-catalog', 'glue', "
                   "'tables')");

  RegisterOverload(extension, factory, "s3tables_table_bucket_tags",
                   {{"table_bucket_arn", "VARCHAR"}}, standard, with_secret,
                   TagsBind, TagsInit, TagsFun,
                   "Returns a table bucket's tags as (key, value) rows.",
                   "FROM "
                   "s3tables_table_bucket_tags('arn:aws:s3tables:eu-central-1:"
                   "123456789012:bucket/my-table-bucket')");

  // Takes the ARN directly, or the handle MAP the external-resource framework
  // passes around.
  const KwargList delete_options{{"cascade", "BOOLEAN"},
                                 {"seal", "BOOLEAN"},
                                 {"secret", "VARCHAR"},
                                 {"dry_run", "BOOLEAN"}};
  const char *delete_description =
      "Deletes a table bucket given by ARN or handle. AWS only deletes an "
      "empty bucket; `cascade := true` first "
      "deletes every table and namespace. It first tries to seal the bucket "
      "against new writes unless "
      "`seal := false` or a resource policy already exists; sealing failures "
      "are reported as warnings. "
      "`dry_run` counts what a cascade would remove.";
  const char *delete_example =
      "FROM "
      "s3tables_delete_table_bucket('arn:aws:s3tables:eu-central-1:"
      "123456789012:bucket/my-table-bucket', "
      "cascade := true)";
  RegisterOverload(extension, factory, "s3tables_delete_table_bucket",
                   {{"table_bucket_arn", "VARCHAR"}}, positional_only,
                   delete_options, DeleteBucketBind, OnceInit, DeleteBucketFun,
                   delete_description, delete_example);
  RegisterOverload(extension, factory, "s3tables_delete_table_bucket",
                   {{"handle", "MAP(VARCHAR, VARCHAR)"}}, positional_only,
                   delete_options, DeleteBucketBind, OnceInit, DeleteBucketFun,
                   delete_description, delete_example);
}

} // namespace duckdb_aws
