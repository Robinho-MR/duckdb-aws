#include "cloudformation_functions.hpp"
#include "aws_client.hpp"
#include "aws_http_client.hpp"
#include "utils/utils.hpp"

#include <aws/cloudformation/CloudFormationClient.h>
#include <aws/cloudformation/model/Capability.h>
#include <aws/cloudformation/model/CreateStackRequest.h>
#include <aws/cloudformation/model/DeleteStackRequest.h>
#include <aws/cloudformation/model/DescribeStacksRequest.h>
#include <aws/cloudformation/model/GetTemplateSummaryRequest.h>
#include <aws/cloudformation/model/ListStacksRequest.h>
#include <aws/cloudformation/model/Parameter.h>
#include <aws/cloudformation/model/StackStatus.h>
#include <aws/cloudformation/model/Tag.h>
#include <aws/core/utils/DateTime.h>
#include <aws/core/utils/json/JsonSerializer.h>

#include <cctype>
#include <set>

namespace duckdb_aws {

namespace {

//! Aws::String only differs from std::string when the SDK is built with
//! USE_AWS_MEMORY_MANAGEMENT (a custom allocator). Copying by range rather than
//! via the C string is exact under both builds: no strlen, and embedded NULs
//! survive.
string FromAws(const Aws::String &s) { return {s.data(), s.size()}; }

std::shared_ptr<Aws::Auth::AWSCredentialsProvider>
CloudFormationCredentialsProvider(Context &context) {
  auto secret = FindAwsSecret(context, "");
  return CredentialsProviderFromSecret(secret, "CloudFormation");
}

//! Case-sensitive, insertion-order-preserving string map: assigning an existing
//! key replaces its value in place, so the order is that of first insertion.
//! Case-sensitive because AWS tag keys and CloudFormation parameter names are.
class OrderedStringMap {
public:
  void Set(const string &key, const string &value) {
    for (auto &entry : entries) {
      if (entry.first == key) {
        entry.second = value;
        return;
      }
    }
    entries.emplace_back(key, value);
  }
  bool Contains(const string &key) const {
    for (auto &entry : entries) {
      if (entry.first == key) {
        return true;
      }
    }
    return false;
  }
  vector<std::pair<string, string>>::const_iterator begin() const {
    return entries.begin();
  }
  vector<std::pair<string, string>>::const_iterator end() const {
    return entries.end();
  }

private:
  vector<std::pair<string, string>> entries;
};

OrderedStringMap UnpackStringMap(const Value &map_value) {
  OrderedStringMap out;
  for (auto &entry : MapEntries(map_value)) {
    if (entry.first.IsNull()) {
      continue;
    }
    out.Set(GetString(entry.first),
            entry.second.IsNull() ? string() : GetString(entry.second));
  }
  return out;
}

//! Case-insensitive lookup in a MAP(VARCHAR, VARCHAR), the last of several
//! matching keys winning; "" when absent.
string LookupCI(const Value &map_value, const string &key) {
  string result;
  for (auto &entry : MapEntries(map_value)) {
    if (entry.first.IsNull() || !CIEquals(GetString(entry.first), key)) {
      continue;
    }
    result = entry.second.IsNull() ? string() : GetString(entry.second);
  }
  return result;
}

using StringPairs = vector<std::pair<string, std::optional<string>>>;

bool LooksLikeUrl(const string &s) {
  return StartsWith(s, "http://") || StartsWith(s, "https://");
}

//! Coerce a free-form string into a CFN-name-safe fragment ([a-zA-Z0-9-]).
string SanitizeNameFragment(const string &in) {
  string out;
  for (char c : in) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '-') {
      out += c;
    } else {
      out += '-';
    }
  }
  return out;
}

//! Stem of a URL's last path segment: https://host/path/quack.yaml -> "quack".
string UrlBasenameStem(const string &url) {
  auto slash = url.find_last_of('/');
  string base = (slash == string::npos) ? url : url.substr(slash + 1);
  auto qmark = base.find('?');
  if (qmark != string::npos) {
    base = base.substr(0, qmark);
  }
  auto dot = base.find_last_of('.');
  if (dot != string::npos && dot > 0) {
    base = base.substr(0, dot);
  }
  return SanitizeNameFragment(base);
}

//! Per-process session id used for the duckdb-session-id auto-tag on every
//! stack this extension creates. Lazy-initialised on first use, then stable
//! for the lifetime of the duckdb-aws extension load. 12 hex characters of
//! randomness keep the resulting CFN ARN within CloudFormation's limits.
const string &SessionId() {
  static const string id = ShortRandHex();
  return id;
}

//! CFN's StackName API parameter is capped at 128 chars. The ARN is
//! `arn:aws:cloudformation:<region>:<account>:stack/<name>/<cfn-uuid>` —
//! structural+region(≤14)+account(12)+slashes(2)+cfn-uuid(36) ≤ 94, so the
//! name budget is 128 - 94 = 34 chars (worst case across regions).
constexpr idx_t MAX_STACK_NAME_LEN = 34;
constexpr idx_t MAX_PREFIX_LEN =
    MAX_STACK_NAME_LEN - 12 - 1; // 21: '<prefix>-<12hex>'

//! Set once by the functions that produce a single row.
struct FinishedState {
  bool finished = false;
};

void FinishedInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<FinishedState>();
}

string IsoTime(const Aws::Utils::DateTime &dt) {
  return FromAws(dt.ToGmtString(Aws::Utils::DateFormat::ISO_8601));
}

} // namespace

//===--------------------------------------------------------------------===//
// cloudformation_create_stack(template) [name :=, template_parameters :=,
//                                        tags :=, region :=, dry_run :=]
//===--------------------------------------------------------------------===//

