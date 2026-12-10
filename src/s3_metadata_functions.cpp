#include "s3_metadata_functions.hpp"

#include "aws_client.hpp"
#include "aws_http_client.hpp"
#include "utils/utils.hpp"

#include <aws/s3/S3Client.h>
#include <aws/s3/model/CreateBucketMetadataConfigurationRequest.h>
#include <aws/s3/model/DeleteBucketMetadataConfigurationRequest.h>
#include <aws/s3/model/GetBucketMetadataConfigurationRequest.h>

namespace duckdb_aws {

namespace {

string FromAws(const Aws::String &s) { return {s.data(), s.size()}; }

template <class OUTCOME>
[[noreturn]] void ThrowAwsError(const char *call, const OUTCOME &outcome) {
  const auto &err = outcome.GetError();
  throw IOException(Format("S3 %s failed: %s - %s", call,
                           FromAws(err.GetExceptionName()),
                           FromAws(err.GetMessage())));
}

string StringParam(FunctionBindInput &input, const char *key) {
  auto value = NamedArgument(input, key);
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

int64_t IntParam(FunctionBindInput &input, const char *key,
                 int64_t default_value) {
  auto value = NamedArgument(input, key);
  if (value && !value->IsNull()) {
    return value->Get<int64_t>();
  }
  return default_value;
}

//! What every function here needs: the bucket, the region its client talks to,
//! and the identity.
struct BucketBindData {
  string bucket;
  string region;
  string secret_name;
  bool inventory = true;
  int64_t journal_expiration_days = 0;
};

struct OnceState {
  bool done = false;
};

void OnceInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<OnceState>();
}

BucketBindData BindBucket(TableFunction::BindInput &input,
                          const char *fn_name) {
  BucketBindData result;
  auto bucket = input.GetConstantArgument(0);
  if (bucket.IsNull() || GetString(bucket).empty()) {
    throw InvalidInputException(
        Format("%s: the bucket must not be NULL or empty", fn_name));
  }
  result.bucket = GetString(bucket);
  result.secret_name = StringParam(input, "secret");
  // The S3 Metadata configuration lives with the bucket, so the client has to
  // be in the bucket's region.
  result.region =
      ResolveAwsRegion(input.GetContext(), StringParam(input, "region"), "");
  if (result.region.empty()) {
    throw InvalidInputException(Format("%s: no region for bucket '%s': pass "
                                       "region := '<region>' or set s3_region, "
                                       "AWS_REGION or the profile's region",
                                       fn_name, result.bucket));
  }
  return result;
}

Aws::S3::S3Client MakeClient(Context &context, const BucketBindData &data) {
  auto secret = FindAwsSecret(context, data.secret_name, "s3://" + data.bucket);
  auto provider = CredentialsProviderFromSecret(secret, "S3");
  Aws::S3::S3ClientConfiguration cfg(BuildClientConfigWithCa());
  cfg.region = data.region.c_str();
  return Aws::S3::S3Client(provider, nullptr, cfg);
}

void AddConfigurationColumns(TableFunction::BindInput &input) {
  auto varchar = VarcharType(input.GetContext().GetFactory());
  for (auto &col :
       {"bucket", "region", "table_bucket_arn", "namespace", "journal_status",
        "journal_table_arn", "inventory_status", "inventory_table_arn"}) {
    input.AddResultColumn(col, varchar);
  }
}

//! One row from GetBucketMetadataConfiguration; false when the bucket has no
//! configuration.
bool EmitConfiguration(Factory &factory, Aws::S3::S3Client &client,
                       const BucketBindData &data, DataChunk &output) {
  Aws::S3::Model::GetBucketMetadataConfigurationRequest req;
  req.SetBucket(data.bucket.c_str());
  auto outcome = client.GetBucketMetadataConfiguration(req);
  if (!outcome.IsSuccess()) {
    if (outcome.GetError().GetExceptionName() ==
        "MetadataConfigurationNotFound") {
      return false;
    }
    ThrowAwsError("GetBucketMetadataConfiguration", outcome);
  }
  const auto &res = outcome.GetResult()
                        .GetGetBucketMetadataConfigurationResult()
                        .GetMetadataConfigurationResult();
  const auto &journal = res.GetJournalTableConfigurationResult();
  const auto &inventory = res.GetInventoryTableConfigurationResult();
  auto set_nullable = [&](idx_t column, const Aws::String &s) {
    if (s.empty()) {
      SetOutputNull(output, column, 0);
    } else {
      SetOutput(output, column, 0, VarcharValue(factory, FromAws(s)));
    }
  };
  SetOutput(output, 0, 0, VarcharValue(factory, data.bucket));
  SetOutput(output, 1, 0, VarcharValue(factory, data.region));
  set_nullable(2, res.GetDestinationResult().GetTableBucketArn());
  set_nullable(3, res.GetDestinationResult().GetTableNamespace());
  set_nullable(4, journal.GetTableStatus());
  set_nullable(5, journal.GetTableArn());
  // the inventory table is optional: its status is NULL when it was never
  // enabled
  set_nullable(6, inventory.GetTableStatus());
  set_nullable(7, inventory.GetTableArn());
  SetOutputSize(output, 1);
  return true;
}

//===--------------------------------------------------------------------===//
// s3_bucket_metadata_configuration(bucket [, region := , secret := ])
//
// The S3 Metadata configuration of a general purpose bucket: the aws-s3 table
// bucket and namespace its tables land in, and the status of the journal and
// inventory tables (CREATING, ACTIVE, BACKFILLING, ...). No row when the bucket
// has no configuration.
//===--------------------------------------------------------------------===//

void GetBind(TableFunction::BindInput &input) {
  auto result = BindBucket(input, "s3_bucket_metadata_configuration");
  AddConfigurationColumns(input);
  input.SetBindData<BucketBindData>(std::move(result));
}

void GetFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<BucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  state.done = true;
  auto client = MakeClient(context, data);
  auto output = input.GetOutputChunk();
  EmitConfiguration(context.GetFactory(), client, data, output);
}

//===--------------------------------------------------------------------===//
// s3_create_bucket_metadata_configuration(bucket [, region := , inventory :=
// true,
//                                         journal_expiration_days := 0, secret
//                                         := ])
//
// CreateBucketMetadataConfiguration: a journal table always, an inventory table
// unless `inventory := false`, journal records kept forever unless
// `journal_expiration_days` is set. S3 creates the aws-s3 table bucket of the
// region on the first configuration. Returns the configuration as
// s3_bucket_metadata_configuration does, right after creation, so the tables
// are typically still CREATING.
//===--------------------------------------------------------------------===//

void CreateBind(TableFunction::BindInput &input) {
  auto result = BindBucket(input, "s3_create_bucket_metadata_configuration");
  result.inventory = BoolParam(input, "inventory", true);
  result.journal_expiration_days =
      IntParam(input, "journal_expiration_days", 0);
  if (result.journal_expiration_days < 0) {
    throw InvalidInputException("s3_create_bucket_metadata_configuration: "
                                "journal_expiration_days must be >= 0");
  }
  AddConfigurationColumns(input);
  input.SetBindData<BucketBindData>(std::move(result));
}

void CreateFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<BucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  state.done = true;
  auto client = MakeClient(context, data);

