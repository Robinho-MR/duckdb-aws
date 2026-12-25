//! The aws_sdk_models library on the stable C++ API: the seams the library calls (region and
//! credentials resolution, documentation, HTTP) and the registration of its SQL functions,
//! whose callbacks bind the calling thread to the connection (ShimCallScope) and move values
//! between the stable API's chunks and the library's row buffers.
//!
//! This is an edge translation unit: it sees the library's vocabulary (aws_duckdb_shim.hpp) and
//! the stable API (duckdb_cpp.hpp), never an engine header.

#include "aws_sdk_bridge.hpp"

#include "aws_duckdb_bridge.hpp"
#include "aws_body_stats.hpp"
#include "aws_sdk_call_functions.hpp"
#include "aws_sdk_http.hpp"
#include "aws_sdk_models.hpp"
#include "aws_sdk_models_seams.hpp"

#include "aws_http_client.hpp"
#include "utils/utils.hpp"

#include <optional>

namespace cx = duckdb::cxx;
using duckdb_aws_shim::FromCxx;
using duckdb_aws_shim::FromCxxType;
using duckdb_aws_shim::RethrowAsCxx;
using duckdb_aws_shim::RethrowAsShim;
using duckdb_aws_shim::ShimCallScope;
using duckdb_aws_shim::ToCxx;
using duckdb_aws_shim::ToCxxType;

namespace {

//! Runs a stable-API call from library code: its exceptions come out as the library's.
template <class F>
auto FromLibrary(F &&call) -> decltype(call()) {
	try {
		return call();
	} catch (const cx::Exception &) {
		RethrowAsShim();
	}
}

} // namespace