namespace {

struct CloudFormationCreateStackBindData {
  string template_arg;
  string name_arg;
  //! Case-sensitive: CloudFormation treats `foo` and `Foo` as distinct
  //! parameters.
  OrderedStringMap template_parameters;
  string region;
  OrderedStringMap tags_override;
  bool dry_run = false;
};

void CloudFormationCreateStackBind(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  CloudFormationCreateStackBindData result;

  auto template_arg = input.GetConstantArgument(0);
  if (template_arg.IsNull()) {
    throw InvalidInputException(
        "cloudformation_create_stack: the template argument must not be NULL");
  }
  result.template_arg = GetString(template_arg);

  auto name = NamedArgument(input, "name");
  if (name && !name->IsNull()) {
    result.name_arg = GetString(*name);
  }
  auto region = NamedArgument(input, "region");
  if (region && !region->IsNull()) {
    result.region = GetString(*region);
  }
  auto template_parameters = NamedArgument(input, "template_parameters");
  if (template_parameters) {
    result.template_parameters = UnpackStringMap(*template_parameters);
  }
  auto tags = NamedArgument(input, "tags");
  if (tags) {
    result.tags_override = UnpackStringMap(*tags);
  }
  auto dry_run = NamedArgument(input, "dry_run");
  if (dry_run) {
    result.dry_run = !dry_run->IsNull() && dry_run->Get<bool>();
  }

  // region is validated in the execution function, not here: throwing during
  // bind would preempt column resolution, and the tests rely on a missing
  // output column surfacing as a binder error rather than being masked by this
  // check.

  // The schema does not depend on dry_run: a dry run resolves and validates
  // exactly as a real create does, it just never calls CreateStack. Only the
  // handle differs - it is NULL when nothing was created, which also stops a
  // dry-run row from being fed to cloudformation_describe_stack/_delete_stack.
  input.AddResultColumn("handle", VarcharMapType(factory));
  input.AddResultColumn("stack_name", VarcharType(factory));
  input.AddResultColumn("region", VarcharType(factory));
  input.AddResultColumn("parameters", VarcharMapType(factory));
  input.AddResultColumn("tags", VarcharMapType(factory));
  input.AddResultColumn("capabilities", factory.ParseType("VARCHAR[]"));
  input.AddResultColumn("description", VarcharType(factory));
  input.SetBindData<CloudFormationCreateStackBindData>(std::move(result));
}

//! Everything cloudformation_create_stack derives from its arguments before it
//! mutates anything: the resolved stack name, the parameters and tags that
//! would be sent, and the capabilities the template demands. Producing this is
//! a read-only operation (one GetTemplateSummary call), so it is shared by the
//! real create path and by dry_run.
struct ResolvedStackRequest {
  string stack_name;
  bool template_is_url = false;
  //! The parameters sent with the request: exactly what the caller supplied.
  Aws::Vector<Aws::CloudFormation::Model::Parameter> parameters;
  //! Template defaults for the declared parameters the caller did not supply
  //! (NoEcho ones excluded), so the result row can report the effective
  //! parameter set the stack runs with. Not sent: CloudFormation applies them
  //! itself.
  vector<std::pair<string, string>> defaulted_parameters;
  Aws::Vector<Aws::CloudFormation::Model::Tag> tags;
  Aws::Vector<Aws::CloudFormation::Model::Capability> capabilities;
  string description;
};

//! Resolve the caller's arguments into a validated CreateStack request. Throws
//! on any input the template cannot accept, so callers reach CreateStack only
//! with a request CloudFormation has a chance of honouring.
ResolvedStackRequest
ResolveStackRequest(Aws::CloudFormation::CloudFormationClient &client,
                    const CloudFormationCreateStackBindData &data) {
  ResolvedStackRequest resolved;
  resolved.template_is_url = LooksLikeUrl(data.template_arg);

  // Ask CloudFormation to parse the template: declared parameters, required
  // capabilities, and the Metadata section.
  Aws::CloudFormation::Model::GetTemplateSummaryRequest summary_req;
  if (resolved.template_is_url) {
    summary_req.SetTemplateURL(data.template_arg.c_str());
  } else {
    summary_req.SetTemplateBody(data.template_arg.c_str());
  }
  auto summary_outcome = client.GetTemplateSummary(summary_req);
  if (!summary_outcome.IsSuccess()) {
    const auto &err = summary_outcome.GetError();
    throw IOException(
        Format("CloudFormation GetTemplateSummary failed: %s - %s",
               FromAws(err.GetExceptionName()), FromAws(err.GetMessage())));
  }
  const auto &summary = summary_outcome.GetResult();
  resolved.capabilities = summary.GetCapabilities();
  resolved.description = FromAws(summary.GetDescription());

  // A declared parameter with no default must be supplied by the caller.
  // Track those separately so we can report the ones left unsatisfied below.
  std::set<string> declared_params;
  std::set<string> unsatisfied_params;
  for (const auto &pd : summary.GetParameters()) {
    auto key = FromAws(pd.GetParameterKey());
    declared_params.insert(key);
    if (!pd.DefaultValueHasBeenSet()) {
      unsatisfied_params.insert(key);
    } else if (!data.template_parameters.Contains(key) && !pd.GetNoEcho()) {
      resolved.defaulted_parameters.emplace_back(key,
                                                 FromAws(pd.GetDefaultValue()));
    }
  }

  string metadata_stack_name;
  if (!summary.GetMetadata().empty()) {
    Aws::Utils::Json::JsonValue meta(summary.GetMetadata());
    if (meta.WasParseSuccessful()) {
      auto view = meta.View();
      if (view.KeyExists("StackName")) {
        metadata_stack_name = FromAws(view.GetString("StackName"));
      }
    }
  }

  // Resolve the stack name. Cap autogenerated prefixes so the full ARN
  // stays within CloudFormation's 128-char StackName API limit. Reject
  // explicit names that exceed the limit.
  if (!data.name_arg.empty()) {
    // Explicit name
    if (data.name_arg.size() > MAX_STACK_NAME_LEN) {
      throw InvalidInputException(
          Format("cloudformation_create_stack: explicit name '%s' is %llu "
                 "chars; max %llu "
                 "(resulting CFN stack ARN length is bounded to 128 chars)",
                 data.name_arg, (unsigned long long)data.name_arg.size(),
                 (unsigned long long)MAX_STACK_NAME_LEN));
    }
    resolved.stack_name = data.name_arg;
  } else {
    // Auto-generate prefix, then append UUID
    string prefix;
    if (!metadata_stack_name.empty()) {
      prefix = SanitizeNameFragment(metadata_stack_name);
    } else if (resolved.template_is_url) {
      prefix = UrlBasenameStem(data.template_arg);
    }
    if (prefix.empty()) {
      prefix = "duckdb-aws";
    }
    if (prefix.size() > MAX_PREFIX_LEN) {
      prefix = prefix.substr(0, MAX_PREFIX_LEN);
    }
    resolved.stack_name = prefix + "-" + ShortRandHex();
  }

  // Every key must name a parameter the template declares. No key is reserved:
  // credentials come from CREATE SECRET, so a template is free to declare a
  // parameter called Region or Profile without it being swallowed as config.
  for (auto &kv : data.template_parameters) {
    if (!declared_params.count(kv.first)) {
      throw InvalidInputException(
          Format("cloudformation_create_stack: template_parameters['%s'] is "
                 "not a parameter declared by the template",
                 kv.first));
    }
    unsatisfied_params.erase(kv.first);
    Aws::CloudFormation::Model::Parameter param;
    param.SetParameterKey(kv.first.c_str());
    param.SetParameterValue(kv.second.c_str());
    resolved.parameters.push_back(param);
  }

  // Whatever is left declares no default and was not supplied: CreateStack
  // would fail server-side. Report every one of them, not just the first.
  if (!unsatisfied_params.empty()) {
    throw InvalidInputException(
        Format("cloudformation_create_stack: the template requires "
               "parameter(s) %s, which have no "
               "default and were not supplied in template_parameters",
               Join(vector<string>(unsatisfied_params.begin(),
                                   unsatisfied_params.end()),
                    ", ")));
  }

  // Tags: provenance auto-tags first, then caller-supplied extras (which
  // override on key collision because they're applied last). Set gives
  // last-wins override while keeping insertion order.
  OrderedStringMap tags;
  tags.Set("created-by", "duckdb-aws");
  tags.Set("created-by-version", DUCKDB_AWS_GIT_SHA);
  tags.Set("duckdb-version", LibraryVersion());
  tags.Set("duckdb-session-id", SessionId());
  if (!metadata_stack_name.empty()) {
    tags.Set("stack-name", metadata_stack_name);
  }
  for (auto &kv : data.tags_override) {
    tags.Set(kv.first, kv.second);
  }
  for (auto &kv : tags) {
    Aws::CloudFormation::Model::Tag t;
    t.SetKey(kv.first.c_str());
    t.SetValue(kv.second.c_str());
    resolved.tags.push_back(t);
  }

  return resolved;
}

void CloudFormationCreateStackFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<CloudFormationCreateStackBindData>();
  auto &state = input.GetGlobalState<FinishedState>();
  if (state.finished) {
    return;
  }

