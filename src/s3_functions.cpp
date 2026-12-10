#include "s3_functions.hpp"
#include "aws_client.hpp"
#include "aws_http_client.hpp"
#include "utils/utils.hpp"

#include <aws/core/http/HttpResponse.h>
#include <aws/s3/S3Client.h>
#include <aws/s3/model/BucketLocationConstraint.h>
#include <aws/s3/model/BucketVersioningStatus.h>
#include <aws/s3/model/CreateBucketConfiguration.h>
#include <aws/s3/model/CreateBucketRequest.h>
#include <aws/s3/model/Delete.h>
#include <aws/s3/model/DeleteBucketRequest.h>
#include <aws/s3/model/DeleteBucketTaggingRequest.h>
#include <aws/s3/model/DeleteObjectsRequest.h>
#include <aws/s3/model/GetBucketTaggingRequest.h>
#include <aws/s3/model/GetBucketVersioningRequest.h>
#include <aws/s3/model/GetPublicAccessBlockRequest.h>
#include <aws/s3/model/HeadBucketRequest.h>
#include <aws/s3/model/ListBucketsRequest.h>
#include <aws/s3/model/ListBucketsResult.h>
#include <aws/s3/model/ListObjectVersionsRequest.h>
#include <aws/s3/model/ObjectIdentifier.h>
#include <aws/s3/model/PublicAccessBlockConfiguration.h>
#include <aws/s3/model/PutBucketTaggingRequest.h>
#include <aws/s3/model/PutBucketVersioningRequest.h>
#include <aws/s3/model/PutPublicAccessBlockRequest.h>
#include <aws/s3/model/Tag.h>
#include <aws/s3/model/Tagging.h>
#include <aws/s3/model/VersioningConfiguration.h>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>

namespace duckdb_aws {

namespace {

//! See the identically-named helper in cloudformation_functions.cpp: copying by
//! range is exact whether or not the SDK was built with
//! USE_AWS_MEMORY_MANAGEMENT.
string FromAws(const Aws::String &value) {
  return {value.data(), value.size()};
}

//===--------------------------------------------------------------------===//
// Shared plumbing
//===--------------------------------------------------------------------===//

struct S3BindData {
  S3BindData(const char *fn_name_p, const char *action_p)
      : fn_name(fn_name_p), action(action_p) {}
  const char *fn_name;
  const char *action;
  string secret_name;
};

//! Called from init rather than bind so it also stops statements prepared
//! before enable_external_access was switched off.
void CheckExternalAccess(Context &context, const S3BindData &data) {
  if (!IsEnabledExternalAccess(context)) {
    throw PermissionException(Format("%s: %s is disabled through configuration",
                                     data.fn_name, data.action));
  }
}

struct OnceState {
  bool done = false;
};

template <class BIND_DATA>
void OnceInit(TableFunction::InitGlobalInput &input) {
  CheckExternalAccess(input.GetContext(), input.GetBindData<BIND_DATA>());
  input.SetGlobalState<OnceState>();
}

//! An optional VARCHAR option: absent is "", but an explicit NULL or '' is a
//! mistake worth naming.
string StringOption(FunctionBindInput &input, const char *key,
                    const char *fn_name) {
  auto entry = NamedArgument(input, key);
  if (!entry) {
    return string();
  }
  if (entry->IsNull()) {
    throw InvalidInputException(
        Format("%s: %s must not be NULL", fn_name, key));
  }
  auto value = GetString(*entry);
  if (value.empty()) {
    throw InvalidInputException(
        Format("%s: %s must not be empty", fn_name, key));
  }
  return value;
}

std::optional<bool> BoolOption(FunctionBindInput &input, const char *key,
                               const char *fn_name) {
  auto entry = NamedArgument(input, key);
  if (!entry) {
    return {};
  }
  if (entry->IsNull()) {
    throw InvalidInputException(
        Format("%s: %s must not be NULL", fn_name, key));
  }
  return entry->Get<bool>();
}

//! The settings s3_create_bucket and s3_update_bucket share; an absent one is
//! left as it is.
struct BucketSettings {
  std::optional<bool> versioning;
  std::optional<bool> block_public_access;
};

BucketSettings SettingsOption(FunctionBindInput &input, const char *fn_name) {
  return {BoolOption(input, "versioning", fn_name),
          BoolOption(input, "block_public_access", fn_name)};
}

//! The `tags` MAP option. A NULL value means "remove this key", which only
//! s3_update_bucket can honour; `allow_unset` is false where there is nothing
//! to remove from.
struct TagOption {
  std::map<string, string> set;
  vector<string> unset;

