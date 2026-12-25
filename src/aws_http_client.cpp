#include "aws_http_client.hpp"
#include "aws_client.hpp"

#include <aws/core/Aws.h>

#include <aws/core/client/ClientConfiguration.h>
#include <aws/core/http/HttpClient.h>
#include <aws/core/http/HttpClientFactory.h>
#include <aws/core/http/HttpRequest.h>
#include <aws/core/http/HttpTypes.h>
#include <aws/core/http/standard/StandardHttpRequest.h>
#include <aws/core/http/standard/StandardHttpResponse.h>

// The default path hands back the SDK's own transport, and which one that is
// depends on how the SDK was built rather than on the host OS: a Windows SDK
// built with FORCE_CURL uses curl, and keying this on _WIN32 would leave
// WinHttpSyncHttpClient unresolved at link time. The SDK's own selection macros
// (ENABLE_CURL_CLIENT etc.) are not exported to consumers, but it installs only
// the headers for the transport it was compiled with, so probe for those. Where
// neither is present (emscripten) the bridge is the only path and the setting
// is ignored.
#if defined(__EMSCRIPTEN__)
#define AWS_HTTP_SDK_FALLBACK 0
#define AWS_HTTP_SDK_FALLBACK_CURL 0
#elif defined(_WIN32) &&                                                       \
    __has_include(<aws/core/http/windows/WinHttpSyncHttpClient.h>)
#define AWS_HTTP_SDK_FALLBACK 1
#define AWS_HTTP_SDK_FALLBACK_CURL 0
#include <aws/core/http/windows/WinHttpSyncHttpClient.h>
#elif __has_include(<aws/core/http/curl/CurlHttpClient.h>)
#define AWS_HTTP_SDK_FALLBACK 1
#define AWS_HTTP_SDK_FALLBACK_CURL 1
#include <aws/core/http/curl/CurlHttpClient.h>
#else
#define AWS_HTTP_SDK_FALLBACK 0
#define AWS_HTTP_SDK_FALLBACK_CURL 0
#endif

#include <atomic>
#include <mutex>
#include <sstream>

namespace duckdb_aws {

const char *const NETWORK_VIA_DUCKDB_SETTING = "aws_network_calls_via_duckdb";

//! Set by AwsInstanceBinding for the duration of an operation, so the
//! process-global factory can tell which DatabaseInstance an AWS client is
//! being built for.
static thread_local std::optional<InstanceRef> bound_instance;

namespace {

//! The database whose settings AWS clients built outside any binding follow:
//! the last one to LOAD the extension. Process state, written by every LOAD and
//! read by the factory, so it lives behind a mutex.
std::mutex fallback_db_mutex;
std::optional<InstanceRef> fallback_db;

} // namespace

AwsInstanceBinding::AwsInstanceBinding(const InstanceRef &db)
    : previous(bound_instance) {
  bound_instance = db;
}

AwsInstanceBinding::~AwsInstanceBinding() {
  bound_instance = std::move(previous);
}

namespace {

//! Falls back to AWS_NETWORK_VIA_DUCKDB_DEFAULT (false on native, so the SDK's
//! own transport stays in use unless the bridge is explicitly enabled; true
//! under wasm). Registered as a GLOBAL-scoped option, since this is read off
//! the DatabaseInstance rather than a ClientContext and a session-scoped value
//! would never be seen here.
bool NetworkCallsViaDuckDB(const InstanceRef &db) {
  auto value = db.GetSetting(NETWORK_VIA_DUCKDB_SETTING);
  if (value && !value->IsNull()) {
    return value->Get<bool>();
  }
  return AWS_NETWORK_VIA_DUCKDB_DEFAULT;
}

#if AWS_HTTP_SDK_FALLBACK_CURL
std::atomic<bool> curl_global_initialized{false};

//! Aws::Http::SetHttpClientFactory() calls CleanupHttp(), which tears down
//! curl's global state through the default factory, and nothing ever
//! re-initializes it: a later Aws::InitAPI() finds a non-null factory and only
//! calls our InitStaticState(). So the fallback client has to bring curl back
//! up itself before the first curl_easy_init().
void EnsureCurlGlobalState() {
  bool expected = false;
  if (curl_global_initialized.compare_exchange_strong(expected, true)) {
    Aws::Http::CurlHttpClient::InitGlobalState();
  }
}
#endif

bool TryGetRequestType(Aws::Http::HttpMethod method, HttpMethod &result) {
  switch (method) {
  case Aws::Http::HttpMethod::HTTP_GET:
    result = HttpMethod::HTTP_GET;
    return true;
  case Aws::Http::HttpMethod::HTTP_PUT:
    result = HttpMethod::HTTP_PUT;
    return true;
  case Aws::Http::HttpMethod::HTTP_HEAD:
    result = HttpMethod::HTTP_HEAD;
    return true;
  case Aws::Http::HttpMethod::HTTP_DELETE:
    result = HttpMethod::HTTP_DELETE;
    return true;
  case Aws::Http::HttpMethod::HTTP_POST:
    result = HttpMethod::HTTP_POST;
    return true;
  case Aws::Http::HttpMethod::HTTP_OPTIONS:
    result = HttpMethod::HTTP_OPTIONS;
    return true;
  default:
    // PATCH has no HTTPUtil equivalent. Refuse it rather than silently issuing
    // it as a POST, which a server would act on with different semantics.
    return false;
  }
}

//! Core HTTPUtil implements only GET; Put/Head/Delete/Post all throw
//! NotImplemented. Some AWS calls use POST, so an httpfs-provided transport is
//! required. Auto-load it rather than surfacing an opaque "POST request not
//! implemented".
void RequireTransport(const InstanceRef &db) {
  if (db.GetHttpTransportName() != "Built-In") {
    return;
  }
  if (db.TryAutoloadExtension("httpfs") &&
      db.GetHttpTransportName() != "Built-In") {
    return;
  }
  throw InvalidConfigurationException(Format(
      "AWS network calls are routed through DuckDB's HTTP layer, which only "
      "supports GET without the httpfs "
      "extension. Run 'INSTALL httpfs; LOAD httpfs;'"
#if AWS_HTTP_SDK_FALLBACK
      ", or 'SET GLOBAL %s = false' to use the AWS SDK's own HTTP client",
      NETWORK_VIA_DUCKDB_SETTING));
#else
      ));
#endif
}

