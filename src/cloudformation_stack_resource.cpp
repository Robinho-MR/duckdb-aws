#include "cloudformation_stack_resource.hpp"

#include <chrono>

namespace duckdb_aws {

// aws.cloudformation.stack: any CloudFormation stack as an external resource.
// There is no built-in template: the 'template' create param is required and is
// passed through to cloudformation_create_stack (a URL or an inline template
// body), 'region' names the region, and every other create param is a parameter
// of the template.
//
// A stack is attachable when its template exposes the connection in Outputs
// named with a DuckDB prefix: DuckDBUri (the ATTACH path), DuckDBAttachedDbType
// (the TYPE) and any further DuckDB<Option> (an ATTACH option, snake-cased:
// DuckDBToken is 'token'). The status callback reports those and nothing else,
// since DuckDB hands every key of the status result but uri and
// attached_db_type to ATTACH as an option. A stack whose template exposes no
// such output is created, listed, resolved and destroyed like any other, but
// cannot be attached.

// The external-resource type name, also stamped as a stack tag at create time
// so the list callback can discover this type's stacks by filtering
// DescribeStacks output on it.
static constexpr const char *STACK_TYPE = "aws.cloudformation.stack";
static constexpr const char *RESOURCE_TYPE_TAG =
    "duckdb-external-resource-type";
//! Outputs with this prefix are the connection: see above
static constexpr const char *CONNECTION_OUTPUT_PREFIX = "DuckDB";

// Lifetime, for a template that declares a MaxDurationHours parameter (whole
// hours, 0 = unbounded) and arms a self-shutdown with it, as the quack template
// does. The optional 'max_duration' create param sets it. Its effective value
// is stamped on the stack as an absolute UTC deadline; when left to the
// template, the default is read through a dry run of
// cloudformation_create_stack. The resource terminates itself at that point but
// its stack lingers, so listing reaps stacks past the deadline (see
// StackListFun). Start is not tagged: CloudFormation records it as the stack's
// CreationTime. A template without the parameter is unbounded.
static constexpr const char *EXPIRES_AT_TAG = "duckdb-expires-at";
static constexpr const char *MAX_DURATION_TEMPLATE_PARAM = "MaxDurationHours";
// Covers the gap between stack creation and the boot that arms the shutdown
// timer, so a stack is only reaped once its resource has certainly gone.
static constexpr int64_t EXPIRY_MARGIN_SECONDS = 600;

static constexpr int64_t MICROS_PER_SEC = 1000000;
static constexpr int64_t MICROS_PER_HOUR = 3600 * MICROS_PER_SEC;

namespace {

// The recipe callbacks are thin native table functions that adapt the generic
// cloudformation_* shapes to the external-resource contract:
// create(params)->handle, status(handle)->(state,result), destroy(handle). The
// adaptation itself lives in the SQL each callback runs against the
// cloudformation_* functions on an internal connection (same pattern as
// create_external_resource) — so no user-authored SQL macros.

struct StackAdapterBindData {
  explicit StackAdapterBindData(Value input_p) : input(std::move(input_p)) {}
  Value input; // params (create) or handle (status/destroy)
};

struct StackAdapterState {
  bool done = false;
};

void StackAdapterInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<StackAdapterState>();
}

void BindAdapterInput(TableFunction::BindInput &input) {
  input.SetBindData<StackAdapterBindData>(input.GetConstantArgument(0));
}

//! The current time as microseconds since the epoch, UTC.
int64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

//! `text` as a BIGINT through the engine's VARCHAR -> BIGINT cast; nothing when
//! it does not convert.
std::optional<int64_t> TryCastBigInt(Factory &factory, const string &text) {
  try {
    auto value =
        VarcharValue(factory, text).Cast(factory, factory.ParseType("BIGINT"));
    if (value.IsNull()) {
      return std::nullopt;
    }
    return value.Get<int64_t>();
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

// create(params MAP) -> TABLE(handle MAP). cloudformation_create_stack takes
// only the template positionally; the recipe params supply the (required)
// template and region and the template_parameters. `template`, `region` and
// `max_duration` are pulled out here in C++ and everything else becomes
// template_parameters — built as a literal MAP so it is NOT assembled inline in
// the table-function argument (where `e.key`-style identifiers get silently
// coerced to strings by the identifier-conversion rule, which would defeat the
// filter and leak `region`).
void StackCreateBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  input.AddResultColumn("handle",
                        VarcharMapType(input.GetContext().GetFactory()));
}

void StackCreateFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<StackAdapterState>();
  if (state.done) {
    return;
  }
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  auto &bind = input.GetBindData<StackAdapterBindData>();

  // Split the params MAP in C++: required `template` and `region`, optional
  // `max_duration`, rest -> template_parameters.
  string template_url;
  string region;
  string max_duration;
  vector<std::pair<string, std::optional<string>>> template_parameters;
  for (auto &entry : MapEntries(bind.input)) {
    auto key = entry.first.IsNull() ? string() : GetString(entry.first);
    std::optional<string> value;
    if (!entry.second.IsNull()) {
      value = GetString(entry.second);
    }
    if (key == "template") {
      if (value) {
        template_url = *value;
      }
    } else if (key == "region") {
      if (value) {
        region = *value;
      }
    } else if (key == "max_duration") {
      if (value) {
        max_duration = *value;
      }
    } else {
      template_parameters.emplace_back(key, value);
    }
  }
  if (template_url.empty()) {
    throw InvalidInputException(
        "aws.cloudformation.stack create: the 'template' param is required "
        "(URL or body of a "
        "CloudFormation template)");
  }
  if (region.empty()) {
    throw InvalidInputException(
        "aws.cloudformation.stack create: the 'region' param is required");
  }
  // Whole hours, as the template parameter takes them. -1 = not given, left to
  // the template's default.
  int64_t hours = -1;
  if (!max_duration.empty()) {
    auto parsed = TryCastBigInt(factory, max_duration);
    if (!parsed || *parsed < 0) {
      throw InvalidInputException(
          Format("aws.cloudformation.stack create: 'max_duration' must be a "
                 "whole, non-negative number of "
                 "hours (0 = unbounded), got '%s'",
                 max_duration));
    }
    hours = *parsed;
    template_parameters.emplace_back(MAX_DURATION_TEMPLATE_PARAM, max_duration);
  }

  // Pass literals only — no inline map-building in the table-function argument
  // (see comment above).
  string args = SqlLiteral(factory, template_url) +
                ", region := " + SqlLiteral(factory, region);
  if (!template_parameters.empty()) {
    args += ", template_parameters := " +
            VarcharMap(factory, template_parameters).ToSQLString();
  }

  // Left to the template: a dry run reports the effective parameters, defaults
  // included, at the cost of one read-only GetTemplateSummary call. It has to
  // be known before create, as tags are set then. Skipped when the caller gave
  // the duration, since nothing is left to find out.
  if (hours < 0) {
    auto dry = RunSQL(context,
                      "SELECT parameters[" +
                          SqlLiteral(factory, MAX_DURATION_TEMPLATE_PARAM) +
                          "] FROM cloudformation_create_stack(" + args +
                          ", dry_run := true)",
                      "aws.cloudformation.stack create");
    auto &effective = ResultCell(dry, 0, 0);
    std::optional<int64_t> parsed;
    if (!effective.IsNull()) {
      parsed = TryCastBigInt(factory, GetString(effective));
    }
    // the template declares no (usable) max duration: unbounded
    hours = parsed ? *parsed : 0;
  }
  string expires_at;
  if (hours > 0) {
    timestamp_t deadline{NowMicros() + hours * MICROS_PER_HOUR};
    auto text =
        Value::Create(factory, deadline).Cast(factory, VarcharType(factory));
    expires_at = GetString(text) + "+00";
  }

  // Provenance tag so the list callback can discover these stacks by filtering
  // on it (added to, not replacing, cloudformation_create_stack's own auto-tags
  // like created-by), plus the deadline when bounded.
  vector<std::pair<string, std::optional<string>>> tags{
      {RESOURCE_TYPE_TAG, string(STACK_TYPE)}};
  if (!expires_at.empty()) {
    tags.emplace_back(EXPIRES_AT_TAG, expires_at);
  }
  auto sql = "SELECT handle FROM cloudformation_create_stack(" + args +
             ", tags := " + VarcharMap(factory, tags).ToSQLString() + ")";

  auto rows = RunSQL(context, sql, "aws.cloudformation.stack create");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutputSize(output, 1);
  state.done = true;
}

// DuckDBAttachedDbType -> attached_db_type, DuckDBToken -> token, DuckDBURI ->
// uri: the key after the prefix, with an underscore before each upper-case
// letter that follows a lower-case letter or a digit, lower-cased.
string ConnectionKey(const string &output_key) {
  string key;
  auto rest = output_key.substr(strlen(CONNECTION_OUTPUT_PREFIX));
  for (idx_t i = 0; i < rest.size(); i++) {
    auto c = rest[i];
    auto is_upper = c >= 'A' && c <= 'Z';
    if (i > 0 && is_upper) {
      auto previous = rest[i - 1];
      if ((previous >= 'a' && previous <= 'z') || CharacterIsDigit(previous)) {
        key += '_';
      }
    }
    key += CharacterToLower(c);
  }
  return key;
}

// status(handle MAP) -> TABLE(state VARCHAR, result MAP). Maps the
// CloudFormation stack status onto the terminal 'ready'/'failed' states the
// poll loop expects, and projects the DuckDB-prefixed stack Outputs into the
// connection (uri, attached_db_type and the ATTACH options; see the top of this
// file). Other outputs are not reported: DuckDB would hand them to ATTACH as
// options.
void StackStatusBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("state", VarcharType(factory));
  input.AddResultColumn("result", VarcharMapType(factory));
}

void StackStatusFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<StackAdapterState>();
  if (state.done) {
    return;
  }
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();
  auto &bind = input.GetBindData<StackAdapterBindData>();
  auto sql = "SELECT CASE WHEN status IN ('CREATE_COMPLETE', "
             "'UPDATE_COMPLETE') THEN 'ready' "
             "            WHEN status LIKE '%ROLLBACK%' OR status LIKE "
             "'%FAILED%' OR status LIKE 'DELETE_%' "
             "                 THEN 'failed' "
             "            ELSE 'pending' END AS state, "
             "       outputs "
             "FROM cloudformation_describe_stack(" +
             bind.input.ToSQLString() + ")";
  auto rows = RunSQL(context, sql, "aws.cloudformation.stack status");
  auto &outputs = ResultCell(rows, 0, 1);
  vector<std::pair<string, std::optional<string>>> connection;
  for (auto &entry : MapEntries(outputs)) {
    if (entry.first.IsNull() || entry.second.IsNull()) {
      continue;
    }
    auto output_key = GetString(entry.first);
    if (!StartsWith(output_key, CONNECTION_OUTPUT_PREFIX) ||
        output_key.size() == strlen(CONNECTION_OUTPUT_PREFIX)) {
      continue;
    }
    connection.emplace_back(ConnectionKey(output_key), GetString(entry.second));
  }
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, ResultCell(rows, 0, 0));
  SetOutput(output, 1, 0, VarcharMap(factory, connection));
  SetOutputSize(output, 1);
  state.done = true;
}