  bool empty() const { return set.empty() && unset.empty(); }
};

TagOption TagsOption(FunctionBindInput &input, const char *fn_name,
                     bool allow_unset) {
  TagOption result;
  auto entry = NamedArgument(input, "tags");
  if (!entry) {
    return result;
  }
  if (entry->IsNull()) {
    throw InvalidInputException(Format("%s: tags must not be NULL", fn_name));
  }
  for (auto &pair : MapEntries(*entry)) {
    if (pair.first.IsNull()) {
      throw InvalidInputException(
          Format("%s: tag keys must not be NULL", fn_name));
    }
    auto key = GetString(pair.first);
    if (pair.second.IsNull()) {
      if (!allow_unset) {
        throw InvalidInputException(
            Format("%s: tag '%s' has a NULL value; use '' for an empty value",
                   fn_name, key));
      }
      result.unset.push_back(key);
    } else {
      result.set[key] = GetString(pair.second);
    }
  }
  return result;
}

//! A bucket as named by the caller: a bare name, or the handle MAP
//! s3_create_bucket returned. The region is only where the first request goes;
//! see LocateBucket.
struct BucketRef {
  string name;
  string region;
};

BucketRef BucketFromInput(FunctionBindInput &input, const char *fn_name) {
  auto value = input.GetConstantArgument(0);
  if (value.IsNull()) {
    throw InvalidInputException(
        Format("%s: the bucket name must not be NULL", fn_name));
  }
  BucketRef result;
  if (input.GetArgType(0).GetTypeId() == LogicalTypeId::MAP) {
    for (auto &entry : MapEntries(value)) {
      if (entry.first.IsNull() || entry.second.IsNull()) {
        continue;
      }
      auto key = GetString(entry.first);
      if (key == "name") {
        result.name = GetString(entry.second);
      } else if (key == "region") {
        result.region = GetString(entry.second);
      }
    }
    if (result.name.empty()) {
      throw InvalidInputException(
          Format("%s: handle is missing 'name'", fn_name));
    }
  } else {
    result.name = GetString(value);
    if (result.name.empty()) {
      throw InvalidInputException(
          Format("%s: the bucket name must not be empty", fn_name));
    }
  }
  auto region = StringOption(input, "region", fn_name);
  if (!region.empty()) {
    result.region = region;
  }
  return result;
}

Value HandleFor(Factory &factory, const string &name, const string &region) {
  return VarcharMap(factory, {{"name", name}, {"region", region}});
}

//! Bucket ARNs carry no region, only the partition, which the region prefix
//! determines. Only the public partitions are mapped; the isolated ones are not
//! reachable from here anyway.
string BucketArn(const string &name, const string &region) {
  string partition = "aws";
  if (StartsWith(region, "cn-")) {
    partition = "aws-cn";
  } else if (StartsWith(region, "us-gov-")) {
    partition = "aws-us-gov";
  }
  return "arn:" + partition + ":s3:::" + name;
}

//! `region` is the caller's choice after the usual resolution order (argument,
//! secret, s3_region, environment, profile); empty means nothing configured one
//! and the SDK's own default stands.
struct S3Access {
  std::shared_ptr<Aws::Auth::AWSCredentialsProvider> provider;
  Aws::S3::S3ClientConfiguration config;
  string region;
};

//! Credentials resolve exactly as for the other control-plane functions, so
//! listing, creating and deleting never disagree about who is acting; see
//! FindAwsSecret for the resolution rules. `bucket` is the bucket the call acts
//! on: a secret scoped to it is picked for it, exactly as the file system picks
//! a secret for reading its objects. Empty for account-level calls.
S3Access ResolveAccess(Context &context, const string &secret_name,
                       const string &explicit_region, const string &bucket) {
  auto secret = FindAwsSecret(context, secret_name,
                              bucket.empty() ? string() : "s3://" + bucket);
  S3Access access{CredentialsProviderFromSecret(secret, "S3"),
                  Aws::S3::S3ClientConfiguration(BuildClientConfigWithCa()),
                  string()};
  auto requested = explicit_region.empty() ? GetSecretString(secret, "region")
                                           : explicit_region;
  access.region =
      ResolveAwsRegion(context, requested, FromAws(access.config.profileName));
  if (!access.region.empty()) {
    access.config.region = access.region.c_str();
  }
  access.config.useUSEast1RegionalEndPointOption =
      Aws::S3::US_EAST_1_REGIONAL_ENDPOINT_OPTION::REGIONAL;
  return access;
}

std::unique_ptr<Aws::S3::S3Client> MakeClient(const S3Access &access,
                                              const string &region) {
  auto config = access.config;
  config.region = region.c_str();
  return std::make_unique<Aws::S3::S3Client>(access.provider, nullptr, config);
}

//! Uniform "the AWS call failed" error. HEAD responses carry no body, so the
//! SDK cannot name those errors; the status code is all there is to report.
template <class OUTCOME>
[[noreturn]] void ThrowAwsError(const char *call, const OUTCOME &outcome) {
  const auto &error = outcome.GetError();
  auto name = FromAws(error.GetExceptionName());
  if (name.empty()) {
    name = "HTTP " + to_string(static_cast<int>(error.GetResponseCode()));
  }
  throw IOException(
      Format("S3 %s failed: %s - %s", call, name, FromAws(error.GetMessage())));
}

//! Bucket names are global, but every call must go to the bucket's own region.
//! HeadBucket from the configured region answers with the real one: in the
//! result when the request was routed right, otherwise in the
//! x-amz-bucket-region header of the refusal.
string LocateBucket(const S3Access &access, const string &name) {
  auto client = MakeClient(access, FromAws(access.config.region));
  Aws::S3::Model::HeadBucketRequest request;
  request.SetBucket(name.c_str());
  auto outcome = client->HeadBucket(request);
  if (outcome.IsSuccess()) {
    auto region = FromAws(outcome.GetResult().GetBucketRegion());
    return region.empty() ? FromAws(access.config.region) : region;
  }
  const auto &error = outcome.GetError();
  const auto &headers = error.GetResponseHeaders();
  auto hint = headers.find("x-amz-bucket-region");
  if (hint != headers.end() && !hint->second.empty()) {
    return FromAws(hint->second);
  }
  if (error.GetResponseCode() == Aws::Http::HttpResponseCode::NOT_FOUND) {
    throw IOException(Format(
        "S3 HeadBucket failed: NoSuchBucket - bucket '%s' does not exist",
        name));
  }
  ThrowAwsError("HeadBucket", outcome);
}

//! The bucket's tag set; a bucket without one answers NoSuchTagSet, which is an
//! empty set here.
std::map<string, string> GetTags(Aws::S3::S3Client &client,
                                 const string &name) {
  Aws::S3::Model::GetBucketTaggingRequest request;
  request.SetBucket(name.c_str());
  auto outcome = client.GetBucketTagging(request);
  std::map<string, string> result;
  if (!outcome.IsSuccess()) {
    if (FromAws(outcome.GetError().GetExceptionName()) == "NoSuchTagSet") {
      return result;
    }
    ThrowAwsError("GetBucketTagging", outcome);
  }
  for (const auto &tag : outcome.GetResult().GetTagSet()) {
    result[FromAws(tag.GetKey())] = FromAws(tag.GetValue());
  }
  return result;
}

//! PutBucketTagging replaces the whole set, and an empty set is only
//! expressible as a delete.
void PutTags(Aws::S3::S3Client &client, const string &name,
             const std::map<string, string> &tags) {
  if (tags.empty()) {
    Aws::S3::Model::DeleteBucketTaggingRequest request;
    request.SetBucket(name.c_str());
    auto outcome = client.DeleteBucketTagging(request);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("DeleteBucketTagging", outcome);
    }
    return;
  }
  Aws::Vector<Aws::S3::Model::Tag> tag_set;
  for (auto &tag : tags) {
    Aws::S3::Model::Tag entry;
    entry.SetKey(tag.first.c_str());
    entry.SetValue(tag.second.c_str());
    tag_set.push_back(std::move(entry));
  }
  Aws::S3::Model::Tagging tagging;
  tagging.SetTagSet(std::move(tag_set));
  Aws::S3::Model::PutBucketTaggingRequest request;
  request.SetBucket(name.c_str());
  request.SetTagging(std::move(tagging));
  auto outcome = client.PutBucketTagging(request);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("PutBucketTagging", outcome);
  }
}