  const string &region = data.region;
  if (region.empty()) {
    throw InvalidInputException("cloudformation_create_stack: region is "
                                "required - set the region:= named parameter");
  }

  // Credentials come from CREATE SECRET / the default chain, exactly as they do
  // for describe_stack, delete_stack and list_stacks. Accepting per-call
  // credential overrides here and nowhere else meant a stack created under an
  // assumed role could not be deleted through this extension.
  auto provider = CloudFormationCredentialsProvider(context);
  auto client_config = BuildClientConfigWithCa();
  client_config.region = region.c_str();
  Aws::CloudFormation::CloudFormationClient cloudformation_client(
      provider, client_config);

  auto resolved = ResolveStackRequest(cloudformation_client, data);

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();

  // A dry run stops here: everything above is read-only, everything below
  // mutates. The handle stays NULL because no stack exists to refer to.
  if (data.dry_run) {
    SetOutputNull(output, 0, 0);
  } else {
    Aws::CloudFormation::Model::CreateStackRequest req;
    req.SetStackName(resolved.stack_name.c_str());
    if (resolved.template_is_url) {
      req.SetTemplateURL(data.template_arg.c_str());
    } else {
      req.SetTemplateBody(data.template_arg.c_str());
    }
    if (!resolved.parameters.empty()) {
      req.SetParameters(resolved.parameters);
    }
    if (!resolved.capabilities.empty()) {
      req.SetCapabilities(resolved.capabilities);
    }
    if (!resolved.tags.empty()) {
      req.SetTags(resolved.tags);
    }

    auto outcome = cloudformation_client.CreateStack(req);
    if (!outcome.IsSuccess()) {
      const auto &err = outcome.GetError();
      throw IOException(Format("CloudFormation CreateStack failed: %s - %s",
                               FromAws(err.GetExceptionName()),
                               FromAws(err.GetMessage())));
    }
    string stack_id = FromAws(outcome.GetResult().GetStackId());
    SetOutput(output, 0, 0,
              VarcharMap(factory, {{"stack_name", resolved.stack_name},
                                   {"stack_id", stack_id},
                                   {"region", region}}));
  }