//! HTTPUtil::DecomposeURL throws unless a '/' follows the authority, but the
//! SDK serializes query-protocol endpoints as a bare host
//! ("https://cloudformation. us-east-1.amazonaws.com"). SigV4 canonicalizes an
//! empty path to "/" as well, so adding it keeps the URL consistent with what
//! was signed.
string EnsureUrlHasPath(string url) {
  auto scheme_pos = url.find("://");
  size_t authority_start = (scheme_pos == string::npos) ? 0 : scheme_pos + 3;
  auto sep_pos = url.find_first_of("/?#", authority_start);
  if (sep_pos == string::npos) {
    return url + "/";
  }
  if (url[sep_pos] != '/') {
    // "https://host?a=b" -> "https://host/?a=b"
    url.insert(sep_pos, "/");
  }
  return url;
}

string ReadRequestBody(const std::shared_ptr<Aws::Http::HttpRequest> &request) {
  const auto &body = request->GetContentBody();
  if (!body) {
    return string();
  }
  // Rewind BEFORE reading: SigV4 hashes this same stream when signing, leaving
  // it at end-of-stream. Reading from there sends an empty body and AWS answers
  // <UnknownOperationException/>. Rewind afterwards too, for any later
  // consumer.
  body->clear();
  body->seekg(0, std::ios_base::beg);
  std::stringstream ss;
  ss << body->rdbuf();
  body->clear();
  body->seekg(0, std::ios_base::beg);
  return ss.str();
}

class DuckDBAwsHttpClient : public Aws::Http::HttpClient {
public:
  explicit DuckDBAwsHttpClient(std::optional<InstanceRef> db_p)
      : db(std::move(db_p)) {}