Value TagsValue(Factory &factory, const std::map<string, string> &tags) {
  std::vector<std::pair<string, std::optional<string>>> entries;
  for (auto &tag : tags) {
    entries.emplace_back(tag.first, tag.second);
  }
  return VarcharMap(factory, entries);
}

//! S3 versioning cannot be turned off once enabled, only suspended, so false
//! means Suspended.
void PutVersioning(Aws::S3::S3Client &client, const string &name,
                   bool enabled) {
  Aws::S3::Model::VersioningConfiguration configuration;
  configuration.SetStatus(
      enabled ? Aws::S3::Model::BucketVersioningStatus::Enabled
              : Aws::S3::Model::BucketVersioningStatus::Suspended);
  Aws::S3::Model::PutBucketVersioningRequest request;
  request.SetBucket(name.c_str());
  request.SetVersioningConfiguration(std::move(configuration));
  auto outcome = client.PutBucketVersioning(request);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("PutBucketVersioning", outcome);
  }
}

//! The versioning status as S3 names it, NULL for a bucket that was never
//! versioned.
std::optional<string> GetVersioning(Aws::S3::S3Client &client,
                                    const string &name) {
  Aws::S3::Model::GetBucketVersioningRequest request;
  request.SetBucket(name.c_str());
  auto outcome = client.GetBucketVersioning(request);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("GetBucketVersioning", outcome);
  }
  auto status = outcome.GetResult().GetStatus();
  if (status == Aws::S3::Model::BucketVersioningStatus::NOT_SET) {
    return std::nullopt;
  }
  return FromAws(Aws::S3::Model::BucketVersioningStatusMapper::
                     GetNameForBucketVersioningStatus(status));
}

//! All four public-access blocks are set together; partial configurations are
//! deliberately not offered.
void PutPublicAccessBlock(Aws::S3::S3Client &client, const string &name,
                          bool blocked) {
  Aws::S3::Model::PublicAccessBlockConfiguration configuration;
  configuration.SetBlockPublicAcls(blocked);
  configuration.SetIgnorePublicAcls(blocked);
  configuration.SetBlockPublicPolicy(blocked);
  configuration.SetRestrictPublicBuckets(blocked);
  Aws::S3::Model::PutPublicAccessBlockRequest request;
  request.SetBucket(name.c_str());
  request.SetPublicAccessBlockConfiguration(std::move(configuration));
  auto outcome = client.PutPublicAccessBlock(request);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("PutPublicAccessBlock", outcome);
  }
}

//! True only when all four blocks are on; NULL when the bucket has no
//! configuration of its own (the account-level setting, if any, then applies).
std::optional<bool> GetPublicAccessBlock(Aws::S3::S3Client &client,
                                         const string &name) {
  Aws::S3::Model::GetPublicAccessBlockRequest request;
  request.SetBucket(name.c_str());
  auto outcome = client.GetPublicAccessBlock(request);
  if (!outcome.IsSuccess()) {
    if (FromAws(outcome.GetError().GetExceptionName()) ==
        "NoSuchPublicAccessBlockConfiguration") {
      return std::nullopt;
    }
    ThrowAwsError("GetPublicAccessBlock", outcome);
  }
  const auto &configuration =
      outcome.GetResult().GetPublicAccessBlockConfiguration();
  return configuration.GetBlockPublicAcls() &&
         configuration.GetIgnorePublicAcls() &&
         configuration.GetBlockPublicPolicy() &&
         configuration.GetRestrictPublicBuckets();
}

void SetOptionalVarchar(Factory &factory, DataChunk &chunk, idx_t column,
                        idx_t row, const std::optional<string> &value) {
  if (value) {
    SetOutput(chunk, column, row, VarcharValue(factory, *value));
  } else {
    SetOutputNull(chunk, column, row);
  }
}

void SetOptionalBool(Factory &factory, DataChunk &chunk, idx_t column,
                     idx_t row, const std::optional<bool> &value) {
  if (value) {
    SetOutput(chunk, column, row, BoolValue(factory, *value));
  } else {
    SetOutputNull(chunk, column, row);
  }
}

//! Every object version and delete marker, one page at a time. On an
//! unversioned bucket this is every object with version id "null", which
//! DeleteObjects accepts, so one listing serves both kinds of bucket. Each
//! batch is at most 1000 entries, the DeleteObjects limit.
template <class FN>
void ForEachObjectBatch(Context &context, Aws::S3::S3Client &client,
                        const string &name, FN &&fn) {
  static constexpr idx_t BATCH_SIZE = 1000;
  Aws::S3::Model::ListObjectVersionsRequest request;
  request.SetBucket(name.c_str());
  request.SetMaxKeys(static_cast<int>(BATCH_SIZE));
  while (true) {
    context.InterruptCheck();
    auto outcome = client.ListObjectVersions(request);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("ListObjectVersions", outcome);
    }
    const auto &page = outcome.GetResult();
    Aws::Vector<Aws::S3::Model::ObjectIdentifier> batch;
    auto flush = [&]() {
      if (!batch.empty()) {
        fn(std::move(batch));
        batch.clear();
      }
    };
    for (const auto &version : page.GetVersions()) {
      Aws::S3::Model::ObjectIdentifier id;
      id.SetKey(version.GetKey());
      id.SetVersionId(version.GetVersionId());
      batch.push_back(std::move(id));
      if (batch.size() == BATCH_SIZE) {
        flush();
      }
    }
    for (const auto &marker : page.GetDeleteMarkers()) {
      Aws::S3::Model::ObjectIdentifier id;
      id.SetKey(marker.GetKey());
      id.SetVersionId(marker.GetVersionId());
      batch.push_back(std::move(id));
      if (batch.size() == BATCH_SIZE) {
        flush();
      }
    }
    flush();
    if (!page.GetIsTruncated()) {
      return;
    }
    if (page.GetNextKeyMarker() == request.GetKeyMarker() &&
        page.GetNextVersionIdMarker() == request.GetVersionIdMarker()) {
      throw IOException(
          "S3 ListObjectVersions returned a repeated continuation marker");
    }
    request.SetKeyMarker(page.GetNextKeyMarker());
    request.SetVersionIdMarker(page.GetNextVersionIdMarker());
  }
}