  // Effective parameters: the caller's values, then the template defaults
  // filling in the rest.
  StringPairs parameters;
  for (const auto &p : resolved.parameters) {
    parameters.emplace_back(FromAws(p.GetParameterKey()),
                            FromAws(p.GetParameterValue()));
  }
  for (const auto &p : resolved.defaulted_parameters) {
    parameters.emplace_back(p.first, p.second);
  }
  StringPairs tags;
  for (const auto &t : resolved.tags) {
    tags.emplace_back(FromAws(t.GetKey()), FromAws(t.GetValue()));
  }
  vector<string> capabilities;
  for (const auto &c : resolved.capabilities) {
    capabilities.push_back(FromAws(
        Aws::CloudFormation::Model::CapabilityMapper::GetNameForCapability(c)));
  }

  SetOutput(output, 1, 0, VarcharValue(factory, resolved.stack_name));
  SetOutput(output, 2, 0, VarcharValue(factory, region));
  SetOutput(output, 3, 0, VarcharMap(factory, parameters));
  SetOutput(output, 4, 0, VarcharMap(factory, tags));
  SetOutput(output, 5, 0, VarcharList(factory, capabilities));
  SetOutput(output, 6, 0, VarcharOrNull(factory, resolved.description));
  SetOutputSize(output, 1);
  state.finished = true;
}

} // namespace

//===--------------------------------------------------------------------===//
// Shared handle parsing (cloudformation_describe_stack / cloudformation_outputs
// / cloudformation_delete_stack)
//===--------------------------------------------------------------------===//

namespace {

struct CloudFormationHandle {
  string stack_ref; // stack_id (ARN) when present, else stack_name
  string stack_name;
  string stack_id;
  string region;
};

CloudFormationHandle ParseHandle(const Value &handle_value,
                                 const char *fn_name) {
  CloudFormationHandle h;
  h.stack_id = LookupCI(handle_value, "stack_id");
  h.stack_name = LookupCI(handle_value, "stack_name");
  h.region = LookupCI(handle_value, "region");
  h.stack_ref = !h.stack_id.empty() ? h.stack_id : h.stack_name;
  if (h.stack_ref.empty()) {
    throw InvalidInputException(
        Format("%s: handle must contain 'stack_id' or 'stack_name'", fn_name));
  }
  if (h.region.empty()) {
    throw InvalidInputException(
        Format("%s: handle is missing 'region'", fn_name));
  }
  return h;
}

//! The (key, value) pairs of a stack's tags and outputs, for the MAP columns.
StringPairs StackTags(const Aws::CloudFormation::Model::Stack &stack) {
  StringPairs result;
  for (const auto &t : stack.GetTags()) {
    result.emplace_back(FromAws(t.GetKey()), FromAws(t.GetValue()));
  }
  return result;
}

StringPairs StackOutputs(const Aws::CloudFormation::Model::Stack &stack) {
  StringPairs result;
  for (const auto &o : stack.GetOutputs()) {
    result.emplace_back(FromAws(o.GetOutputKey()), FromAws(o.GetOutputValue()));
  }
  return result;
}

//===--------------------------------------------------------------------===//
// cloudformation_describe_stack(handle)
//===--------------------------------------------------------------------===//

struct CloudFormationDescribeStackBindData {
  CloudFormationHandle handle;
};

void AddStackColumns(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  for (auto &col :
       {"region", "stack_name", "stack_id", "status", "status_reason",
        "creation_time", "last_updated_time", "description"}) {
    input.AddResultColumn(col, VarcharType(factory));
  }
}

void CloudFormationDescribeStackBind(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  CloudFormationDescribeStackBindData result;
  result.handle = ParseHandle(input.GetConstantArgument(0),
                              "cloudformation_describe_stack");
  AddStackColumns(input);
  input.AddResultColumn("tags", VarcharMapType(factory));
  input.AddResultColumn("outputs", VarcharMapType(factory));
  input.SetBindData<CloudFormationDescribeStackBindData>(std::move(result));
}

void CloudFormationDescribeStackFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<CloudFormationDescribeStackBindData>();
  auto &state = input.GetGlobalState<FinishedState>();
  if (state.finished) {
    return;
  }

  auto provider = CloudFormationCredentialsProvider(context);
  auto cfg = BuildClientConfigWithCa();
  cfg.region = data.handle.region.c_str();
  Aws::CloudFormation::CloudFormationClient cloudformation_client(provider,
                                                                  cfg);

  Aws::CloudFormation::Model::DescribeStacksRequest req;
  req.SetStackName(data.handle.stack_ref.c_str());
  auto outcome = cloudformation_client.DescribeStacks(req);
  if (!outcome.IsSuccess()) {
    const auto &err = outcome.GetError();
    throw IOException(Format("CloudFormation DescribeStacks failed: %s - %s",
                             FromAws(err.GetExceptionName()),
                             FromAws(err.GetMessage())));
  }
  const auto &stacks = outcome.GetResult().GetStacks();
  if (stacks.empty()) {
    throw IOException(
        Format("CloudFormation DescribeStacks returned no stack for '%s'",
               data.handle.stack_ref));
  }
  const auto &stack = stacks[0];

  string status = FromAws(
      Aws::CloudFormation::Model::StackStatusMapper::GetNameForStackStatus(
          stack.GetStackStatus()));
  string reason = FromAws(stack.GetStackStatusReason());
  string created = IsoTime(stack.GetCreationTime());
  string updated;
  if (stack.LastUpdatedTimeHasBeenSet()) {
    updated = IsoTime(stack.GetLastUpdatedTime());
  }
  string description = FromAws(stack.GetDescription());

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, VarcharValue(factory, data.handle.region));
  SetOutput(output, 1, 0, VarcharValue(factory, FromAws(stack.GetStackName())));
  SetOutput(output, 2, 0, VarcharValue(factory, FromAws(stack.GetStackId())));
  SetOutput(output, 3, 0, VarcharValue(factory, status));
  SetOutput(output, 4, 0, VarcharOrNull(factory, reason));
  SetOutput(output, 5, 0, VarcharOrNull(factory, created));
  SetOutput(output, 6, 0, VarcharOrNull(factory, updated));
  SetOutput(output, 7, 0, VarcharOrNull(factory, description));
  SetOutput(output, 8, 0, VarcharMap(factory, StackTags(stack)));
  SetOutput(output, 9, 0, VarcharMap(factory, StackOutputs(stack)));
  SetOutputSize(output, 1);
  state.finished = true;
}