//===--------------------------------------------------------------------===//
// The seams (aws_sdk_models_seams.hpp)
//===--------------------------------------------------------------------===//
namespace duckdb {

string ResolveAwsRegion(ClientContext &context, const string &explicit_region, const string &profile_name) {
	auto &cx_context = duckdb_aws_shim::BoundContext(context);
	return FromLibrary([&]() { return duckdb_aws::ResolveAwsRegion(cx_context, explicit_region, profile_name); });
}

AwsCredentialsSource ResolveAwsCredentialsSource(ClientContext &context, const string &secret_name, const char *who,
                                                 string &secret_region, const string &target_path) {
	auto &cx_context = duckdb_aws_shim::BoundContext(context);
	auto provider = FromLibrary([&]() {
		auto secret = duckdb_aws::FindAwsSecret(cx_context, secret_name, target_path);
		secret_region = duckdb_aws::GetSecretString(secret, "region");
		return duckdb_aws::CredentialsProviderFromSecret(secret, who);
	});
	if (!provider) {
		return AwsCredentialsSource();
	}
	return [provider]() {
		auto resolved = provider->GetAWSCredentials();
		aws_sigv4::Credentials out;
		out.access_key_id = std::string(resolved.GetAWSAccessKeyId().c_str());
		out.secret_access_key = std::string(resolved.GetAWSSecretKey().c_str());
		out.session_token = std::string(resolved.GetSessionToken().c_str());
		return out;
	};
}

CreateTableFunctionInfo Documented(TableFunctionSet set, const string &description, const string &example,
                                   const string &category) {
	return CreateTableFunctionInfo {std::move(set), duckdb_aws_shim::ShimFunctionDocs {description, example, category}};
}

CreateTableFunctionInfo Documented(TableFunction function, const string &description, const string &example,
                                   const string &category) {
	TableFunctionSet set(function.name);
	set.AddFunction(std::move(function));
	return Documented(std::move(set), description, example, category);
}

CreateScalarFunctionInfo Documented(ScalarFunctionSet set, const string &description, const string &example,
                                    const string &category) {
	return CreateScalarFunctionInfo {std::move(set),
	                                 duckdb_aws_shim::ShimFunctionDocs {description, example, category}};
}

CreateScalarFunctionInfo Documented(ScalarFunction function, const string &description, const string &example,
                                    const string &category) {
	ScalarFunctionSet set(function.name);
	set.AddFunction(std::move(function));
	return Documented(std::move(set), description, example, category);
}

//===--------------------------------------------------------------------===//
// HTTP (aws_sdk_http.hpp)
//===--------------------------------------------------------------------===//
AwsInstanceBinding::AwsInstanceBinding(DatabaseInstance &db)
    : binding(std::make_shared<duckdb_aws::AwsInstanceBinding>(db.Instance().instance)) {
}

AwsInstanceBinding::~AwsInstanceBinding() = default;

namespace {

//! A parseable Content-Length value (digits only, within int64).
bool TryParseContentLength(const string &text, idx_t &length) {
	if (text.empty() || text.size() > 19 || text.find_first_not_of("0123456789") != string::npos) {
		return false;
	}
	length = static_cast<idx_t>(std::stoull(text));
	return true;
}

//! A body SHORTER than the Content-Length the server promised is a connection that died
//! mid-body, not a success. HEAD and the bodyless statuses carry a Content-Length they never
//! send, and a decoded Content-Encoding changes the byte count legitimately.
bool AwsResponseBodyTruncated(const string &method, int32_t status, const string &content_length,
                              bool has_content_encoding, idx_t body_size, idx_t &expected) {
	expected = 0;
	if (method == "HEAD" || status == 204 || status == 304 || status < 200 || has_content_encoding) {
		return false;
	}
	return TryParseContentLength(content_length, expected) && body_size < expected;
}

//! A repeated response header is one ", "-joined value - the view urllib3 gives botocore,
//! which the error-code parity relies on.
case_insensitive_map_t<string> JoinHeaders(const std::vector<std::pair<std::string, std::string>> &headers) {
	case_insensitive_map_t<string> result;
	for (auto &header : headers) {
		auto entry = result.find(header.first);
		if (entry == result.end()) {
			result.emplace(header.first, header.second);
		} else {
			entry->second += ", " + header.second;
		}
	}
	return result;
}

} // namespace

AwsRawHttpResponse PerformAwsHttpRequest(DatabaseInstance &db, const string &method, const string &url,
                                         const vector<pair<string, string>> &request_headers, const string &body,
                                         idx_t timeout_seconds, idx_t max_response_bytes) {
	// Transport failures come back as a response without a status: that is what request_made =
	// false (and the caller's retry loop) is for. An exception that still escapes is a local,
	// permanent condition and propagates.
	AwsRawHttpResponse result;
	auto &instance = db.Instance().instance;
	cx::HttpRequest request;
	if (method == "GET") {
		request.method = cx::HttpMethod::HTTP_GET;
	} else if (method == "POST") {
		request.method = cx::HttpMethod::HTTP_POST;
	} else if (method == "PUT") {
		request.method = cx::HttpMethod::HTTP_PUT;
	} else if (method == "DELETE") {
		request.method = cx::HttpMethod::HTTP_DELETE;
	} else if (method == "HEAD") {
		request.method = cx::HttpMethod::HTTP_HEAD;
	} else {
		throw NotImplementedException("HTTP method %s is not supported for aws_sdk_call", method);
	}
	// autoload httpfs (or fail with the actionable error)
	FromLibrary([&]() { duckdb_aws::RequireTransport(instance, /*suggest_sdk_fallback=*/false); });
	request.url = duckdb_aws::EnsureUrlHasPath(url);
	if (timeout_seconds > 0) {
		request.timeout_ms = timeout_seconds * 1000;
	}
	// aws_sdk_call re-signs and retries itself, so the transport must not add retry rounds
	request.retries = 0;
	// Never follow Location: a signed request must not be replayed against another host
	request.follow_redirects = false;

	bool has_expect = false;
	for (const auto &header : request_headers) {
		// the transport (and under wasm the browser) derives these itself
		auto lower = StringUtil::Lower(header.first);
		if (lower == "host" || lower == "content-length") {
			continue;
		}
		if (lower == "content-type") {
			request.content_type = header.second;
		}
		if (lower == "expect") {
			has_expect = true;
		}
		request.headers.emplace_back(header.first, header.second);
	}
	// libcurl adds Expect: 100-continue to a POST/PUT at or above 1 MiB and then waits for a 100
	// a server may never send; botocore never sends it for an in-memory body. An empty value
	// keeps curl from adding its own while a modelled or caller-set Expect header still wins.
	static constexpr idx_t CURL_EXPECT_100_THRESHOLD = 1024 * 1024;
	if (!has_expect && body.size() >= CURL_EXPECT_100_THRESHOLD && (method == "POST" || method == "PUT")) {
		request.headers.emplace_back("expect", "");
	}
	if (method == "POST" || method == "PUT") {
		request.body = body;
	}
	if (method == "GET" && max_response_bytes > 0) {
		// over the bound the transfer stops instead of buffering an arbitrarily large body
		request.max_response_size = max_response_bytes;
	}

	cx::HttpResponse response;
	{
		AwsBodyPhase transport_phase("transport");
		response = FromLibrary([&]() { return instance.SendHttpRequest(request); });
	}
	if (method == "GET" && response.body_truncated) {
		result.request_made = true;
		result.body_overflow = true;
		result.status = response.status;
		result.headers = JoinHeaders(response.headers);
		result.body = std::move(response.body);
		return result;
	}
	if (response.status == 0 || !response.error.empty()) {
		// a transfer error with a status already received is still a transport failure
		result.error = response.error.empty() ? string("No response received") : response.error;
		return result;
	}
	auto headers = JoinHeaders(response.headers);
	idx_t expected = 0;
	auto content_length = headers.find("content-length");
	bool has_content_encoding = headers.find("content-encoding") != headers.end();
	auto received = response.body.size();
	if (AwsResponseBodyTruncated(method, response.status,
	                             content_length == headers.end() ? string() : content_length->second,
	                             has_content_encoding, received, expected)) {
		// request_made stays false: the retry loop re-signs a fresh attempt
		result.error = StringUtil::Format("the connection died mid-body: received %llu of the %llu bytes the "
		                                  "response's Content-Length promised",
		                                  received, expected);
		return result;
	}
	result.request_made = true;
	result.status = response.status;
	result.headers = std::move(headers);
	AwsBodyStats::Copy("response.receive", response.body.size());
	result.body = std::move(response.body);
	return result;
}

} // namespace duckdb