idx_t CountObjects(Context &context, Aws::S3::S3Client &client,
                   const string &name) {
  idx_t count = 0;
  ForEachObjectBatch(
      context, client, name,
      [&](Aws::Vector<Aws::S3::Model::ObjectIdentifier> &&batch) {
        count += batch.size();
      });
  return count;
}

//! Delete everything in the bucket. Partial failures inside one batch are
//! reported per object by S3 rather than as a failed call, so they are checked
//! explicitly; the first one is enough to name, since the usual causes (Object
//! Lock retention, MFA delete) apply to many objects at once.
idx_t EmptyBucket(Context &context, Aws::S3::S3Client &client,
                  const string &name) {
  idx_t deleted = 0;
  ForEachObjectBatch(
      context, client, name,
      [&](Aws::Vector<Aws::S3::Model::ObjectIdentifier> &&batch) {
        auto batch_size = batch.size();
        Aws::S3::Model::Delete to_delete;
        to_delete.SetObjects(std::move(batch));
        to_delete.SetQuiet(true);
        Aws::S3::Model::DeleteObjectsRequest request;
        request.SetBucket(name.c_str());
        request.SetDelete(std::move(to_delete));
        auto outcome = client.DeleteObjects(request);
        if (!outcome.IsSuccess()) {
          ThrowAwsError("DeleteObjects", outcome);
        }
        const auto &errors = outcome.GetResult().GetErrors();
        if (!errors.empty()) {
          const auto &first = errors[0];
          throw IOException(
              Format("S3 DeleteObjects failed for %llu of %llu objects after "
                     "deleting %llu; first: '%s' %s - %s",
                     idx_t(errors.size()), idx_t(batch_size), deleted,
                     FromAws(first.GetKey()), FromAws(first.GetCode()),
                     FromAws(first.GetMessage())));
        }
        deleted += batch_size;
      });
  return deleted;
}

//===--------------------------------------------------------------------===//
// s3_buckets([region :=, secret :=])
//
// ListBuckets, paginated. Pagination also makes ListBuckets return
// BucketRegion, avoiding a per-bucket lookup.
//===--------------------------------------------------------------------===//

struct S3BucketsBindData : public S3BindData {
  S3BucketsBindData() : S3BindData("s3_buckets", "listing S3 buckets") {}
  string region;
};

struct S3BucketsState {
  std::unique_ptr<Aws::S3::S3Client> client;
  Aws::S3::Model::ListBucketsRequest request;
  Aws::S3::Model::ListBucketsResult page;
  idx_t cursor = 0;
  bool finished = false;
};

void S3BucketsBind(TableFunction::BindInput &input) {
  S3BucketsBindData result;
  result.region = StringOption(input, "region", result.fn_name);
  result.secret_name = StringOption(input, "secret", result.fn_name);

  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("name", factory.ParseType("VARCHAR"));
  input.AddResultColumn("region", factory.ParseType("VARCHAR"));
  input.AddResultColumn("created_at",
                        factory.ParseType("TIMESTAMP WITH TIME ZONE"));
  input.SetBindData<S3BucketsBindData>(std::move(result));
}

void S3BucketsInit(TableFunction::InitGlobalInput &input) {
  auto &context = input.GetContext();
  auto &data = input.GetBindData<S3BucketsBindData>();
  CheckExternalAccess(context, data);
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto access = ResolveAccess(context, data.secret_name, data.region, "");

  S3BucketsState result;
  result.client = MakeClient(access, FromAws(access.config.region));
  result.request.SetMaxBuckets(1000);
  // A configured endpoint region must not silently restrict an account-wide
  // listing.
  if (!data.region.empty()) {
    result.request.SetBucketRegion(data.region.c_str());
  }
  input.SetGlobalState<S3BucketsState>(std::move(result));
}

void S3BucketsFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &state = input.GetGlobalState<S3BucketsState>();

  while (state.cursor == state.page.GetBuckets().size()) {
    if (state.finished) {
      return;
    }
    context.InterruptCheck();
    auto outcome = state.client->ListBuckets(state.request);
    if (!outcome.IsSuccess()) {
      ThrowAwsError("ListBuckets", outcome);
    }
    state.page = outcome.GetResultWithOwnership();
    const auto &token = state.page.GetContinuationToken();
    state.finished = token.empty();
    if (!state.finished && token == state.request.GetContinuationToken()) {
      throw IOException(
          "S3 ListBuckets returned a repeated continuation token");
    }
    state.request.SetContinuationToken(token);
    state.cursor = 0;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  const auto &buckets = state.page.GetBuckets();
  auto count =
      std::min<idx_t>(buckets.size() - state.cursor, output.GetCapacity());
  for (idx_t i = 0; i < count; i++) {
    const auto &bucket = buckets[state.cursor + i];
    SetOptionalVarchar(factory, output, 0, i,
                       bucket.NameHasBeenSet()
                           ? std::optional<string>(FromAws(bucket.GetName()))
                           : std::nullopt);
    SetOptionalVarchar(
        factory, output, 1, i,
        bucket.BucketRegionHasBeenSet()
            ? std::optional<string>(FromAws(bucket.GetBucketRegion()))
            : std::nullopt);
    if (bucket.CreationDateHasBeenSet()) {
      auto micros =
          static_cast<int64_t>(bucket.GetCreationDate().Millis()) * 1000;
      SetOutput(output, 2, i, Value::Create(factory, timestamp_tz_t{micros}));
    } else {
      SetOutputNull(output, 2, i);
    }
  }
  SetOutputSize(output, count);
  state.cursor += count;
}