//===--------------------------------------------------------------------===//
// cloudformation_delete_stack(handle)
//===--------------------------------------------------------------------===//

struct CloudFormationDeleteStackBindData {
  explicit CloudFormationDeleteStackBindData(Value handle_value_p)
      : handle_value(std::move(handle_value_p)) {}
  CloudFormationHandle handle;
  Value handle_value; // original MAP, echoed back verbatim
  bool dry_run = false;
};

void CloudFormationDeleteStackBind(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  CloudFormationDeleteStackBindData result(input.GetConstantArgument(0));
  result.handle =
      ParseHandle(result.handle_value, "cloudformation_delete_stack");
  auto dry_run = NamedArgument(input, "dry_run");
  if (dry_run) {
    result.dry_run = !dry_run->IsNull() && dry_run->Get<bool>();
  }

  input.AddResultColumn("handle", VarcharMapType(factory));
  input.AddResultColumn("stack_name", VarcharType(factory));
  input.AddResultColumn("stack_id", VarcharType(factory));
  input.AddResultColumn("region", VarcharType(factory));
  input.AddResultColumn("exists", factory.ParseType("BOOLEAN"));
  input.AddResultColumn("status", VarcharType(factory));
  input.AddResultColumn("termination_protection", factory.ParseType("BOOLEAN"));
  input.SetBindData<CloudFormationDeleteStackBindData>(std::move(result));
}

void SetOptionalBool(Factory &factory, DataChunk &output, idx_t column,
                     const std::optional<bool> &value) {
  if (value) {
    SetOutput(output, column, 0, BoolValue(factory, *value));
  } else {
    SetOutputNull(output, column, 0);
  }
}

void CloudFormationDeleteStackFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<CloudFormationDeleteStackBindData>();
  auto &state = input.GetGlobalState<FinishedState>();
  if (state.finished) {
    return;
  }

  auto provider = CloudFormationCredentialsProvider(context);
  auto cfg = BuildClientConfigWithCa();
  cfg.region = data.handle.region.c_str();
  Aws::CloudFormation::CloudFormationClient cloudformation_client(provider,
                                                                  cfg);

  // Describe first, on both paths, so the row says the same thing whether or
  // not the delete fired. DeleteStack itself performs these checks server-side,
  // so a failure here is never worth aborting a real delete over: swallow it
  // and let DeleteStack report the authoritative error. On a dry run there is
  // no such second chance, so anything other than "no such stack" is raised.
  std::optional<bool> exists;   // NULL when DescribeStacks could not answer
  std::optional<string> status; // NULL when the stack is gone or unknown
  std::optional<bool>
      termination_protection; // NULL when not reported by CloudFormation
  Aws::CloudFormation::Model::DescribeStacksRequest desc_req;
  desc_req.SetStackName(data.handle.stack_ref.c_str());
  auto desc_outcome = cloudformation_client.DescribeStacks(desc_req);
  if (desc_outcome.IsSuccess()) {
    const auto &stacks = desc_outcome.GetResult().GetStacks();
    if (stacks.empty()) {
      exists = false;
    } else {
      const auto &stack = stacks[0];
      exists = true;
      status = FromAws(
          Aws::CloudFormation::Model::StackStatusMapper::GetNameForStackStatus(
              stack.GetStackStatus()));
      if (stack.EnableTerminationProtectionHasBeenSet()) {
        termination_protection = stack.GetEnableTerminationProtection();
      }
    }
  } else {
    const auto &err = desc_outcome.GetError();
    // CloudFormation reports an absent stack as ValidationError. DeleteStack is
    // idempotent there - it succeeds - so a dry run must report the absence
    // rather than raise, or it would predict a failure that never happens.
    if (FromAws(err.GetExceptionName()) == "ValidationError") {
      exists = false;
    } else if (data.dry_run) {
      throw IOException(Format("CloudFormation DescribeStacks failed: %s - %s",
                               FromAws(err.GetExceptionName()),
                               FromAws(err.GetMessage())));
    }
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();

  // A dry run stops here. The handle is NULL because nothing was deleted, which
  // also keeps a dry-run row from being mistaken for proof of deletion.
  if (data.dry_run) {
    SetOutputNull(output, 0, 0);
  } else {
    Aws::CloudFormation::Model::DeleteStackRequest req;
    req.SetStackName(data.handle.stack_ref.c_str());
    auto outcome = cloudformation_client.DeleteStack(req);
    if (!outcome.IsSuccess()) {
      const auto &err = outcome.GetError();
      throw IOException(Format("CloudFormation DeleteStack failed: %s - %s",
                               FromAws(err.GetExceptionName()),
                               FromAws(err.GetMessage())));
    }
    // Pass-through: echo the input handle byte-for-byte. Any extra keys the
    // caller put in (annotations, timestamps, custom metadata) survive intact.
    SetOutput(output, 0, 0, data.handle_value);
  }

  SetOutput(output, 1, 0, VarcharOrNull(factory, data.handle.stack_name));
  SetOutput(output, 2, 0, VarcharOrNull(factory, data.handle.stack_id));
  SetOutput(output, 3, 0, VarcharValue(factory, data.handle.region));
  SetOptionalBool(factory, output, 4, exists);
  SetOutput(output, 5, 0, OptionalVarchar(factory, status));
  SetOptionalBool(factory, output, 6, termination_protection);
  SetOutputSize(output, 1);
  state.finished = true;
}

//===--------------------------------------------------------------------===//
// cloudformation_list_stacks([region := ...] [status_filter := ...])
//===--------------------------------------------------------------------===//

