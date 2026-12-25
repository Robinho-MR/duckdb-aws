#include "arn_storage.hpp"
#include "aws_client.hpp"
#include "aws_default_secret_storage.hpp"
#include "aws_http_client.hpp"
#include "aws_sdk_bridge.hpp"
#include "aws_secret.hpp"
#include "cloudformation_functions.hpp"
#include "cloudformation_stack_resource.hpp"
#include "create_aws_legacy_function_stubs.hpp"
#include "duckdb_cpp_extension.hpp"
#include "rds/rds_utils.hpp"
#include "redshift/redshift_utils.hpp"
#include "s3_functions.hpp"
#include "s3_metadata_functions.hpp"
#include "s3_resource.hpp"
#include "s3tables_functions.hpp"
#include "s3tables_resource.hpp"
#include "system_tables_functions.hpp"
#include "system_tables_resource.hpp"

#include <chrono>
#include <cstdio>

namespace duckdb_aws {

namespace {

//! Stage timer for LoadInternal, reporting through DuckDB's logger as log type
//! "aws" at INFO level: `CALL enable_logging(level = 'info')` before `LOAD aws`
//! and the per-stage times land in duckdb_logs as type "aws". When logging is
//! off - the default - core drops the entries.
struct InitProfiler {
	static constexpr const char *LOG_TYPE = "aws";
	InitProfiler(const Context &context_p, const char *total_label)
	    : context(context_p), label(total_label), start(std::chrono::steady_clock::now()), last(start) {
	}
	void Stage(const char *name) {
		auto now = std::chrono::steady_clock::now();
		Write(name, now - last);
		last = now;
	}
	~InitProfiler() {
		try {
			Write(label, std::chrono::steady_clock::now() - start);
		} catch (...) { // a destructor must not throw, e.g. while LOAD unwinds
		}
	}
	void Write(const char *name, std::chrono::steady_clock::duration elapsed) {
		// Format renders every argument as text; the milliseconds keep three
		// decimals, as in the original.
		char ms[64];
		std::snprintf(ms, sizeof(ms), "%.3f", std::chrono::duration<double, std::milli>(elapsed).count());
		context.Log(LogLevel::LOG_INFO, Format("LoadInternal stage %s: %s ms", name, ms), LOG_TYPE);
	}
	const Context &context;
	const char *label;
	std::chrono::steady_clock::time_point start;
	std::chrono::steady_clock::time_point last;
};

} // namespace

//! aws_sdk_initialized(): test support for the lazy SDK init.
static void AwsSdkInitializedFunction(ScalarFunction::ExecInput &input) {
	auto count = input.GetRowCount();
	auto result = input.GetResult();
	result.SetSize(count);
	auto data = result.GetDataMutable<bool>();
	auto initialized = IsAwsSdkInitialized();
	for (idx_t i = 0; i < count; i++) {
		data[i] = initialized;
	}
}

static void LoadInternal(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();
	// The "aws" log type: `CALL enable_logging('aws')` must know it before
	// anything logs under it.
	auto log_type = LogType::Create(factory);
	log_type.SetName(InitProfiler::LOG_TYPE).SetLevel(LogLevel::LOG_INFO);
	extension.Register(log_type);
	InitProfiler profile(context, "TOTAL");
	// Aws::InitAPI is NOT called here: it is deferred to the first code path
	// that needs the SDK (EnsureAwsSdkInitialized in aws_client.hpp), which keeps
	// LOAD at a few ms. Nothing below may construct SDK clients, providers or
	// configurations.
	profile.Stage("sdk init (deferred, no-op)");

	// Opt-in on native, where the default keeps the AWS SDK's own HTTP client;
	// defaults to true under wasm, where the bridge is the only path and the
	// setting is otherwise ignored. Registered as GLOBAL: the client factory
	// reads this off the DatabaseInstance, which never sees a session-scoped
	// value, so the default SESSION scope would make a plain SET silently do
	// nothing.
	auto network_option = CustomOption::Create(factory);
	network_option.SetName(NETWORK_VIA_DUCKDB_SETTING)
	    .SetDescription("Route all AWS SDK network calls through DuckDB's HTTP "
	                    "layer (httpfs transport) "
	                    "instead of the AWS SDK's own HTTP client. On native it "
	                    "avoids statically linking "
	                    "libcurl and patching its CA-certificate path; defaults "
	                    "to false. Always on under "
	                    "WebAssembly, where it defaults to true.")
	    .SetType(factory.ParseType("BOOLEAN"))
	    .SetDefaultValue(BoolValue(factory, AWS_NETWORK_VIA_DUCKDB_DEFAULT))
	    .SetDefaultScope(SettingScope::GLOBAL);
	extension.Register(network_option);

	// Must run before any AWS client is constructed. The factory reads the
	// setting per client, so the toggle stays live.
	RegisterDuckDBAwsHttpClientFactory(context.GetInstanceRef());

	CreateAwsSecretFunctions::InitializeCurlCertificates(context);
	profile.Stage("http factory + network fns");
	CreateAwsLegacyFunctionStubs::Register(extension, factory);
	CreateAwsSecretFunctions::Register(extension, factory);
	AwsDefaultSecretStorage::Register(extension, factory);
	profile.Stage("secret functions + storage");

	// `TYPE redshift_postgres`: this extension's Redshift-over-Postgres attach,
	// by cluster id or ARN.
	Redshift::RegisterStorageExtension(extension, factory);

	// `TYPE rds`: by instance id or ARN; also where RDS ARNs are dispatched to.
	Rds::RegisterStorageExtension(extension, factory);

	// `ATTACH 'arn:aws:...'` dispatches to the type serving the ARN's service;
	// `TYPE redshift` is the redshift extension from aws.amazon.com, loaded on
	// first use.
	ArnStorage::RegisterStorageExtension(extension, context);
	profile.Stage("storage extensions");

	CloudFormationFunctions::Register(extension, factory);
	S3Functions::Register(extension, factory);
	// The aws.s3.bucket external-resource type, built on those functions.
	S3Resource::Register(extension, factory);
	CloudFormationStackResource::Register(extension, factory);
	profile.Stage("cf + s3 functions/resources");

	// Listing + lifecycle over the S3 Tables control plane.
	S3TablesFunctions::Register(extension, factory);
	// The aws.s3tables.bucket external-resource type, built on those functions.
	S3TablesResource::Register(extension, factory);

	// The AWS system tables: Iceberg tables AWS services write into the account's
	// aws-* table buckets, and the S3 Metadata configuration that produces the
	// aws-s3 ones.
	S3MetadataFunctions::Register(extension, factory);
	SystemTablesFunctions::Register(extension, factory);
	SystemTablesResource::Register(extension, factory);
	profile.Stage("s3tables + system tables");

	// aws_sdk_call: the model-driven interpreter for AWS API calls, its
	// companions and the aws_sdk_models_source setting.
	RegisterAwsSdkCallFunctions(extension, context);
	auto initialized_fn = ScalarFunction::Create(factory);
	initialized_fn.SetName("aws_sdk_initialized");
	initialized_fn.WithSignature(
	    [&](FunctionSignature &signature) { signature.SetReturnType(factory.ParseType("BOOLEAN")); });
	initialized_fn.SetExecCallback(AwsSdkInitializedFunction);
	initialized_fn.SetStability(FunctionStability::VOLATILE);
	initialized_fn.WithDocs([&](FunctionDocs &docs) {
		docs.SetDescription("Test support: whether aws-sdk-cpp has been initialized in this "
		                    "process. LOAD defers Aws::InitAPI to the first code path that needs "
		                    "the SDK (docs/init_cost.md); the model-driven interpreter path must "
		                    "never trip it. Not part of the stable surface.");
		docs.AddExample("", "SELECT aws_sdk_initialized()");
		docs.AddCategory("aws_sdk-test");
	});
	extension.Register(initialized_fn);
	profile.Stage("aws_sdk_call functions");
	// The fixed test suites, compiled in only when the AWS_SDK_CALL_TEST_FUNCTIONS
	// build option is ON (test builds); release builds do not carry them.
	RegisterAwsSdkCallTestFunctions(extension, context);
	profile.Stage("test functions");
}

} // namespace duckdb_aws

DUCKDB_CPP_EXTENSION_ENTRYPOINT(duckdb::cxx::Extension &extension, duckdb::cxx::Context &context) {
	duckdb_aws::LoadInternal(extension, context);
}