// destroy(handle MAP) -> TABLE(status VARCHAR)
void StackDestroyBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  input.AddResultColumn("status", VarcharType(input.GetContext().GetFactory()));
}

void StackDestroyFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<StackAdapterState>();
  if (state.done) {
    return;
  }
  auto &context = input.GetContext();
  auto &bind = input.GetBindData<StackAdapterBindData>();
  auto sql = "SELECT 'deleting' AS status FROM cloudformation_delete_stack(" +
             bind.input.ToSQLString() + ")";
  RunSQL(context, sql, "aws.cloudformation.stack destroy");
  auto output = input.GetOutputChunk();
  SetOutput(output, 0, 0, VarcharValue(context.GetFactory(), "deleting"));
  SetOutputSize(output, 1);
  state.done = true;
}

// The columns list and resolve share: the handle create returns, byte-identical
// so it round-trips through status/destroy verbatim, the stack name as the
// provider's name for the resource, the stack id (ARN) as its reference, and
// the CloudFormation status folded onto the external-resource states.
string StackRowSQL() {
  return "MAP {'stack_name': stack_name, 'stack_id': stack_id, 'region': "
         "region} AS handle, "
         "stack_name AS name, "
         "stack_id AS reference, "
         "CASE WHEN status IN ('CREATE_COMPLETE', 'UPDATE_COMPLETE') THEN "
         "'ready' "
         "     WHEN status LIKE 'DELETE_%' THEN 'deleting' "
         "     WHEN status LIKE '%ROLLBACK%' OR status LIKE '%FAILED%' THEN "
         "'failed' "
         "     ELSE 'pending' END AS state";
}