struct CloudFormationListStacksRow {
  string region;
  string stack_name;
  string stack_id;
  string status;
  string status_reason;
  string creation_time;
  string last_updated_time;
  string description;
};

struct CloudFormationListStacksBindData {
  string region;
  vector<Aws::CloudFormation::Model::StackStatus> status_filter;
};

struct CloudFormationListStacksState {
  bool initialized = false;
  vector<CloudFormationListStacksRow> rows;
  idx_t cursor = 0;
};

void CloudFormationListStacksInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<CloudFormationListStacksState>();
}

void CloudFormationListStacksBind(TableFunction::BindInput &input) {
  CloudFormationListStacksBindData result;

  auto region = input.GetConstantArgument(0);
  if (region.IsNull()) {
    throw InvalidInputException(
        "cloudformation_list_stacks: region must not be NULL");
  }
  result.region = GetString(region);
  if (result.region.empty()) {
    throw InvalidInputException(
        "cloudformation_list_stacks: region must not be empty");
  }

  auto status_filter = NamedArgument(input, "status_filter");
  if (status_filter && !status_filter->IsNull()) {
    for (auto &child : ListElements(*status_filter)) {
      if (child.IsNull()) {
        continue;
      }
      auto str = GetString(child);
      auto status_enum =
          Aws::CloudFormation::Model::StackStatusMapper::GetStackStatusForName(
              str.c_str());
      if (status_enum == Aws::CloudFormation::Model::StackStatus::NOT_SET) {
        throw InvalidInputException(
            Format("cloudformation_list_stacks: unknown stack status '%s' in "
                   "status_filter",
                   str));
      }
      result.status_filter.push_back(status_enum);
    }
  }

  AddStackColumns(input);
  input.SetBindData<CloudFormationListStacksBindData>(std::move(result));
}

void CloudFormationListStacksFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  auto &data = input.GetBindData<CloudFormationListStacksBindData>();
  auto &state = input.GetGlobalState<CloudFormationListStacksState>();

  if (!state.initialized) {
    auto provider = CloudFormationCredentialsProvider(context);
    auto cfg = BuildClientConfigWithCa();
    cfg.region = data.region.c_str();
    Aws::CloudFormation::CloudFormationClient cloudformation_client(provider,
                                                                    cfg);

    Aws::String next_token;
    do {
      Aws::CloudFormation::Model::ListStacksRequest req;
      if (!data.status_filter.empty()) {
        req.SetStackStatusFilter(data.status_filter);
      }
      if (!next_token.empty()) {
        req.SetNextToken(next_token);
      }
      auto outcome = cloudformation_client.ListStacks(req);
      if (!outcome.IsSuccess()) {
        const auto &err = outcome.GetError();
        throw IOException(Format("CloudFormation ListStacks failed: %s - %s",
                                 FromAws(err.GetExceptionName()),
                                 FromAws(err.GetMessage())));
      }
      const auto &res = outcome.GetResult();
      for (const auto &s : res.GetStackSummaries()) {
        CloudFormationListStacksRow row;
        row.region = data.region;
        row.stack_name = FromAws(s.GetStackName());
        row.stack_id = FromAws(s.GetStackId());
        row.status = FromAws(Aws::CloudFormation::Model::StackStatusMapper::
                                 GetNameForStackStatus(s.GetStackStatus()));
        row.status_reason = FromAws(s.GetStackStatusReason());
        row.creation_time = IsoTime(s.GetCreationTime());
        if (s.LastUpdatedTimeHasBeenSet()) {
          row.last_updated_time = IsoTime(s.GetLastUpdatedTime());
        }
        row.description = FromAws(s.GetTemplateDescription());
        state.rows.push_back(row);
      }
      next_token = res.GetNextToken();
    } while (!next_token.empty());
    state.initialized = true;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    auto &r = state.rows[state.cursor + i];
    SetOutput(output, 0, i, VarcharValue(factory, r.region));
    SetOutput(output, 1, i, VarcharValue(factory, r.stack_name));
    SetOutput(output, 2, i, VarcharValue(factory, r.stack_id));
    SetOutput(output, 3, i, VarcharValue(factory, r.status));
    SetOutput(output, 4, i, VarcharOrNull(factory, r.status_reason));
    SetOutput(output, 5, i, VarcharOrNull(factory, r.creation_time));
    SetOutput(output, 6, i, VarcharOrNull(factory, r.last_updated_time));
    SetOutput(output, 7, i, VarcharOrNull(factory, r.description));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

//===--------------------------------------------------------------------===//
// cloudformation_describe_stacks([region | region_list])
//
// DescribeStacks with no stack name: every stack in the region(s) (paginated),
// carrying tags and outputs — the tag-and-output-bearing counterpart to the
// tag-less cloudformation_list_stacks. DELETE_COMPLETE stacks are not returned.
//
// Three overloads: no argument sweeps all default regions in parallel; a single
// VARCHAR is one region (its error is thrown); a LIST(VARCHAR) is those regions
// in parallel. The parallel variants fan out one thread per region and turn a
// region that errors (denied/unreachable) into an error row rather than failing
// the whole sweep.
//===--------------------------------------------------------------------===//

struct CloudFormationDescribeStacksRow {
  string region;
  string stack_name;
  string stack_id;
  string status;
  string status_reason;
  string creation_time;
  string last_updated_time;
  string description;
  //! Absent (NULL) on an error sentinel row.
  std::optional<StringPairs> tags;
  std::optional<StringPairs> outputs;
  // Empty for a real stack; the AWS error message for a failed-region sentinel
  // row (region set, all stack columns NULL). Discriminates the two row kinds:
  // real stacks have error IS NULL. Named generically (not region_error) so it
  // can carry other, non-region error conditions later.
  string error;
};

// Fetch all stacks in one region (paginated), appending to `out`. Throws on AWS
// error.
void DescribeRegionStacks(
    const InstanceRef &instance,
    const std::shared_ptr<Aws::Auth::AWSCredentialsProvider> &provider,
    const string &region, vector<CloudFormationDescribeStacksRow> &out) {
  // Runs on a fan-out thread, where the thread-local binding set by the table
  // function does not reach, so establish one here.
  AwsInstanceBinding aws_binding(instance);
  auto cfg = BuildClientConfigWithCa();
  cfg.region = region.c_str();
  Aws::CloudFormation::CloudFormationClient cloudformation_client(provider,
                                                                  cfg);

  Aws::String next_token;
  do {
    Aws::CloudFormation::Model::DescribeStacksRequest req;
    if (!next_token.empty()) {
      req.SetNextToken(next_token);
    }
    auto outcome = cloudformation_client.DescribeStacks(req);
    if (!outcome.IsSuccess()) {
      const auto &err = outcome.GetError();
      throw IOException(Format("CloudFormation DescribeStacks failed: %s - %s",
                               FromAws(err.GetExceptionName()),
                               FromAws(err.GetMessage())));
    }
    const auto &res = outcome.GetResult();
    for (const auto &stack : res.GetStacks()) {
      CloudFormationDescribeStacksRow row;
      row.region = region;
      row.stack_name = FromAws(stack.GetStackName());
      row.stack_id = FromAws(stack.GetStackId());
      row.status = FromAws(
          Aws::CloudFormation::Model::StackStatusMapper::GetNameForStackStatus(
              stack.GetStackStatus()));
      row.status_reason = FromAws(stack.GetStackStatusReason());
      row.creation_time = IsoTime(stack.GetCreationTime());
      if (stack.LastUpdatedTimeHasBeenSet()) {
        row.last_updated_time = IsoTime(stack.GetLastUpdatedTime());
      }
      row.description = FromAws(stack.GetDescription());
      row.tags = StackTags(stack);
      row.outputs = StackOutputs(stack);
      out.push_back(std::move(row));
    }
    next_token = res.GetNextToken();
  } while (!next_token.empty());
}

// One region's DescribeStacks as a parallel task. Catches its own AWS error
// (one region must not abort the whole sweep) and replaces its slot with a
// single 'error' sentinel row, so a dead region is surfaced-but-not-fatal
// instead of silently vanishing.
void DescribeRegionTask(
    const InstanceRef &instance,
    const std::shared_ptr<Aws::Auth::AWSCredentialsProvider> &provider,
    const string &region, vector<CloudFormationDescribeStacksRow> &slot) {
  auto emit_error = [&](const string &message) {
    slot.clear();
    CloudFormationDescribeStacksRow err;
    err.region = region;
    err.error = message;
    slot.push_back(std::move(err));
  };
  try {
    DescribeRegionStacks(instance, provider, region, slot);
  } catch (const std::exception &e) {
    emit_error(EngineErrorText(e));
  } catch (...) {
    emit_error("unknown error");
  }
}

struct CloudFormationDescribeStacksBindData {
  vector<string> regions;
  bool throw_on_region_error =
      false; // true only for the single-VARCHAR overload
};

struct CloudFormationDescribeStacksState {
  bool initialized = false;
  //! One slot per region, filled by the fan-out tasks
  vector<vector<CloudFormationDescribeStacksRow>> slots;
  vector<CloudFormationDescribeStacksRow> rows;
  idx_t cursor = 0;
};

void CloudFormationDescribeStacksInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<CloudFormationDescribeStacksState>();
}

