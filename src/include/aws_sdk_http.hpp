#pragma once

// The HTTP seam of the aws_sdk_models library: upstream's aws_http_client.hpp declarations the
// library calls, in the library's vocabulary. Implemented in src/aws_sdk_bridge.cpp over the
// stable C++ API (the extension's own aws_http_client.hpp is the stable-API side).

#include "aws_duckdb_shim.hpp"

namespace duckdb {

//! Binds AWS SDK client construction on the calling thread to a database for its lifetime (see
//! duckdb_aws::AwsInstanceBinding): credential providers built underneath send through it.
class AwsInstanceBinding {
public:
	explicit AwsInstanceBinding(DatabaseInstance &db);
	~AwsInstanceBinding();
	AwsInstanceBinding(const AwsInstanceBinding &) = delete;
	AwsInstanceBinding &operator=(const AwsInstanceBinding &) = delete;

private:
	shared_ptr<void> binding;
};

struct AwsRawHttpResponse {
	//! False when no HTTP exchange happened at all (connect/DNS/TLS failure); `error` says why.
	bool request_made = false;
	int32_t status = 0;
	case_insensitive_map_t<string> headers;
	string body;
	string error;
	//! True when receiving was stopped early because the body passed max_response_bytes;
	//! `body` holds what arrived before the stop, `status`/`headers` are the real ones.
	bool body_overflow = false;
};

//! One HTTP exchange through DuckDB's HTTP layer, with no retries and no redirects: the caller
//! signs, retries and follows itself.
AwsRawHttpResponse PerformAwsHttpRequest(DatabaseInstance &db, const string &method, const string &url,
                                         const vector<pair<string, string>> &headers, const string &body,
                                         idx_t timeout_seconds, idx_t max_response_bytes = 0);

} // namespace duckdb