  std::shared_ptr<Aws::Http::HttpResponse> MakeRequest(
      const std::shared_ptr<Aws::Http::HttpRequest> &request,
      Aws::Utils::RateLimits::RateLimiterInterface *, // read limiter unused
      Aws::Utils::RateLimits::RateLimiterInterface *)
      const override { // write limiter unused
    auto aws_response =
        Aws::MakeShared<Aws::Http::Standard::StandardHttpResponse>(
            "DuckDBAwsHttp", request);

    try {
      // The AWS client factory is process-global, so this outlives the instance
      // it was registered for. Fail cleanly instead of using a destroyed
      // DatabaseInstance.
      if (!db || !db->IsAlive()) {
        throw InvalidConfigurationException(
            "The DuckDB instance this AWS client was created for has been "
            "closed");
      }

      HttpRequest http_request;
      if (!TryGetRequestType(request->GetMethod(), http_request.method)) {
        throw NotImplementedException(
            Format("HTTP method %s is not supported when AWS network calls are "
                   "routed through DuckDB's HTTP "
                   "layer",
                   Aws::Http::HttpMethodMapper::GetNameForHttpMethod(
                       request->GetMethod())));
      }

      RequireTransport(*db);
      http_request.url =
          EnsureUrlHasPath(request->GetUri().GetURIString(true).c_str());

      for (const auto &header : request->GetHeaders()) {
        // Fetch forbids scripts from setting these and derives them itself
        // (host from the URL, content-length from the body). SigV4 signs
        // 'host', but the browser reproduces the same value, so the signature
        // still validates.
        auto lower = Lower(header.first.c_str());
        if (lower == "host" || lower == "content-length") {
          continue;
        }
        // These replace the headers DuckDB adds itself, so the SDK's own
        // user-agent is kept.
        http_request.headers.emplace_back(header.first.c_str(),
                                          header.second.c_str());
      }
      if (http_request.method == HttpMethod::HTTP_POST ||
          http_request.method == HttpMethod::HTTP_PUT) {
        http_request.body = ReadRequestBody(request);
      }
      if (http_request.method == HttpMethod::HTTP_PUT) {
        http_request.content_type = request->GetContentType().c_str();
      }

      // The request goes through HTTPUtil::Request, which activates
      // try_request, RunRequestWithRetry's backoff and LogRequest, and hands
      // the client back so httpfs can cache the connection.
      auto response = db->SendHttpRequest(http_request);

      if (response.status == 0) {
        // No HTTP status came back at all: a connect/DNS/TLS failure, which
        // try_request returns as a response carrying request_error instead of
        // throwing. Report it as REQUEST_NOT_MADE with the message, so the SDK
        // sees a retryable network error rather than an unknown status 0 with
        // no explanation.
        aws_response->SetResponseCode(
            Aws::Http::HttpResponseCode::REQUEST_NOT_MADE);
        aws_response->SetClientErrorType(
            Aws::Client::CoreErrors::NETWORK_CONNECTION);
        aws_response->SetClientErrorMessage(response.error.c_str());
        return aws_response;
      }

      aws_response->SetResponseCode(static_cast<Aws::Http::HttpResponseCode>(
          static_cast<int>(response.status)));
      for (const auto &header : response.headers) {
        aws_response->AddHeader(header.first.c_str(), header.second.c_str());
      }
      if (!response.body.empty()) {
        aws_response->GetResponseBody().write(
            response.body.data(),
            static_cast<std::streamsize>(response.body.size()));
      }
    } catch (std::exception &ex) {
      aws_response->SetResponseCode(
          Aws::Http::HttpResponseCode::REQUEST_NOT_MADE);
      aws_response->SetClientErrorType(
          Aws::Client::CoreErrors::NETWORK_CONNECTION);
      aws_response->SetClientErrorMessage(EngineErrorText(ex).c_str());
    }
    return aws_response;
  }

private:
  std::optional<InstanceRef> db;
};

class DuckDBAwsHttpClientFactory : public Aws::Http::HttpClientFactory {
public:
  DuckDBAwsHttpClientFactory() = default;

  void InitStaticState() override {
#if AWS_HTTP_SDK_FALLBACK_CURL
    EnsureCurlGlobalState();
#endif
  }

  void CleanupStaticState() override {
#if AWS_HTTP_SDK_FALLBACK_CURL
    if (curl_global_initialized.exchange(false)) {
      Aws::Http::CurlHttpClient::CleanupGlobalState();
    }
#endif
  }

  //! Prefer the instance bound for this operation; fall back to the one that
  //! registered this factory, which is all we have for AWS clients built
  //! outside any binding (the SDK's own internal clients, say).
  std::optional<InstanceRef> ResolveInstance() const {
    if (bound_instance && bound_instance->IsAlive()) {
      return bound_instance;
    }
    std::lock_guard<std::mutex> guard(fallback_db_mutex);
    return fallback_db;
  }