//===--------------------------------------------------------------------===//
// s3_create_bucket(name [, region :=, tags :=, versioning :=,
// block_public_access :=, secret :=, dry_run :=])
//
// CreateBucket, then the configuration S3 only accepts as separate calls. The
// `handle` column is the MAP every `name | handle` function takes in place of
// the name; it carries the region because an S3 bucket ARN, unlike a table
// bucket ARN, does not.
//===--------------------------------------------------------------------===//

struct CreateBucketBindData : public S3BindData {
  CreateBucketBindData()
      : S3BindData("s3_create_bucket", "creating S3 buckets") {}
  string name;
  string region;
  std::map<string, string> tags;
  BucketSettings settings;
  bool dry_run = false;
};

void CreateBucketBind(TableFunction::BindInput &input) {
  CreateBucketBindData result;
  auto fn_name = result.fn_name;
  auto name = input.GetConstantArgument(0);
  if (name.IsNull()) {
    throw InvalidInputException(
        Format("%s: the bucket name must not be NULL", fn_name));
  }
  result.name = GetString(name);
  if (result.name.empty()) {
    throw InvalidInputException(
        Format("%s: the bucket name must not be empty", fn_name));
  }
  result.region = StringOption(input, "region", fn_name);
  result.secret_name = StringOption(input, "secret", fn_name);
  result.tags = TagsOption(input, fn_name, false).set;
  result.settings = SettingsOption(input, fn_name);
  result.dry_run = BoolOption(input, "dry_run", fn_name).value_or(false);

  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("handle", VarcharMapType(factory));
  input.AddResultColumn("name", VarcharType(factory));
  input.AddResultColumn("region", VarcharType(factory));
  input.AddResultColumn("arn", VarcharType(factory));
  input.SetBindData<CreateBucketBindData>(std::move(result));
}

void CreateBucketFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<CreateBucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  state.done = true;
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();

  auto access =
      ResolveAccess(context, data.secret_name, data.region, data.name);
  // The SDK would quietly fall back to us-east-1; a bucket is too durable to
  // place by accident.
  if (access.region.empty()) {
    throw InvalidInputException(
        Format("%s: no region resolved; pass region :=, set REGION on the "
               "secret, or set s3_region / AWS_REGION",
               data.fn_name));
  }
  const auto &region = access.region;

  if (data.dry_run) {
    // Nothing above this point mutates; stop here and leave handle and ARN
    // NULL, since no bucket exists to name (the same contract
    // s3tables_create_table_bucket's dry_run has).
    SetOutputNull(output, 0, 0);
    SetOutput(output, 1, 0, VarcharValue(factory, data.name));
    SetOutput(output, 2, 0, VarcharValue(factory, region));
    SetOutputNull(output, 3, 0);
    SetOutputSize(output, 1);
    return;
  }

  auto client = MakeClient(access, region);
  // In us-east-1 CreateBucket answers 200 for a bucket the account already
  // owns, where every other region answers BucketAlreadyOwnedByYou. Taken at
  // face value this call would reconfigure, and on a later failure delete, a
  // bucket it did not create. So the name is probed first there, and only a
  // clean NoSuchBucket proceeds. A creator racing between probe and create is
  // not covered.
  if (region == "us-east-1") {
    Aws::S3::Model::HeadBucketRequest probe;
    probe.SetBucket(data.name.c_str());
    auto probe_outcome = client->HeadBucket(probe);
    if (probe_outcome.IsSuccess()) {
      throw IOException(Format(
          "S3 CreateBucket refused: bucket '%s' already exists", data.name));
    }
    auto code = static_cast<int>(probe_outcome.GetError().GetResponseCode());
    if (code != static_cast<int>(Aws::Http::HttpResponseCode::NOT_FOUND)) {
      throw IOException(
          Format("S3 CreateBucket refused: bucket '%s' may already exist "
                 "(HeadBucket answered HTTP %d, not "
                 "404) and us-east-1 would reuse it",
                 data.name, code));
    }
  }
  Aws::S3::Model::CreateBucketRequest request;
  request.SetBucket(data.name.c_str());
  // us-east-1 is the one region that must be asked for by omitting the
  // LocationConstraint.
  if (region != "us-east-1") {
    Aws::S3::Model::CreateBucketConfiguration configuration;
    configuration.SetLocationConstraint(
        Aws::S3::Model::BucketLocationConstraintMapper::
            GetBucketLocationConstraintForName(region.c_str()));
    request.SetCreateBucketConfiguration(std::move(configuration));
  }
  auto outcome = client->CreateBucket(request);
  if (!outcome.IsSuccess()) {
    ThrowAwsError("CreateBucket", outcome);
  }

  // Provenance, so a bucket can say what made it long after this instance is
  // gone; see the same in s3tables_create_table_bucket. Caller-supplied tags
  // win.
  auto tags = data.tags;
  tags.emplace("created-by", "duckdb");
  tags.emplace("duckdb-version", LibraryVersion());
  try {
    PutTags(*client, data.name, tags);
    if (data.settings.versioning.value_or(false)) {
      PutVersioning(*client, data.name, true);
    }
    if (data.settings.block_public_access) {
      PutPublicAccessBlock(*client, data.name,
                           *data.settings.block_public_access);
    }
  } catch (std::exception &ex) {
    // A bucket that exists but is not what was asked for is worse than none,
    // and this one is empty and ours (see the us-east-1 probe above), so remove
    // it: a retry after fixing the cause then does not trip over
    // BucketAlreadyOwnedByYou.
    Aws::S3::Model::DeleteBucketRequest cleanup;
    cleanup.SetBucket(data.name.c_str());
    auto cleanup_outcome = client->DeleteBucket(cleanup);
    if (!cleanup_outcome.IsSuccess()) {
      throw IOException(Format(
          "%s; bucket '%s' was created but could not be removed again (%s)",
          RawMessage(ex), data.name,
          FromAws(cleanup_outcome.GetError().GetExceptionName())));
    }
    throw;
  }

  SetOutput(output, 0, 0, HandleFor(factory, data.name, region));
  SetOutput(output, 1, 0, VarcharValue(factory, data.name));
  SetOutput(output, 2, 0, VarcharValue(factory, region));
  SetOutput(output, 3, 0, VarcharValue(factory, BucketArn(data.name, region)));
  SetOutputSize(output, 1);
}