// Only stacks carrying the provenance tag stamped at create are this type's.
string IsStackTypeSQL(Factory &factory) {
  return "tags[" + SqlLiteral(factory, RESOURCE_TYPE_TAG) +
         "] = " + SqlLiteral(factory, STACK_TYPE);
}

// __aws__expired(deadline VARCHAR) -> BOOLEAN: whether the duckdb-expires-at
// deadline create wrote (UTC, with its +00 offset) is EXPIRY_MARGIN_SECONDS
// behind now. A deadline that does not parse is never expired. Provided as a
// function of this extension rather than spelled with TIMESTAMPTZ in the
// listing SQL: that arithmetic comes from icu, and where icu is loadable rather
// than built in, autoloading it while an expression is being bound is not safe.
bool IsExpired(Factory &factory, const Value &deadline_str) {
  try {
    auto deadline = deadline_str.Cast(
        factory, factory.ParseType("TIMESTAMP WITH TIME ZONE"));
    if (deadline.IsNull()) {
      return false;
    }
    return NowMicros() - deadline.Get<timestamp_tz_t>().micros >
           EXPIRY_MARGIN_SECONDS * MICROS_PER_SEC;
  } catch (const std::exception &) {
    return false;
  }
}

void ExpiredFun(ScalarFunction::ExecInput &input) {
  auto count = input.GetRowCount();
  auto args = input.GetArg(0);
  auto result = input.GetResult();
  result.SetSize(count);
  auto data = result.GetDataMutable<bool>();
  // The cast that parses a deadline needs a context; without one, no deadline
  // parses.
  auto factory =
      input.HasContext() ? &input.GetContext().GetFactory() : nullptr;
  for (idx_t i = 0; i < count; i++) {
    auto deadline = args.GetValue(i);
    if (deadline.IsNull()) {
      result.SetNull(i);
      continue;
    }
    data[i] = factory && IsExpired(*factory, deadline);
  }
}

// list(params MAP) -> TABLE(handle MAP, name VARCHAR, reference VARCHAR, state
// VARCHAR, metadata MAP). Discovers existing stacks of this type (identified by
// the provenance tag stamped at create). The connection (uri/token) is
// deliberately NOT surfaced here — list is discovery; status produces that.
// Listing also reaps stacks past their duckdb-expires-at tag (plus
// EXPIRY_MARGIN_SECONDS) and reports them as 'deleting'.
struct StackListState {
  QueryRows rows;
  vector<std::optional<string>> states; // per-row state, overriding the query's
                                        // for stacks reaped during this listing
  idx_t cursor = 0;
  bool ran = false;
};

void StackListInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<StackListState>();
}

void AddStackRowColumns(TableFunction::BindInput &input) {
  auto &factory = input.GetContext().GetFactory();
  input.AddResultColumn("handle", VarcharMapType(factory));
  input.AddResultColumn("name", VarcharType(factory));
  input.AddResultColumn("reference", VarcharType(factory));
  input.AddResultColumn("state", VarcharType(factory));
}

void StackListBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  AddStackRowColumns(input);
  input.AddResultColumn("metadata",
                        VarcharMapType(input.GetContext().GetFactory()));
}

void StackListFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<StackListState>();
  auto &bind = input.GetBindData<StackAdapterBindData>();
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();

  if (!state.ran) {
    // Optional 'region' param: if given, list just that region; otherwise sweep
    // all regions — the parallel fan-out lives inside
    // cloudformation_describe_stacks, so this stays a single-call SQL adapter.
    string one_region;
    for (auto &entry : MapEntries(bind.input)) {
      auto key = entry.first.IsNull() ? string() : GetString(entry.first);
      if (key == "region" && !entry.second.IsNull()) {
        one_region = GetString(entry.second);
      }
    }
    string source = one_region.empty()
                        ? "cloudformation_describe_stacks()"
                        : "cloudformation_describe_stacks(" +
                              SqlLiteral(factory, one_region) + ")";

    auto sql =
        "SELECT " + StackRowSQL() +
        ",     MAP {'stack_status': status, 'creation_time': creation_time, "
        "            'last_updated_time': last_updated_time, 'description': "
        "description, "
        "            'expires_at': tags[" +
        SqlLiteral(factory, EXPIRES_AT_TAG) +
        "]} AS metadata, "
        // Only a stack that finished creating can have a box that armed its own
        // shutdown; anything else is still in flight, failed, or already going
        // away.
        "       status = 'CREATE_COMPLETE' AND __aws__expired(tags[" +
        SqlLiteral(factory, EXPIRES_AT_TAG) +
        "]) AS expired "
        "FROM " +
        source + " WHERE error IS NULL AND " + IsStackTypeSQL(factory);

    state.rows = RunSQL(context, sql, "aws.cloudformation.stack list");
    for (auto &row : state.rows) {
      auto &row_state = row[3];
      std::optional<string> effective_state;
      if (!row_state.IsNull()) {
        effective_state = GetString(row_state);
      }
      auto &expired = row[5];
      if (!expired.IsNull() && expired.Get<bool>()) {
        // Best effort: a failed delete keeps the stack listed as-is, and the
        // next listing retries.
        try {
          RunSQL(context,
                 "SELECT * FROM cloudformation_delete_stack(" +
                     row[0].ToSQLString() + ")",
                 "aws.cloudformation.stack list");
          effective_state = "deleting";
        } catch (const std::exception &) {
        }
      }
      state.states.push_back(effective_state);
    }
    state.ran = true;
  }

  auto output = input.GetOutputChunk();
  idx_t remaining = state.rows.size() - state.cursor;
  idx_t to_emit = std::min<idx_t>(remaining, output.GetCapacity());
  for (idx_t i = 0; i < to_emit; i++) {
    idx_t row = state.cursor + i;
    SetOutput(output, 0, i, ResultCell(state.rows, row, 0));
    SetOutput(output, 1, i, ResultCell(state.rows, row, 1));
    SetOutput(output, 2, i, ResultCell(state.rows, row, 2));
    SetOutput(output, 3, i, OptionalVarchar(factory, state.states[row]));
    SetOutput(output, 4, i, ResultCell(state.rows, row, 4));
  }
  SetOutputSize(output, to_emit);
  state.cursor += to_emit;
}

// resolve(name VARCHAR) -> TABLE(handle MAP, name VARCHAR, reference VARCHAR,
// state VARCHAR). This type's stacks called `name`, so a resource seen in SHOW
// ALL EXTERNAL RESOURCES can be registered by name. A stack name is only unique
// within a region, so a bare name sweeps the regions and can match several; a
// stack id (ARN) names its region and is described directly. Stacks without the
// provenance tag are not this type's.
struct StackResolveState {
  QueryRows rows;
  idx_t cursor = 0;
  bool ran = false;
};

void StackResolveInit(TableFunction::InitGlobalInput &input) {
  input.SetGlobalState<StackResolveState>();
}

void StackResolveBind(TableFunction::BindInput &input) {
  BindAdapterInput(input);
  AddStackRowColumns(input);
}