  Aws::S3::Model::RecordExpiration expiration;
  if (data.journal_expiration_days > 0) {
    expiration.SetExpiration(Aws::S3::Model::ExpirationState::ENABLED);
    expiration.SetDays(static_cast<int>(data.journal_expiration_days));
  } else {
    expiration.SetExpiration(Aws::S3::Model::ExpirationState::DISABLED);
  }
  Aws::S3::Model::JournalTableConfiguration journal;
  journal.SetRecordExpiration(expiration);
  Aws::S3::Model::MetadataConfiguration configuration;
  configuration.SetJournalTableConfiguration(journal);
  if (data.inventory) {
    Aws::S3::Model::InventoryTableConfiguration inventory;
    inventory.SetConfigurationState(
        Aws::S3::Model::InventoryConfigurationState::ENABLED);
    configuration.SetInventoryTableConfiguration(inventory);
  }
  Aws::S3::Model::CreateBucketMetadataConfigurationRequest req;
  req.SetBucket(data.bucket.c_str());
  req.SetMetadataConfiguration(configuration);
  auto outcome = client.CreateBucketMetadataConfiguration(req);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("CreateBucketMetadataConfiguration", outcome);
  }
  auto output = input.GetOutputChunk();
  if (!EmitConfiguration(context.GetFactory(), client, data, output)) {
    throw IOException(Format("s3_create_bucket_metadata_configuration: the "
                             "configuration of bucket '%s' was created but "
                             "cannot be read back",
                             data.bucket));
  }
}