void CloudFormationDescribeStacksBind(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  CloudFormationDescribeStacksBindData result;

  if (input.GetArgumentCounts().positional_fixed == 0) {
    // No argument: sweep all default regions in parallel.
    result.regions = GetDefaultAwsRegions();
  } else if (input.GetArgType(0).GetTypeId() == LogicalTypeId::LIST) {
    // Explicit region list: parallel, error rows for failed regions.
    auto list = input.GetConstantArgument(0);
    if (list.IsNull()) {
      throw InvalidInputException(
          "cloudformation_describe_stacks: region list must not be NULL");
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
          "cloudformation_describe_stacks: region list must not be empty");
    }
  } else {
    // Single explicit region: surface its error rather than silently skipping.
    auto region = input.GetConstantArgument(0);
    if (region.IsNull()) {
      throw InvalidInputException(
          "cloudformation_describe_stacks: region must not be NULL");
    }
    auto r = GetString(region);
    if (r.empty()) {
      throw InvalidInputException(
          "cloudformation_describe_stacks: region must not be empty");
    }
    result.regions.push_back(r);
    result.throw_on_region_error = true;
  }

  AddStackColumns(input);
  input.AddResultColumn("tags", VarcharMapType(factory));
  input.AddResultColumn("outputs", VarcharMapType(factory));
  input.AddResultColumn("error", VarcharType(factory));
  input.SetBindData<CloudFormationDescribeStacksBindData>(std::move(result));
}