//===--------------------------------------------------------------------===//
// Function registration
//===--------------------------------------------------------------------===//
namespace duckdb_aws {

namespace {

using duckdb_aws_shim::ClientContext;
using duckdb_aws_shim::DataChunk;
using duckdb_aws_shim::ExpressionState;
using duckdb_aws_shim::FunctionData;
using duckdb_aws_shim::FunctionSignature;
using duckdb_aws_shim::GlobalTableFunctionState;
using duckdb_aws_shim::Identifier;
using duckdb_aws_shim::LogicalType;
using duckdb_aws_shim::LogicalTypeId;
using duckdb_aws_shim::ShimFunctionDocs;
using ShimValue = duckdb_aws_shim::Value;
using ShimVector = duckdb_aws_shim::Vector;
using ShimTableFunction = duckdb_aws_shim::TableFunction;
using ShimScalarFunction = duckdb_aws_shim::ScalarFunction;

struct ShimTableEntry {
	explicit ShimTableEntry(ShimTableFunction function_p) : function(std::move(function_p)) {
	}
	ShimTableFunction function;
};

struct ShimScalarEntry {
	explicit ShimScalarEntry(ShimScalarFunction function_p) : function(std::move(function_p)) {
	}
	ShimScalarFunction function;
};

struct ShimBindData {
	ShimBindData(std::unique_ptr<FunctionData> data_p, std::vector<LogicalType> types_p)
	    : data(std::move(data_p)), types(std::move(types_p)) {
	}
	std::unique_ptr<FunctionData> data;
	std::vector<LogicalType> types;
};

struct ShimGlobalState {
	explicit ShimGlobalState(std::unique_ptr<GlobalTableFunctionState> state_p) : state(std::move(state_p)) {
	}
	std::unique_ptr<GlobalTableFunctionState> state;
};

//! A NULL default of a parameter: typed as the parameter, VARCHAR for ANY.
cx::Value DefaultValue(const ShimValue &value, const LogicalType &type, cx::Factory &factory) {
	if (!value.IsNull()) {
		return ToCxx(value, factory);
	}
	auto null_type = type.id() == LogicalTypeId::ANY ? LogicalType(LogicalTypeId::VARCHAR) : type;
	return cx::Value::CreateNull(factory, ToCxxType(null_type, factory));
}

void AddSignature(cx::FunctionSignature &target, const FunctionSignature &source, cx::Factory &factory,
                  bool with_return_type) {
	for (auto &parameter : source.parameters) {
		auto type = ToCxxType(parameter.type, factory);
		if (parameter.positional) {
			target.AddParameter(parameter.name, type, cx::FunctionParameterKind::POSITIONAL_ONLY);
		} else if (parameter.has_default) {
			target.AddParameter(parameter.name, type, DefaultValue(parameter.default_value, parameter.type, factory),
			                    cx::FunctionParameterKind::NAMED_ONLY);
		} else {
			target.AddParameter(parameter.name, type, cx::FunctionParameterKind::NAMED_ONLY);
		}
	}
	for (auto &group : source.kwargs) {
		for (auto &entry : group.entries) {
			target.AddTypedKwarg(group.name, entry.first, ToCxxType(entry.second, factory));
		}
	}
	if (with_return_type) {
		target.SetReturnType(ToCxxType(source.return_type, factory));
	}
}

void ApplyDocs(cx::FunctionDocs &docs, const ShimFunctionDocs &source) {
	docs.SetDescription(source.description);
	if (!source.example.empty()) {
		docs.AddExample("", source.example);
	}
	if (!source.category.empty()) {
		docs.AddCategory(source.category);
	}
}

//! Writes one library cell into a stable-API vector: strings by reference to their bytes, the
//! rest through a stable-API value.
void WriteCell(cx::Vector &vector, cx::LogicalTypeId vector_type, idx_t row, const ShimValue &value,
               cx::Factory &factory) {
	if (value.IsNull()) {
		vector.SetNull(row);
		return;
	}
	auto id = value.type().id();
	if (!value.Foreign() && ((id == LogicalTypeId::VARCHAR && vector_type == cx::LogicalTypeId::VARCHAR) ||
	                         (id == LogicalTypeId::BLOB && vector_type == cx::LogicalTypeId::BLOB))) {
		vector.AssignString(row, value.StringPayload());
		return;
	}
	vector.SetValue(row, ToCxx(value, factory));
}

void WriteColumn(cx::Vector vector, const ShimVector &source, idx_t count, cx::Factory &factory) {
	vector.SetSize(count);
	auto vector_type = vector.GetLogicalType().GetTypeId();
	auto &values = source.Values();
	for (idx_t row = 0; row < count; row++) {
		if (row < values.size()) {
			WriteCell(vector, vector_type, row, values[row], factory);
		} else {
			vector.SetNull(row);
		}
	}
}

void TableBind(cx::TableFunction::BindInput &input) {
	try {
		auto &context = input.GetContext();
		ShimCallScope scope(context);
		auto &entry = input.GetUserData<ShimTableEntry>();
		auto &factory = context.GetFactory();
		duckdb_aws_shim::TableFunctionBindInput bind_input;
		auto positional = input.GetArgumentCounts().NamedOffset();
		for (idx_t i = 0; i < input.GetArgCount(); i++) {
			auto value = FromCxx(input.GetConstantArgument(i), factory);
			if (i < positional) {
				bind_input.inputs.push_back(std::move(value));
			} else {
				bind_input.named_parameters.emplace_back(Identifier(input.GetArgName(i)), std::move(value));
			}
		}
		std::vector<LogicalType> types;
		std::vector<Identifier> names;
		auto data = entry.function.bind(scope.Facade(), bind_input, types, names);
		for (idx_t i = 0; i < types.size(); i++) {
			input.AddResultColumn(names[i].GetIdentifierName(), ToCxxType(types[i], factory));
		}
		input.SetBindData<ShimBindData>(std::move(data), std::move(types));
	} catch (...) {
		RethrowAsCxx();
	}
}

void TableInit(cx::TableFunction::InitGlobalInput &input) {
	try {
		ShimCallScope scope(input.GetContext());
		auto &entry = input.GetUserData<ShimTableEntry>();
		std::unique_ptr<GlobalTableFunctionState> state;
		if (entry.function.init_global) {
			duckdb_aws_shim::TableFunctionInitInput init_input;
			init_input.bind_data = input.GetBindData<ShimBindData>().data.get();
			state = entry.function.init_global(scope.Facade(), init_input);
		}
		input.SetGlobalState<ShimGlobalState>(std::move(state));
		input.SetMaxThreads(1);
	} catch (...) {
		RethrowAsCxx();
	}
}

void TableExec(cx::TableFunction::ExecInput &input) {
	try {
		auto &context = input.GetContext();
		ShimCallScope scope(context);
		auto &entry = input.GetUserData<ShimTableEntry>();
		auto &bind = input.GetBindData<ShimBindData>();
		auto &global = input.GetGlobalState<ShimGlobalState>();
		DataChunk chunk;
		for (auto &type : bind.types) {
			chunk.data.emplace_back(type);
		}
		duckdb_aws_shim::TableFunctionInput function_input;
		function_input.bind_data = bind.data.get();
		function_input.global_state = global.state.get();
		entry.function.function(scope.Facade(), function_input, chunk);
		auto output = input.GetOutputChunk();
		auto &factory = context.GetFactory();
		for (idx_t col = 0; col < chunk.data.size(); col++) {
			WriteColumn(output.GetVector(col), chunk.data[col], chunk.size(), factory);
		}
	} catch (...) {
		RethrowAsCxx();
	}
}

void ScalarExec(cx::ScalarFunction::ExecInput &input) {
	try {
		auto &entry = input.GetUserData<ShimScalarEntry>();
		if (!input.HasContext()) {
			throw duckdb_aws_shim::InternalException("%s ran without a client context", entry.function.name);
		}
		auto &context = input.GetContext();
		ShimCallScope scope(context);
		auto &factory = context.GetFactory();
		auto count = input.GetRowCount();
		DataChunk args;
		for (idx_t i = 0; i < input.GetArgCount(); i++) {
			auto arg = input.GetArg(i);
			ShimVector column(FromCxxType(arg.GetLogicalType()), count);
			for (idx_t row = 0; row < count; row++) {
				column.Append(FromCxx(arg.GetValue(row), factory));
			}
			args.data.push_back(std::move(column));
		}
		args.SetCardinality(count);
		ShimVector result(entry.function.signature.return_type, count);
		ExpressionState state(&scope.Facade());
		entry.function.function(args, state, result);
		WriteColumn(input.GetResult(), result, count, factory);
	} catch (...) {
		RethrowAsCxx();
	}
}

cx::FunctionStability ToCxxStability(duckdb_aws_shim::FunctionStability stability) {
	switch (stability) {
	case duckdb_aws_shim::FunctionStability::VOLATILE:
		return cx::FunctionStability::VOLATILE;
	case duckdb_aws_shim::FunctionStability::CONSISTENT_WITHIN_QUERY:
		return cx::FunctionStability::CONSISTENT_WITHIN_QUERY;
	default:
		return cx::FunctionStability::CONSISTENT;
	}
}

//! Hands what the library registered on its ExtensionLoader to the stable API.
void RegisterLoader(cx::Extension &extension, cx::Factory &factory, duckdb_aws_shim::ExtensionLoader &loader) {
	for (auto &info : loader.table_functions) {
		for (auto &function : info.functions.functions) {
			auto table_function = cx::TableFunction::Create(factory);
			table_function.SetName(function.name);
			table_function.WithSignature(
			    [&](cx::FunctionSignature &signature) { AddSignature(signature, function.signature, factory, false); });
			table_function.WithDocs([&](cx::FunctionDocs &docs) { ApplyDocs(docs, info.docs); });
			table_function.SetUserData<ShimTableEntry>(function);
			table_function.SetBindCallback(TableBind);
			table_function.SetInitGlobalCallback(TableInit);
			table_function.SetExecCallback(TableExec);
			extension.Register(table_function);
		}
	}
	for (auto &info : loader.scalar_functions) {
		for (auto &function : info.functions.functions) {
			auto scalar_function = cx::ScalarFunction::Create(factory);
			scalar_function.SetName(function.name);
			scalar_function.WithSignature(
			    [&](cx::FunctionSignature &signature) { AddSignature(signature, function.signature, factory, true); });
			scalar_function.WithDocs([&](cx::FunctionDocs &docs) { ApplyDocs(docs, info.docs); });
			scalar_function.SetUserData<ShimScalarEntry>(function);
			scalar_function.SetExecCallback(ScalarExec);
			scalar_function.SetStability(ToCxxStability(function.stability));
			scalar_function.SetNullHandling(function.null_handling ==
			                                        duckdb_aws_shim::FunctionNullHandling::SPECIAL_HANDLING
			                                    ? cx::FunctionNullHandling::SPECIAL
			                                    : cx::FunctionNullHandling::DEFAULT);
			scalar_function.SetFallibility(function.fallible ? cx::FunctionFallibility::FALLIBLE
			                                                 : cx::FunctionFallibility::INFALLIBLE);
			extension.Register(scalar_function);
		}
	}
}

//! SET-time validation of aws_sdk_models_source: 'baked', 'cli' (the AWS CLI / botocore model
//! search path) or an existing botocore-layout folder. A folder is resolved to an absolute path
//! so the value - also the model cache key - does not depend on the working directory at
//! lookup time; 'cli' resolves its whole search path here for the same reason, and a missing
//! CLI fails the SET, not the first call.
void UpdateAwsSdkModelsSource(cx::CustomOption::UpdateInput &input) {
	if (input.IsReset()) {
		return;
	}
	try {
		auto &context = input.GetContext();
		ShimCallScope scope(context);
		auto &factory = context.GetFactory();
		auto parameter = FromCxx(input.GetValue(), factory);
		if (parameter.IsNull()) {
			duckdb::CheckAwsModelsSourceSpelling(std::string(), "aws_sdk_models_source");
		}
		auto value = duckdb_aws_shim::StringValue::Get(parameter.DefaultCastAs(LogicalType(LogicalTypeId::VARCHAR)));
		auto &fs = duckdb_aws_shim::FileSystem::GetFileSystem(scope.Facade());
		auto normalized = duckdb::NormalizeAwsModelsSource(fs, value, "aws_sdk_models_source");
		if (normalized == "cli") {
			duckdb::StoreAwsCliModelsSearchPath(scope.Facade(),
			                                    duckdb::ResolveAwsCliModelsSearchPath(fs, "aws_sdk_models_source"));
		}
		input.SetValue(ToCxx(ShimValue(std::move(normalized)), factory));
	} catch (...) {
		RethrowAsCxx();
	}
}

} // namespace

void RegisterAwsSdkCallFunctions(cx::Extension &extension, cx::Context &context) {
	auto &factory = context.GetFactory();
	// GLOBAL scope, as aws_network_calls_via_duckdb: table functions resolve settings through
	// contexts the recipe framework may not share a session with.
	auto models_source = cx::CustomOption::Create(factory);
	models_source.SetName("aws_sdk_models_source")
	    .SetDescription("Where aws_sdk_call reads AWS service models from: 'baked' (the default, the models "
	                    "compiled into the extension), a botocore-layout folder "
	                    "(<folder>/<service>/<api-version>/service-2.json), or 'cli' (the AWS CLI / botocore "
	                    "search path: ~/.aws/models, the AWS_DATA_PATH folders, then the installed CLI's own "
	                    "data directory, first folder carrying a service wins; refused at SET when no "
	                    "installed CLI is found). Whatever is configured is the ONLY model source - a service "
	                    "absent from it is unknown even when a baked model exists.")
	    .SetType(factory.CreateType(cx::LogicalTypeId::VARCHAR))
	    .SetDefaultValue(cx::Value::Create(factory, cx::varchar_t(std::string_view("baked"))))
	    .SetDefaultScope(cx::SettingScope::GLOBAL)
	    .SetUpdateCallback(UpdateAwsSdkModelsSource);
	extension.Register(models_source);

	duckdb_aws_shim::ExtensionLoader loader;
	try {
		ShimCallScope scope(context);
		duckdb::AwsSdkCallFunctions::Register(loader);
	} catch (...) {
		RethrowAsCxx();
	}
	RegisterLoader(extension, factory, loader);
}

void RegisterAwsSdkCallTestFunctions(cx::Extension &extension, cx::Context &context) {
#ifdef DUCKDB_AWS_SDK_CALL_TEST_FUNCTIONS
	auto &factory = context.GetFactory();
	duckdb_aws_shim::ExtensionLoader loader;
	try {
		ShimCallScope scope(context);
		duckdb::RegisterAwsSdkCallApiTests(loader);
		duckdb::RegisterAwsXmlTests(loader);
		duckdb::RegisterAwsSdkCustomizationTests(loader);
	} catch (...) {
		RethrowAsCxx();
	}
	RegisterLoader(extension, factory, loader);
#else
	(void)extension;
	(void)context;
#endif
}

} // namespace duckdb_aws