//===--------------------------------------------------------------------===//
// s3_get_bucket(name | handle [, region :=, secret :=])
//
// HeadBucket, then versioning and the public-access block, so an
// s3_update_bucket change can be verified without the console (tags are in
// s3_bucket_tags).
//===--------------------------------------------------------------------===//

struct BucketBindData : public S3BindData {
  BucketBindData(const char *fn_name, const char *action)
      : S3BindData(fn_name, action) {}
  BucketRef bucket;
};

void GetBucketBind(TableFunction::BindInput &input) {
  BucketBindData result("s3_get_bucket", "reading S3 bucket configuration");
  result.bucket = BucketFromInput(input, result.fn_name);
  result.secret_name = StringOption(input, "secret", result.fn_name);

  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("name", VarcharType(factory));
  input.AddResultColumn("region", VarcharType(factory));
  input.AddResultColumn("arn", VarcharType(factory));
  input.AddResultColumn("versioning", VarcharType(factory));
  input.AddResultColumn("block_public_access", factory.ParseType("BOOLEAN"));
  input.SetBindData<BucketBindData>(std::move(result));
}

void GetBucketFun(TableFunction::ExecInput &input) {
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

  auto access = ResolveAccess(context, data.secret_name, data.bucket.region,
                              data.bucket.name);
  auto region = LocateBucket(access, data.bucket.name);
  auto client = MakeClient(access, region);

  SetOutput(output, 0, 0, VarcharValue(factory, data.bucket.name));
  SetOutput(output, 1, 0, VarcharValue(factory, region));
  SetOutput(output, 2, 0,
            VarcharValue(factory, BucketArn(data.bucket.name, region)));
  SetOptionalVarchar(factory, output, 3, 0,
                     GetVersioning(*client, data.bucket.name));
  SetOptionalBool(factory, output, 4, 0,
                  GetPublicAccessBlock(*client, data.bucket.name));
  SetOutputSize(output, 1);
}

//===--------------------------------------------------------------------===//
// s3_bucket_tags(name | handle [, region :=, secret :=])
//
// GetBucketTagging as (key, value) rows.
//===--------------------------------------------------------------------===//

struct TagsState {
  vector<std::pair<string, string>> rows;
  idx_t cursor = 0;
  bool ran = false;
};

void TagsInit(TableFunction::InitGlobalInput &input) {
  CheckExternalAccess(input.GetContext(), input.GetBindData<BucketBindData>());
  input.SetGlobalState<TagsState>();
}

void BucketTagsBind(TableFunction::BindInput &input) {
  BucketBindData result("s3_bucket_tags", "reading S3 bucket tags");
  result.bucket = BucketFromInput(input, result.fn_name);
  result.secret_name = StringOption(input, "secret", result.fn_name);

  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("key", VarcharType(factory));
  input.AddResultColumn("value", VarcharType(factory));
  input.SetBindData<BucketBindData>(std::move(result));
}

void BucketTagsFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<BucketBindData>();
  auto &state = input.GetGlobalState<TagsState>();

  if (!state.ran) {
    auto access = ResolveAccess(context, data.secret_name, data.bucket.region,
                                data.bucket.name);
    auto region = LocateBucket(access, data.bucket.name);
    auto client = MakeClient(access, region);
    for (auto &tag : GetTags(*client, data.bucket.name)) {
      state.rows.emplace_back(tag.first, tag.second);
    }
    state.ran = true;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min<idx_t>(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    auto &row = state.rows[state.cursor + i];
    SetOutput(output, 0, i, VarcharValue(factory, row.first));
    SetOutput(output, 1, i, VarcharValue(factory, row.second));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

//===--------------------------------------------------------------------===//
// s3_update_bucket(name | handle [, tags :=, versioning :=, block_public_access
// :=, region :=, secret :=, dry_run :=])
//
// S3 has no UpdateBucket; this is the three Put calls behind the settings
// s3_create_bucket accepts, in the order tags, versioning, public-access block.
// A failure stops there and leaves the earlier changes in place; the error
// names the call that failed. Tags merge into the existing set rather than
// replace it, so updating one tag does not silently drop the provenance tags; a
// NULL value removes a key.
//===--------------------------------------------------------------------===//

struct UpdateBucketBindData : public BucketBindData {
  UpdateBucketBindData()
      : BucketBindData("s3_update_bucket", "updating S3 buckets") {}
  TagOption tags;
  BucketSettings settings;
  bool dry_run = false;
};

void UpdateBucketBind(TableFunction::BindInput &input) {
  UpdateBucketBindData result;
  auto fn_name = result.fn_name;
  result.bucket = BucketFromInput(input, fn_name);
  result.secret_name = StringOption(input, "secret", fn_name);
  result.tags = TagsOption(input, fn_name, true);
  result.settings = SettingsOption(input, fn_name);
  result.dry_run = BoolOption(input, "dry_run", fn_name).value_or(false);

  if (result.tags.empty() && !result.settings.versioning &&
      !result.settings.block_public_access) {
    throw InvalidInputException(
        Format("%s: no change requested; pass a non-empty tags :=, versioning "
               ":= or block_public_access :=",
               fn_name));
  }

  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("status", VarcharType(factory));
  input.AddResultColumn("name", VarcharType(factory));
  input.AddResultColumn("region", VarcharType(factory));
  input.AddResultColumn("tags", VarcharMapType(factory));
  input.AddResultColumn("versioning", VarcharType(factory));
  input.AddResultColumn("block_public_access", factory.ParseType("BOOLEAN"));
  input.SetBindData<UpdateBucketBindData>(std::move(result));
}

void UpdateBucketFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<UpdateBucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  state.done = true;
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();

  auto access = ResolveAccess(context, data.secret_name, data.bucket.region,
                              data.bucket.name);
  auto region = LocateBucket(access, data.bucket.name);
  auto client = MakeClient(access, region);
  const auto &name = data.bucket.name;

  // Untouched settings come back NULL, so the row only states what this call
  // decided.
  std::optional<std::map<string, string>> tags_out;
  std::optional<string> versioning_out;
  std::optional<bool> block_public_access_out;

  if (!data.tags.empty()) {
    auto tags = GetTags(*client, name);
    for (auto &tag : data.tags.set) {
      tags[tag.first] = tag.second;
    }
    for (auto &key : data.tags.unset) {
      tags.erase(key);
    }
    if (!data.dry_run) {
      PutTags(*client, name, tags);
    }
    tags_out = tags;
  }
  if (data.settings.versioning) {
    if (!data.dry_run) {
      PutVersioning(*client, name, *data.settings.versioning);
    }
    versioning_out = *data.settings.versioning ? "Enabled" : "Suspended";
  }
  if (data.settings.block_public_access) {
    if (!data.dry_run) {
      PutPublicAccessBlock(*client, name, *data.settings.block_public_access);
    }
    block_public_access_out = *data.settings.block_public_access;
  }

  SetOutput(output, 0, 0,
            VarcharValue(factory, data.dry_run ? "dry_run" : "updated"));
  SetOutput(output, 1, 0, VarcharValue(factory, name));
  SetOutput(output, 2, 0, VarcharValue(factory, region));
  if (tags_out) {
    SetOutput(output, 3, 0, TagsValue(factory, *tags_out));
  } else {
    SetOutputNull(output, 3, 0);
  }
  SetOptionalVarchar(factory, output, 4, 0, versioning_out);
  SetOptionalBool(factory, output, 5, 0, block_public_access_out);
  SetOutputSize(output, 1);
}

//===--------------------------------------------------------------------===//
// s3_delete_bucket(name | handle [, cascade :=, region :=, secret :=, dry_run
// :=])
//
// DeleteBucket only succeeds on an empty bucket and AWS offers no force flag,
// so emptying it is a client-side cascade: list every version and delete
// marker, DeleteObjects them in batches, then DeleteBucket. Unlike
// s3tables_delete_table_bucket there is no seal step: a Deny bucket policy
// would also lock out the owner if this process died mid-way, and overwriting
// an existing policy is not ours to do. A writer racing the cascade makes the
// final DeleteBucket fail with BucketNotEmpty; the objects already deleted are
// gone, which the error says.
//===--------------------------------------------------------------------===//

struct DeleteBucketBindData : public BucketBindData {
  DeleteBucketBindData()
      : BucketBindData("s3_delete_bucket", "deleting S3 buckets") {}
  bool cascade = false;
  bool dry_run = false;
};

void DeleteBucketBind(TableFunction::BindInput &input) {
  DeleteBucketBindData result;
  auto fn_name = result.fn_name;
  result.bucket = BucketFromInput(input, fn_name);
  result.secret_name = StringOption(input, "secret", fn_name);
  result.cascade = BoolOption(input, "cascade", fn_name).value_or(false);
  result.dry_run = BoolOption(input, "dry_run", fn_name).value_or(false);

  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("status", VarcharType(factory));
  input.AddResultColumn("name", VarcharType(factory));
  input.AddResultColumn("region", VarcharType(factory));
  input.AddResultColumn("deleted_objects", factory.ParseType("BIGINT"));
  input.AddResultColumn("warning", VarcharType(factory));
  input.SetBindData<DeleteBucketBindData>(std::move(result));
}

void DeleteBucketFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<DeleteBucketBindData>();
  auto &state = input.GetGlobalState<OnceState>();
  if (state.done) {
    return;
  }
  state.done = true;
  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();

  auto access = ResolveAccess(context, data.secret_name, data.bucket.region,
                              data.bucket.name);
  auto region = LocateBucket(access, data.bucket.name);
  auto client = MakeClient(access, region);
  const auto &name = data.bucket.name;

  idx_t deleted_objects = 0;
  string warning;

  if (data.dry_run) {
    deleted_objects = CountObjects(context, *client, name);
    if (!data.cascade && deleted_objects > 0) {
      warning =
          "bucket is not empty and cascade := false, so the delete would fail";
    }
    SetOutput(output, 0, 0, VarcharValue(factory, "dry_run"));
    SetOutput(output, 1, 0, VarcharValue(factory, name));
    SetOutput(output, 2, 0, VarcharValue(factory, region));
    SetOutput(output, 3, 0,
              BigIntValue(factory, static_cast<int64_t>(deleted_objects)));
    SetOptionalVarchar(factory, output, 4, 0,
                       warning.empty() ? std::nullopt
                                       : std::optional<string>(warning));
    SetOutputSize(output, 1);
    return;
  }

  if (data.cascade) {
    deleted_objects = EmptyBucket(context, *client, name);
  }

  Aws::S3::Model::DeleteBucketRequest request;
  request.SetBucket(name.c_str());
  auto outcome = client->DeleteBucket(request);
  if (!outcome.IsSuccess()) {
    if (deleted_objects > 0) {
      const auto &error = outcome.GetError();
      throw IOException(Format(
          "S3 DeleteBucket failed after %llu objects were deleted: %s - %s",
          deleted_objects, FromAws(error.GetExceptionName()),
          FromAws(error.GetMessage())));
    }
    ThrowAwsError("DeleteBucket", outcome);
  }

  SetOutput(output, 0, 0, VarcharValue(factory, "deleted"));
  SetOutput(output, 1, 0, VarcharValue(factory, name));
  SetOutput(output, 2, 0, VarcharValue(factory, region));
  SetOutput(output, 3, 0,
            BigIntValue(factory, static_cast<int64_t>(deleted_objects)));
  SetOutputNull(output, 4, 0);
  SetOutputSize(output, 1);
}

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

using KwargList = std::vector<std::pair<const char *, const char *>>;