void CloudFormationDescribeStacksFun(TableFunction::ExecInput &input) {
  auto &context = input.GetContext();
  auto instance = context.GetInstanceRef();
  AwsInstanceBinding aws_binding(instance);
  auto &data = input.GetBindData<CloudFormationDescribeStacksBindData>();
  auto &state = input.GetGlobalState<CloudFormationDescribeStacksState>();

  if (!state.initialized) {
    if (data.throw_on_region_error) {
      // Single explicit region: run inline and let its error propagate.
      auto provider = CloudFormationCredentialsProvider(context);
      DescribeRegionStacks(instance, provider, data.regions[0], state.rows);
    } else if (state.slots.empty()) {
      // Parallel fan-out on the engine's scheduler: one task per region into
      // its own slot; the scan is invoked again once they have all run.
      // `slots` is sized once, so the tasks' references into it stay valid.
      auto provider = CloudFormationCredentialsProvider(context);
      state.slots.resize(data.regions.size());
      for (idx_t i = 0; i < data.regions.size(); i++) {
        auto &slot = state.slots[i];
        auto region = data.regions[i];
        input.AddTask([instance, provider, region, &slot]() {
          DescribeRegionTask(instance, provider, region, slot);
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
    state.initialized = true;
  }

  auto &factory = context.GetFactory();
  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    auto &r = state.rows[state.cursor + i];
    // stack_name/stack_id/status are always set for a real stack and empty for
    // an 'error' sentinel, so empty -> NULL cleanly distinguishes the two
    // without special-casing.
    SetOutput(output, 0, i, VarcharValue(factory, r.region));
    SetOutput(output, 1, i, VarcharOrNull(factory, r.stack_name));
    SetOutput(output, 2, i, VarcharOrNull(factory, r.stack_id));
    SetOutput(output, 3, i, VarcharOrNull(factory, r.status));
    SetOutput(output, 4, i, VarcharOrNull(factory, r.status_reason));
    SetOutput(output, 5, i, VarcharOrNull(factory, r.creation_time));
    SetOutput(output, 6, i, VarcharOrNull(factory, r.last_updated_time));
    SetOutput(output, 7, i, VarcharOrNull(factory, r.description));
    if (r.tags) {
      SetOutput(output, 8, i, VarcharMap(factory, *r.tags));
    } else {
      SetOutputNull(output, 8, i);
    }
    if (r.outputs) {
      SetOutput(output, 9, i, VarcharMap(factory, *r.outputs));
    } else {
      SetOutputNull(output, 9, i);
    }
    SetOutput(output, 10, i, VarcharOrNull(factory, r.error));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

//===--------------------------------------------------------------------===//
// duckdb_aws_session_id() scalar function
//===--------------------------------------------------------------------===//

void DuckDBAwsSessionIdFunction(ScalarFunction::ExecInput &input) {
  auto result = input.GetResult();
  auto count = input.GetRowCount();
  for (idx_t i = 0; i < count; i++) {
    result.AssignString(i, SessionId());
  }
}

void RegisterTableFunction(
    Extension &extension, Factory &factory, const char *name,
    const vector<std::pair<const char *, const char *>> &parameters,
    FunctionParameterKind kind,
    const vector<std::pair<const char *, const char *>> &kwargs,
    TableFunction::BindCallback bind, TableFunction::InitGlobalCallback init,
    TableFunction::ExecCallback exec) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    for (auto &parameter : parameters) {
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
  extension.Register(function);
}

} // namespace

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

void CloudFormationFunctions::Register(Extension &extension, Factory &factory) {
  const char *map_vv = "MAP(VARCHAR, VARCHAR)";
  const auto standard = FunctionParameterKind::STANDARD;
  const auto positional_only = FunctionParameterKind::POSITIONAL_ONLY;

  // The template is the only positional argument: it is what the verb acts on.
  // Everything else modifies the call. dry_run is typed BOOLEAN rather than a
  // string key: a value that failed to parse would fall through to false and
  // create a real stack.
  RegisterTableFunction(extension, factory, "cloudformation_create_stack",
                        {{"template", "VARCHAR"}}, standard,
                        {{"name", "VARCHAR"},
                         {"region", "VARCHAR"},
                         {"template_parameters", map_vv},
                         {"tags", map_vv},
                         {"dry_run", "BOOLEAN"}},
                        CloudFormationCreateStackBind, FinishedInit,
                        CloudFormationCreateStackFun);

  RegisterTableFunction(extension, factory, "cloudformation_describe_stack",
                        {{"handle", map_vv}}, standard, {},
                        CloudFormationDescribeStackBind, FinishedInit,
                        CloudFormationDescribeStackFun);

  RegisterTableFunction(extension, factory, "cloudformation_delete_stack",
                        {{"handle", map_vv}}, standard,
                        {{"dry_run", "BOOLEAN"}}, CloudFormationDeleteStackBind,
                        FinishedInit, CloudFormationDeleteStackFun);

  RegisterTableFunction(
      extension, factory, "cloudformation_list_stacks", {{"region", "VARCHAR"}},
      standard, {{"status_filter", "VARCHAR[]"}}, CloudFormationListStacksBind,
      CloudFormationListStacksInit, CloudFormationListStacksFun);

  // Overloaded: no arg -> all default regions (parallel); VARCHAR -> one
  // region; LIST(VARCHAR) -> those regions (parallel). Bind dispatches on the
  // argument shape.
  RegisterTableFunction(
      extension, factory, "cloudformation_describe_stacks", {}, positional_only,
      {}, CloudFormationDescribeStacksBind, CloudFormationDescribeStacksInit,
      CloudFormationDescribeStacksFun);
  RegisterTableFunction(extension, factory, "cloudformation_describe_stacks",
                        {{"region", "VARCHAR"}}, positional_only, {},
                        CloudFormationDescribeStacksBind,
                        CloudFormationDescribeStacksInit,
                        CloudFormationDescribeStacksFun);
  RegisterTableFunction(extension, factory, "cloudformation_describe_stacks",
                        {{"regions", "VARCHAR[]"}}, positional_only, {},
                        CloudFormationDescribeStacksBind,
                        CloudFormationDescribeStacksInit,
                        CloudFormationDescribeStacksFun);

  auto session_id_fn = ScalarFunction::Create(factory);
  session_id_fn.SetName("duckdb_aws_session_id");
  session_id_fn.WithSignature([&](FunctionSignature &signature) {
    signature.SetReturnType(VarcharType(factory));
  });
  session_id_fn.SetExecCallback(DuckDBAwsSessionIdFunction);
  extension.Register(session_id_fn);
}

} // namespace duckdb_aws