  std::shared_ptr<Aws::Http::HttpClient> CreateHttpClient(
      const Aws::Client::ClientConfiguration &config) const override {
    auto resolved = ResolveInstance();
#if AWS_HTTP_SDK_FALLBACK
    if (!resolved || !resolved->IsAlive() ||
        !NetworkCallsViaDuckDB(*resolved)) {
      // Not opted in, or no live instance to read the setting from (native
      // only): behave exactly as the SDK's default factory would.
#if AWS_HTTP_SDK_FALLBACK_CURL
      EnsureCurlGlobalState();
      return Aws::MakeShared<Aws::Http::CurlHttpClient>("DuckDBAwsHttp",
                                                        config);
#else
      return Aws::MakeShared<Aws::Http::WinHttpSyncHttpClient>("DuckDBAwsHttp",
                                                               config);
#endif
    }
#else
    (void)config;
#endif
    // The bridge deliberately ignores ClientConfiguration. Every config in this
    // extension comes from BuildClientConfigWithCa(), i.e. SDK defaults plus a
    // caFile detected for the SDK's statically linked curl -- none of it is
    // user intent expressed through DuckDB. On this path the transport is
    // httpfs, which owns its own CA store, timeouts and proxy, configured by
    // DuckDB's http settings. Forwarding the SDK's values would override those
    // with defaults nobody asked for (its requestTimeoutMs of 3000 would cut
    // DuckDB's 30s timeout to 3s) and point TLS at a CA path we guessed.
    return Aws::MakeShared<DuckDBAwsHttpClient>("DuckDBAwsHttp",
                                                std::move(resolved));
  }

  std::shared_ptr<Aws::Http::HttpRequest>
  CreateHttpRequest(const Aws::String &uri, Aws::Http::HttpMethod method,
                    const Aws::IOStreamFactory &streamFactory) const override {
    return CreateHttpRequest(Aws::Http::URI(uri), method, streamFactory);
  }

  std::shared_ptr<Aws::Http::HttpRequest>
  CreateHttpRequest(const Aws::Http::URI &uri, Aws::Http::HttpMethod method,
                    const Aws::IOStreamFactory &streamFactory) const override {
    auto request = Aws::MakeShared<Aws::Http::Standard::StandardHttpRequest>(
        "DuckDBAwsHttp", uri, method);
    request->SetResponseStreamFactory(streamFactory);
    return request;
  }
};

} // namespace

static std::atomic<bool> sdk_initialized{false};

void EnsureAwsSdkInitialized() {
  // LOAD can run for several databases of one process at the same time
  // (duckdb/duckdb#28518). The SDK's initialization is process state and is
  // not thread safe, so it happens exactly once per process - on the first
  // SDK-needing code path rather than at LOAD - and the extension never shuts
  // it down. The HTTP client factory may already be installed by then
  // (RegisterDuckDBAwsHttpClientFactory runs at LOAD): InitAPI finds a non-null
  // factory and only calls its InitStaticState.
  static std::once_flag initialized;
  std::call_once(initialized, [] {
    Aws::SDKOptions options;
    // Without these two overrides InitAPI builds its default CRT io stack: an
    // event loop group with one thread PER CORE plus an 8-thread host resolver
    // and a default TLS client context. No CRT-based client runs in this build
    // (the SDK's curl client and DuckDB's transport carry every request), so a
    // 1-thread group and resolver keep the SDK's invariants at a fraction of
    // the cost and the TLS context is skipped.
    options.ioOptions.clientBootstrap_create_fn = []() {
      Aws::Crt::Io::EventLoopGroup event_loop_group(1);
      Aws::Crt::Io::DefaultHostResolver resolver(event_loop_group, 1, 1);
      auto bootstrap = Aws::MakeShared<Aws::Crt::Io::ClientBootstrap>(
          "DuckDBAwsInit", event_loop_group, resolver);
      bootstrap->EnableBlockingShutdown();
      return bootstrap;
    };
    options.ioOptions.tlsConnectionOptions_create_fn = []() {
      return std::shared_ptr<Aws::Crt::Io::TlsConnectionOptions>();
    };
    Aws::InitAPI(options);
    sdk_initialized.store(true);
  });
}

bool IsAwsSdkInitialized() { return sdk_initialized.load(); }

void RegisterDuckDBAwsHttpClientFactory(const InstanceRef &db) {
  // NOTE: Aws::Http::SetHttpClientFactory is process-global, so with several
  // DatabaseInstances in one process the last LOAD wins and all AWS traffic
  // follows that instance's HTTP settings. The weak reference keeps that from
  // becoming a use-after-free when it is closed.
  //
  // LOAD can run for several databases at the same time (duckdb/duckdb#28518).
  // SetHttpClientFactory tears down and rebuilds SDK state and is not thread
  // safe, so the factory is installed exactly once per process; later LOADs
  // only move the fallback database it reads.
  {
    std::lock_guard<std::mutex> guard(fallback_db_mutex);
    fallback_db = db;
  }
  static std::once_flag installed;
  std::call_once(installed, [] {
    Aws::Http::SetHttpClientFactory(
        Aws::MakeShared<DuckDBAwsHttpClientFactory>("DuckDBAwsHttp"));
  });
}

} // namespace duckdb_aws