void AddKwargs(FunctionSignature &signature, Factory &factory,
               const KwargList &kwargs) {
  for (auto &kwarg : kwargs) {
    signature.AddTypedKwarg("options", kwarg.first,
                            factory.ParseType(kwarg.second));
  }
}

struct FunctionDoc {
  const char *description;
  const char *example;
};

void RegisterFunction(
    Extension &extension, Factory &factory, const char *name,
    const std::function<void(FunctionSignature &)> &positional,
    const KwargList &kwargs, TableFunction::BindCallback bind,
    TableFunction::InitGlobalCallback init, TableFunction::ExecCallback exec,
    const FunctionDoc &doc) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    positional(signature);
    AddKwargs(signature, factory, kwargs);
  });
  function.SetBindCallback(bind).SetInitGlobalCallback(init).SetExecCallback(
      exec);
  DocumentTableFunction(function, doc.description, doc.example, "s3");
  extension.Register(function);
}

//! The two overloads every `name | handle` function has: a positional-only
//! bucket name, or the handle MAP s3_create_bucket returned.
void RegisterBucketFunction(Extension &extension, Factory &factory,
                            const char *name, const KwargList &kwargs,
                            TableFunction::BindCallback bind,
                            TableFunction::InitGlobalCallback init,
                            TableFunction::ExecCallback exec,
                            const FunctionDoc &doc) {
  RegisterFunction(
      extension, factory, name,
      [&](FunctionSignature &signature) {
        signature.AddParameter("name", VarcharType(factory),
                               FunctionParameterKind::POSITIONAL_ONLY);
      },
      kwargs, bind, init, exec, doc);
  RegisterFunction(
      extension, factory, name,
      [&](FunctionSignature &signature) {
        signature.AddParameter("handle", VarcharMapType(factory),
                               FunctionParameterKind::POSITIONAL_ONLY);
      },
      kwargs, bind, init, exec, doc);
}

} // namespace

void S3Functions::Register(Extension &extension, Factory &factory) {
  const KwargList with_region_secret{{"region", "VARCHAR"},
                                     {"secret", "VARCHAR"}};

  RegisterFunction(extension, factory, "s3_buckets", [](FunctionSignature &) {},
                   with_region_secret, S3BucketsBind, S3BucketsInit,
                   S3BucketsFun,
                   {"Lists the general-purpose S3 buckets the account owns, "
                    "with each bucket's region and creation time. "
                    "`region` filters to one region; without it every region "
                    "in the partition is listed.",
                    "FROM s3_buckets(region := 'eu-central-1')"});

  RegisterFunction(
      extension, factory, "s3_create_bucket",
      [&](FunctionSignature &signature) {
        signature.AddParameter("name", VarcharType(factory));
      },
      {{"region", "VARCHAR"},
       {"tags", "MAP(VARCHAR, VARCHAR)"},
       {"versioning", "BOOLEAN"},
       {"block_public_access", "BOOLEAN"},
       {"secret", "VARCHAR"},
       // Typed BOOLEAN rather than a string: a value that failed to parse would
       // fall through to false and create a real bucket.
       {"dry_run", "BOOLEAN"}},
      CreateBucketBind, OnceInit<CreateBucketBindData>, CreateBucketFun,
      {"Creates a general-purpose S3 bucket in `region`, tags it with "
       "`created-by = duckdb` plus `tags`, and "
       "optionally enables versioning and blocks public access. Returns a "
       "handle MAP the other s3_* functions "
       "accept in place of the name. `dry_run` resolves region and credentials "
       "and makes no S3 call.",
       "FROM s3_create_bucket('my-bucket', region := 'eu-central-1', "
       "versioning := true, tags := MAP {'team': "
       "'data'})"});

  RegisterBucketFunction(extension, factory, "s3_get_bucket",
                         with_region_secret, GetBucketBind,
                         OnceInit<BucketBindData>, GetBucketFun,
                         {"Returns one row for a bucket given by name or "
                          "handle: its region as S3 reports it, ARN, "
                          "versioning status and whether all public access is "
                          "blocked. Fails with NoSuchBucket "
                          "when the bucket does not exist.",
                          "FROM s3_get_bucket('my-bucket')"});
  RegisterBucketFunction(extension, factory, "s3_bucket_tags",
                         with_region_secret, BucketTagsBind, TagsInit,
                         BucketTagsFun,
                         {"Returns a bucket's tags as (key, value) rows; zero "
                          "rows for an untagged bucket.",
                          "FROM s3_bucket_tags('my-bucket')"});

  RegisterBucketFunction(
      extension, factory, "s3_update_bucket",
      {{"tags", "MAP(VARCHAR, VARCHAR)"},
       {"versioning", "BOOLEAN"},
       {"block_public_access", "BOOLEAN"},
       {"region", "VARCHAR"},
       {"secret", "VARCHAR"},
       {"dry_run", "BOOLEAN"}},
      UpdateBucketBind, OnceInit<UpdateBucketBindData>, UpdateBucketFun,
      {"Changes a bucket's tags, versioning and public-access block, in that "
       "order; pass non-empty tags or a "
       "setting. `tags` merges into the existing set and a NULL value removes "
       "a key; `versioning := false` "
       "suspends, since S3 cannot disable versioning. `dry_run` reports the "
       "result without writing.",
       "FROM s3_update_bucket('my-bucket', tags := MAP {'owner': NULL}, "
       "block_public_access := true)"});

  RegisterBucketFunction(
      extension, factory, "s3_delete_bucket",
      {{"cascade", "BOOLEAN"},
       {"region", "VARCHAR"},
       {"secret", "VARCHAR"},
       {"dry_run", "BOOLEAN"}},
      DeleteBucketBind, OnceInit<DeleteBucketBindData>, DeleteBucketFun,
      {"Deletes a bucket given by name or handle. S3 only deletes an empty "
       "bucket; `cascade := true` first "
       "removes every object version and delete marker, irreversibly. "
       "`dry_run` counts what a cascade would "
       "remove.",
       "FROM s3_delete_bucket('my-bucket', cascade := true)"});
}

} // namespace duckdb_aws