void StackResolveFun(TableFunction::ExecInput &input) {
  auto &state = input.GetGlobalState<StackResolveState>();
  auto &bind = input.GetBindData<StackAdapterBindData>();
  auto &context = input.GetContext();
  auto &factory = context.GetFactory();

  if (!state.ran) {
    if (bind.input.IsNull()) {
      throw InvalidInputException(
          "aws.cloudformation.stack resolve: the name must not be NULL");
    }
    auto name = GetString(bind.input);
    auto name_sql = SqlLiteral(factory, name);
    // arn:<partition>:cloudformation:<region>:<account>:stack/<name>/<id>
    auto arn_parts = Split(name, ':');
    string source;
    if (arn_parts.size() > 5 && arn_parts[0] == "arn" &&
        arn_parts[2] == "cloudformation") {
      source = "cloudformation_describe_stack(MAP {'stack_id': " + name_sql +
               ", 'region': " + SqlLiteral(factory, arn_parts[3]) +
               "}) WHERE " + IsStackTypeSQL(factory);
    } else {
      source = "cloudformation_describe_stacks() WHERE error IS NULL AND "
               "stack_name = " +
               name_sql + " AND " + IsStackTypeSQL(factory);
    }
    state.rows = RunSQL(context, "SELECT " + StackRowSQL() + " FROM " + source,
                        "aws.cloudformation.stack resolve");
    state.ran = true;
  }

  auto output = input.GetOutputChunk();
  EmitRows(state.rows, state.cursor, output);
}

void RegisterAdapter(Extension &extension, Factory &factory, const char *name,
                     const char *parameter_name,
                     const LogicalType &parameter_type,
                     TableFunction::BindCallback bind,
                     TableFunction::InitGlobalCallback init,
                     TableFunction::ExecCallback exec) {
  auto function = TableFunction::Create(factory);
  function.SetName(name);
  function.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter(parameter_name, parameter_type,
                           FunctionParameterKind::POSITIONAL_ONLY);
  });
  function.SetBindCallback(bind).SetInitGlobalCallback(init).SetExecCallback(
      exec);
  extension.Register(function);
}

} // namespace

void CloudFormationStackResource::Register(Extension &extension,
                                           Factory &factory) {
  auto map_vv = VarcharMapType(factory);

  auto expired_fn = ScalarFunction::Create(factory);
  expired_fn.SetName("__aws__expired");
  expired_fn.WithSignature([&](FunctionSignature &signature) {
    signature.AddParameter(VarcharType(factory))
        .SetReturnType(factory.ParseType("BOOLEAN"));
  });
  expired_fn.SetExecCallback(ExpiredFun);
  extension.Register(expired_fn);

  // Native callbacks (no SQL macros): thin adapters over cloudformation_*.
  RegisterAdapter(extension, factory, "__aws__cloudformation__stack__create",
                  "input", map_vv, StackCreateBind, StackAdapterInit,
                  StackCreateFun);
  RegisterAdapter(extension, factory, "__aws__cloudformation__stack__status",
                  "input", map_vv, StackStatusBind, StackAdapterInit,
                  StackStatusFun);
  RegisterAdapter(extension, factory, "__aws__cloudformation__stack__destroy",
                  "input", map_vv, StackDestroyBind, StackAdapterInit,
                  StackDestroyFun);
  // Also wired into the resource type below (as its `list_function`), so `SHOW
  // ALL EXTERNAL RESOURCES` can discover existing stacks that are not locally
  // managed.
  RegisterAdapter(extension, factory, "__aws__cloudformation__stack__list",
                  "input", map_vv, StackListBind, StackListInit, StackListFun);
  // The type's `resolve_function`: a discovered stack's name (or stack id) back
  // to its handle.
  RegisterAdapter(extension, factory, "__aws__cloudformation__stack__resolve",
                  "name", VarcharType(factory), StackResolveBind,
                  StackResolveInit, StackResolveFun);

  // Register the resource type from C++ (origin = "extension"), so `LOAD aws;`
  // is all a user needs. Kind 'storage': a stack need not be attachable, so
  // DuckDB must not require uri and attached_db_type of its status.
  auto type = ExternalResourceType::Create(factory);
  type.SetName(STACK_TYPE)
      .SetKind("storage")
      .SetCreateFunction("__aws__cloudformation__stack__create")
      .SetStatusFunction("__aws__cloudformation__stack__status")
      .SetDestroyFunction("__aws__cloudformation__stack__destroy")
      .SetResolveFunction("__aws__cloudformation__stack__resolve")
      .SetListFunction("__aws__cloudformation__stack__list");
  extension.Register(type);
}

} // namespace duckdb_aws