//===--------------------------------------------------------------------===//
// s3_delete_bucket_metadata_configuration(bucket [, region := , secret := ])
//
// DeleteBucketMetadataConfiguration. S3 deletes the bucket's journal and
// inventory tables with it: this is the "no system table for this bucket
// anymore" call, and it is not undoable.
//===--------------------------------------------------------------------===//

void DeleteBind(TableFunction::BindInput &input) {
  auto result = BindBucket(input, "s3_delete_bucket_metadata_configuration");
  input.AddResultColumn("status", VarcharType(input.GetContext().GetFactory()));
  input.SetBindData<BucketBindData>(std::move(result));
}

void DeleteFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<BucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  state.done = true;
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  auto client = MakeClient(context, data);
  Aws::S3::Model::DeleteBucketMetadataConfigurationRequest req;
  req.SetBucket(data.bucket.c_str());
  auto outcome = client.DeleteBucketMetadataConfiguration(req);
  if (!outcome.IsSuccess()) {
    if (outcome.GetError().GetExceptionName() ==
        "MetadataConfigurationNotFound") {
      SetOutput(output, 0, 0, VarcharValue(factory, "absent"));
      SetOutputSize(output, 1);
      return;
    }
    ThrowAwsError("DeleteBucketMetadataConfiguration", outcome);
  }
  SetOutput(output, 0, 0, VarcharValue(factory, "deleted"));
  SetOutputSize(output, 1);
}

void RegisterFunction(
    Extension &extension, Factory &factory, const char *name,
    const std::vector<std::pair<const char *, const char *>> &kwargs,
    TableFunction::BindCallback bind, TableFunction::ExecCallback exec,
    const char *description, const char *example) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter("bucket", VarcharType(factory));
    for (auto &kwarg : kwargs) {
      signature.AddTypedKwarg("options", kwarg.first,
                              factory.ParseType(kwarg.second));
    }
  });
  function.SetBindCallback(bind)
      .SetInitGlobalCallback(OnceInit)
      .SetExecCallback(exec);
  DocumentTableFunction(function, description, example, "system-tables");
  extension.Register(function);
}

} // namespace

void S3MetadataFunctions::Register(Extension &extension, Factory &factory) {
  const std::vector<std::pair<const char *, const char *>>
      with_region_and_secret{{"region", "VARCHAR"}, {"secret", "VARCHAR"}};

  RegisterFunction(extension, factory, "s3_bucket_metadata_configuration",
                   with_region_and_secret, GetBind, GetFun,
                   "Returns a bucket's S3 Metadata configuration as one row: "
                   "the `aws-s3` table bucket and namespace its tables "
                   "live in, and the status and ARN of the journal and "
                   "inventory tables. No row when the bucket has no "
                   "configuration.",
                   "FROM s3_bucket_metadata_configuration('my-bucket', region "
                   ":= 'us-east-1')");

  RegisterFunction(
      extension, factory, "s3_create_bucket_metadata_configuration",
      {{"region", "VARCHAR"},
       {"secret", "VARCHAR"},
       {"inventory", "BOOLEAN"},
       {"journal_expiration_days", "BIGINT"}},
      CreateBind, CreateFun,
      "Enables S3 Metadata for a bucket: a journal table always, an inventory "
      "table unless `inventory := false`, "
      "journal records kept forever unless `journal_expiration_days` is set. "
      "S3 creates the region's `aws-s3` "
      "table bucket on the first configuration. Returns the configuration as "
      "`s3_bucket_metadata_configuration` "
      "does, so the tables are typically still CREATING.",
      "FROM s3_create_bucket_metadata_configuration('my-bucket', region := "
      "'us-east-1', inventory := true, "
      "journal_expiration_days := 30)");

  RegisterFunction(extension, factory,
                   "s3_delete_bucket_metadata_configuration",
                   with_region_and_secret, DeleteBind, DeleteFun,
                   "Disables S3 Metadata for a bucket, which deletes its "
                   "journal and inventory tables, irreversibly; the "
                   "bucket's objects are untouched. Returns `status = "
                   "deleted`, or `absent` when there was no configuration.",
                   "FROM s3_delete_bucket_metadata_configuration('my-bucket', "
                   "region := 'us-east-1')");
}

} // namespace duckdb_aws
