#include "aws_secret.hpp"
#include "aws_client.hpp"
#include "aws_http_client.hpp"
#include "rds/rds_utils.hpp"
#include "utils/utils.hpp"

#include <aws/core/Aws.h>
#include <aws/core/auth/AWSCredentialsProviderChain.h>
#include <aws/core/auth/GeneralHTTPCredentialsProvider.h>
#include <aws/core/auth/SSOCredentialsProvider.h>
#include <aws/core/auth/STSCredentialsProvider.h>
#include <aws/core/client/ClientConfiguration.h>
#include <aws/core/config/AWSConfigFileProfileConfigLoader.h>
#include <aws/core/config/AWSProfileConfigLoaderBase.h>
#include <aws/core/config/EndpointResolver.h>
#include <aws/identity-management/auth/STSAssumeRoleCredentialsProvider.h>
#include <aws/rds/RDSClient.h>
#include <aws/sts/STSClient.h>
#include <chrono>
#include <mutex>
#include <set>

#include <sys/stat.h>

namespace duckdb_aws {

#if defined(__EMSCRIPTEN__)
static constexpr bool AWS_DISABLE_IMDS = true;
#else
static constexpr bool AWS_DISABLE_IMDS = false;
#endif

//! We use a global here to store the path that is selected on the
//! ICAPI::InitializeCurl call
static string SELECTED_CURL_CERT_PATH;

// we statically compile in libcurl, which means the cert file location of the
// build machine is the place curl will look. But not every distro has this file
// in the same location, so we search a number of common locations and use the
// first one we find.
static const char *const CERT_FILE_LOCATIONS[] = {
    // Arch, Debian-based, Gentoo
    "/etc/ssl/certs/ca-certificates.crt",
    // Red Hat 7 based
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    // Red hat 6 based
    "/etc/pki/tls/certs/ca-bundle.crt",
    // OpenSUSE
    "/etc/ssl/ca-bundle.pem",
    // Alpine
    "/etc/ssl/cert.pem"};

// enumerate create secret VALIDATION options without making a formal enum
static bool IsValidationOption(const string &validation) {
  return validation == "exists" || validation == "none";
}

//! Partial duplicate of duckdb's GetDefaultUserAgent(): its format does not fit
//! the SDK's appId field
static string DuckDBAwsUserAgentAppId() { return "duckdb/" + LibraryVersion(); }

//! See aws_client.hpp for rationale.
Aws::Client::ClientConfiguration BuildClientConfigWithCa() {
  EnsureAwsSdkInitialized();
  // With no region in the environment or a profile, the default constructor
  // asks the EC2 metadata service for one. A browser cannot reach
  // 169.254.169.254, and the request is a synchronous XHR without a timeout, so
  // every client construction would block for minutes. Callers set the region.
  Aws::Client::ClientConfigurationInitValues init;
  init.shouldDisableIMDS = AWS_DISABLE_IMDS;
  Aws::Client::ClientConfiguration cfg(init);
  if (!SELECTED_CURL_CERT_PATH.empty()) {
    cfg.caFile = SELECTED_CURL_CERT_PATH;
  }
  // An app id the user set (AWS_SDK_UA_APP_ID or the sdk_ua_app_id profile key)
  // wins
  if (cfg.appId.empty()) {
    cfg.appId = DuckDBAwsUserAgentAppId();
  }
  return cfg;
}

const Value *AwsSecretInput::Find(const string &name) const {
  for (auto &option : options) {
    if (CIEquals(option.first, name)) {
      return &option.second;
    }
  }
  return nullptr;
}

string AwsSecretInput::GetString(const string &name) const {
  auto value = Find(name);
  return value ? value->ToText() : string();
}

static Value CopyValue(Factory &factory, const Value &value) {
  return value.Cast(factory, value.GetLogicalType());
}

//! Parse and set the remaining options
static void ParseCoreS3Config(Factory &factory, const AwsSecretInput &input,
                              Secret &secret) {
  vector<string> options = {"key_id",
                            "secret",
                            "region",
                            "endpoint",
                            "session_token",
                            "url_style",
                            "use_ssl",
                            "requester_pays",
                            "s3_url_compatibility_mode",
                            "http_proxy",
                            "http_proxy_username",
                            "http_proxy_password"};
  for (const auto &val : options) {
    auto set_region_param = input.Find(val);
    if (set_region_param) {
      secret.SetValue(val, CopyValue(factory, *set_region_param));
    }
  }
}

//! Decodes canonical-or-not base64, throwing on a character outside the
//! alphabet or a bad length.
static string FromBase64(const string &input) {
  static constexpr const char *ALPHABET =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (input.size() % 4 != 0) {
    throw InvalidInputException("invalid base64");
  }
  string result;
  for (size_t i = 0; i < input.size(); i += 4) {
    uint32_t bits = 0;
    int padding = 0;
    for (size_t j = 0; j < 4; j++) {
      auto c = input[i + j];
      uint32_t sextet = 0;
      if (c == '=' && i + 4 == input.size() && j >= 2) {
        padding++;
      } else {
        if (padding > 0) {
          throw InvalidInputException("invalid base64");
        }
        auto position = std::strchr(ALPHABET, c);
        if (!position || c == '\0') {
          throw InvalidInputException("invalid base64");
        }
        sextet = static_cast<uint32_t>(position - ALPHABET);
      }
      bits = (bits << 6) | sextet;
    }
    result += static_cast<char>((bits >> 16) & 0xFF);
    if (padding < 2) {
      result += static_cast<char>((bits >> 8) & 0xFF);
    }
    if (padding < 1) {
      result += static_cast<char>(bits & 0xFF);
    }
  }
  return result;
}

static string ToBase64(const string &input) {
  static constexpr const char *ALPHABET =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  string result;
  for (size_t i = 0; i < input.size(); i += 3) {
    uint32_t bits = static_cast<uint8_t>(input[i]) << 16;
    auto remaining = input.size() - i;
    if (remaining > 1) {
      bits |= static_cast<uint8_t>(input[i + 1]) << 8;
    }
    if (remaining > 2) {
      bits |= static_cast<uint8_t>(input[i + 2]);
    }
    result += ALPHABET[(bits >> 18) & 0x3F];
    result += ALPHABET[(bits >> 12) & 0x3F];
    result += remaining > 1 ? ALPHABET[(bits >> 6) & 0x3F] : '=';
    result += remaining > 2 ? ALPHABET[bits & 0x3F] : '=';
  }
  return result;
}

//! Reads the server-side encryption options. They mirror KMS_KEY_ID and
//! SSE_C_KEY of the httpfs `config` provider, so a credential_chain secret can
//! write encrypted objects and keep encrypting them across refreshes.
static void ParseServerSideEncryptionConfig(Factory &factory,
                                            const AwsSecretInput &input,
                                            Secret &secret) {
  auto kms_key_id = input.Find("kms_key_id");
  if (kms_key_id) {
    secret.SetValue("kms_key_id", VarcharValue(factory, kms_key_id->ToText()));
  }
  auto sse_c_key = input.Find("sse_c_key");
  if (!sse_c_key) {
    return;
  }
  auto key = sse_c_key->ToText();
  // Same check as httpfs: canonical base64 of exactly 32 bytes. The error never
  // echoes the key.
  string decoded_key;
  try {
    decoded_key = FromBase64(key);
  } catch (std::exception &) {
    throw InvalidInputException(
        "SSE_C_KEY must be a valid base64-encoded 256-bit key");
  }
  if (decoded_key.size() != 32 || ToBase64(decoded_key) != key) {
    throw InvalidInputException(
        "SSE_C_KEY must be a valid base64-encoded 256-bit key");
  }
  secret.SetValue("sse_c_key", VarcharValue(factory, key));
  secret.AddRedactedKey("sse_c_key");
  // With REFRESH 'auto', refresh_info holds a copy of every CREATE SECRET
  // option, including the key.
  secret.AddRedactedKey("refresh_info");
}

//! This sets up the base S3 Type secret: its scope, and the keys every AWS
//! secret has redacted
static void ConstructBaseS3Secret(const vector<string> &prefix_paths_p,
                                  Secret &secret) {
  secret.ClearScopes();
  for (auto &prefix : prefix_paths_p) {
    secret.AddScope(prefix);
  }
  secret.AddRedactedKey("secret");
  secret.AddRedactedKey("session_token");
}

static bool TryLoadProfileFromFile(const Aws::String &file_path,
                                   const bool use_profile_prefix,
                                   const std::string &profile_name,
                                   Aws::Config::Profile &out_profile) {
  Aws::Config::AWSConfigFileProfileConfigLoader loader(file_path,
                                                       use_profile_prefix);
  if (!loader.Load()) {
    return false;
  }
  const auto &profiles = loader.GetProfiles();
  auto entry = profiles.find(profile_name);
  if (entry == profiles.end()) {
    return false;
  }
  out_profile = entry->second;
  return true;
}

Aws::Config::Profile GetAwsProfile(const std::string &profile_name,
                                   const bool require_profile) {
  EnsureAwsSdkInitialized(); // the SDK config loader needs its runtime
  // A profile can live in the config file (AWS_CONFIG_FILE, default
  // ~/.aws/config), the shared credentials file (AWS_SHARED_CREDENTIALS_FILE,
  // default ~/.aws/credentials), or both — the credentials-file-only layout is
  // what the CLI/boto3 write by default. The SDK's own providers consult both,
  // so validation must too; on conflict the config file wins, except for the
  // access keys themselves, where a non-empty credentials-file entry is
  // authoritative (it is the file the SDK's
  // ProfileConfigFileAWSCredentialsProvider actually reads keys from).
  auto config_file_path = Aws::Auth::GetConfigProfileFilename();
  auto credentials_file_path = Aws::Auth::
      ProfileConfigFileAWSCredentialsProvider::GetCredentialsProfileFilename();

  Aws::Config::Profile config_profile;
  Aws::Config::Profile credentials_profile;
  bool in_config = TryLoadProfileFromFile(config_file_path, true, profile_name,
                                          config_profile);
  bool in_credentials = TryLoadProfileFromFile(
      credentials_file_path, false, profile_name, credentials_profile);

  if (in_config && in_credentials) {
    auto merged = config_profile;
    if (!credentials_profile.GetCredentials().IsEmpty()) {
      merged.SetCredentials(credentials_profile.GetCredentials());
    }
    if (merged.GetRegion().empty()) {
      merged.SetRegion(credentials_profile.GetRegion());
    }
    if (merged.GetRoleArn().empty()) {
      merged.SetRoleArn(credentials_profile.GetRoleArn());
    }
    if (merged.GetExternalId().empty()) {
      merged.SetExternalId(credentials_profile.GetExternalId());
    }
    if (merged.GetSourceProfile().empty()) {
      merged.SetSourceProfile(credentials_profile.GetSourceProfile());
    }
    if (merged.GetCredentialProcess().empty()) {
      merged.SetCredentialProcess(credentials_profile.GetCredentialProcess());
    }
    return merged;
  }
  if (in_config) {
    return config_profile;
  }
  if (in_credentials) {
    return credentials_profile;
  }
  if (require_profile) {
    throw InvalidConfigurationException(
        Format("Secret Validation Failure: no profile '%s' found in config "
               "file %s or credentials file %s",
               profile_name, string(config_file_path.c_str()),
               string(credentials_file_path.c_str())));
  }
  return Aws::Config::Profile(); // empty profile
}

//! An environment variable as the engine reads it, "" when unset
static string GetEnv(const Context &context, const char *name) {
  auto value = context.GetEnvironmentVariable(name);
  return value ? *value : string();
}

//! Whether the container runtime (ECS, EKS Pod Identity) advertises a container
//! credentials endpoint
static bool ContainerCredentialsEndpointSet(const Context &context) {
  using Aws::Auth::GeneralHTTPCredentialsProvider;
  auto relative_uri = GetEnv(
      context,
      GeneralHTTPCredentialsProvider::AWS_CONTAINER_CREDENTIALS_RELATIVE_URI);
  auto full_uri = GetEnv(
      context,
      GeneralHTTPCredentialsProvider::AWS_CONTAINER_CREDENTIALS_FULL_URI);
  return !relative_uri.empty() || !full_uri.empty();
}

//! Generate a custom credential provider chain for authentication
class DuckDBCustomAWSCredentialsProviderChain
    : public Aws::Auth::AWSCredentialsProviderChain {
public:
  explicit DuckDBCustomAWSCredentialsProviderChain(
      const Context &context, const string &credential_chain,
      const bool require_credentials, const string &profile = "",
      const string &assume_role_arn = "", const string &external_id = "",
      const string &web_identity_token_file = "",
      const string &session_name = "") {
    EnsureAwsSdkInitialized();
    auto chain_list = Split(credential_chain, ';');

    for (const auto &item : chain_list) {
      // could not find the profile in the name
      if (item == "sts") {
        // STS chain in Create Secret statement.
        Aws::Config::Profile aws_profile;
        if (assume_role_arn.empty()) {
          throw InvalidConfigurationException(
              "Chain value 'STS' is only supported with an ASSUME_ROLE_ARN "
              "value. If the selected profile uses STS, add \"CHAIN "
              "'config'\"");
        }
        aws_profile.SetName(profile);
        aws_profile.SetRoleArn(assume_role_arn);
        aws_profile.SetExternalId(external_id);
        AddSTSProvider(aws_profile);
      } else if (item == "sso") {
        // The SSO portal HTTPS call needs the detected CA path and app id too
        auto sso_config = Aws::MakeShared<Aws::Client::ClientConfiguration>(
            "DuckDBAwsSSO", BuildClientConfigWithCa());
        if (profile.empty()) {
          AddProvider(std::make_shared<Aws::Auth::SSOCredentialsProvider>(
              Aws::String(), sso_config));
        } else {
          AddProvider(std::make_shared<Aws::Auth::SSOCredentialsProvider>(
              profile.c_str(), sso_config));
        }
      } else if (item == "env") {
        AddProvider(
            std::make_shared<Aws::Auth::EnvironmentAWSCredentialsProvider>());
      } else if (item == "instance") {
        if constexpr (AWS_DISABLE_IMDS) {
          // EC2 metadata is unavailable in browsers and the request would block
          // the DuckDB worker.
          throw InvalidConfigurationException(
              "Chain value 'instance' is not available under WebAssembly: the "
              "EC2 "
              "instance metadata service cannot be reached from a browser");
        } else {
          /* Credentials provider implementation that loads credentials from the
           * Amazon EC2 Instance Metadata Service. */
          AddProvider(std::make_shared<
                      Aws::Auth::InstanceProfileCredentialsProvider>());
        }
      } else if (item == "container") {
        // Container credentials (ECS task role, EKS Pod Identity), built like
        // the SDK's default chain.
        // https://docs.aws.amazon.com/sdkref/latest/guide/feature-container-credentials.html
        // Skipped in a longer chain when no endpoint is set (#230); on its own
        // it fails below (#175).
        if (!ContainerCredentialsEndpointSet(context) &&
            chain_list.size() > 1) {
          continue;
        }
        using Aws::Auth::GeneralHTTPCredentialsProvider;
        auto container_provider =
            std::make_shared<GeneralHTTPCredentialsProvider>(
                GetEnv(context, GeneralHTTPCredentialsProvider::
                                    AWS_CONTAINER_CREDENTIALS_RELATIVE_URI),
                GetEnv(context, GeneralHTTPCredentialsProvider::
                                    AWS_CONTAINER_CREDENTIALS_FULL_URI),
                GetEnv(context, GeneralHTTPCredentialsProvider::
                                    AWS_CONTAINER_AUTHORIZATION_TOKEN),
                GetEnv(context, GeneralHTTPCredentialsProvider::
                                    AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE));
        if (!container_provider->IsValid()) {
          throw InvalidConfigurationException(
              "Chain value 'container' requires container credentials to be "
              "available: "
              "AWS_CONTAINER_CREDENTIALS_RELATIVE_URI or "
              "AWS_CONTAINER_CREDENTIALS_FULL_URI must be set in "
              "the environment (ECS and EKS Pod Identity set these "
              "automatically)");
        }
        AddProvider(std::move(container_provider));
      } else if (item == "web_identity") {
        Aws::Client::ClientConfiguration::CredentialProviderConfiguration
            config;
        if (!assume_role_arn.empty()) {
          config.stsCredentialsProviderConfig.roleArn = assume_role_arn;
        }
        if (!web_identity_token_file.empty()) {
          config.stsCredentialsProviderConfig.tokenFilePath =
              web_identity_token_file;
        }
        if (!session_name.empty()) {
          config.stsCredentialsProviderConfig.sessionName = session_name;
        }
        AddProvider(std::make_shared<
                    Aws::Auth::STSAssumeRoleWebIdentityCredentialsProvider>(
            config));
      } else if (item == "process") {
        if (profile.empty()) {
          AddProvider(
              std::make_shared<Aws::Auth::ProcessCredentialsProvider>());
        } else {
          AddProvider(std::make_shared<Aws::Auth::ProcessCredentialsProvider>(
              profile.c_str()));
        }
      } else if (item == "config") {
        if (profile.empty()) {
          AddProvider(std::make_shared<
                      Aws::Auth::ProfileConfigFileAWSCredentialsProvider>());
        } else {
          AddConfigProvider(require_credentials, profile, assume_role_arn,
                            external_id);
        }
      } else {
        throw InvalidInputException(
            Format("Unknown provider found while parsing AWS credential chain "
                   "string: '%s'",
                   item));
      }
    }
  }

  void AddConfigProvider(const bool require_credentials,
                         const string &profile_name,
                         const string &assume_role_arn,
                         const string &external_id) {
    auto profile = GetAwsProfile(profile_name, require_credentials);
    if (!profile.GetRoleArn().empty() && !assume_role_arn.empty()) {
      throw InvalidInputException(Format(
          "Ambiguous role arn. Role_arn '%s' defined in profile '%s'. Role_arn "
          "'%s' defined in secret statement",
          string(profile.GetRoleArn().c_str()), profile_name, assume_role_arn));
    }
    if (!profile.GetExternalId().empty() && !external_id.empty()) {
      throw InvalidInputException(Format(
          "Ambiguous external id. external_id '%s' defined in profile '%s'. "
          "external_id '%s' "
          "defined in secret statement",
          string(profile.GetExternalId().c_str()), profile_name, external_id));
    }
    if (profile.GetRoleArn().empty() && !assume_role_arn.empty()) {
      profile.SetRoleArn(assume_role_arn);
    }
    if (profile.GetExternalId().empty() && !external_id.empty()) {
      profile.SetExternalId(external_id);
    }
    if (!profile.GetRoleArn().empty()) {
      AddSTSProvider(profile);
    } else {
      AddProvider(
          std::make_shared<Aws::Auth::ProfileConfigFileAWSCredentialsProvider>(
              profile_name.c_str()));
    }
  }

  void AddSTSProvider(const Aws::Config::Profile &profile) {
    string assume_role_arn = profile.GetRoleArn();
    string external_id = profile.GetExternalId();
    Aws::Client::ClientConfiguration clientConfig = BuildClientConfigWithCa();
    auto sts_client = std::make_shared<Aws::STS::STSClient>(clientConfig);
    if (!external_id.empty()) {
      AddProvider(std::make_shared<Aws::Auth::STSAssumeRoleCredentialsProvider>(
          assume_role_arn, Aws::String(), external_id,
          Aws::Auth::DEFAULT_CREDS_LOAD_FREQ_SECONDS, sts_client));
    } else {
      AddProvider(std::make_shared<Aws::Auth::STSAssumeRoleCredentialsProvider>(
          assume_role_arn, Aws::String(), Aws::String(),
          Aws::Auth::DEFAULT_CREDS_LOAD_FREQ_SECONDS, sts_client));
    }
  }
};

static std::shared_ptr<Aws::Auth::AWSCredentialsProvider>
BuildDefaultAwsCredentialsProvider(const Context &context) {
  EnsureAwsSdkInitialized();
  if constexpr (AWS_DISABLE_IMDS) {
    return Aws::MakeShared<DuckDBCustomAWSCredentialsProviderChain>(
        "DuckDBAwsDefault", context, "env;config", false);
  } else {
    return Aws::MakeShared<Aws::Auth::DefaultAWSCredentialsProviderChain>(
        "DuckDBAwsDefault");
  }
}

static string ConstructErrorMessage(string chain, string profile,
                                    string assume_role, string external_id,
                                    string web_identity_token_file,
                                    string session_name) {
  string verb = "create";
  // these chains "generate" new aws keys. See their documentation in the header
  // file
  // https://github.com/aws/aws-sdk-cpp/blob/main/src/aws-cpp-sdk-core/include/aws/core/auth/AWSCredentialsProvider.h
  // if a roll is assumed, secrets are also "generated"
  if (chain == "sts" || chain == "sso" || chain == "instance" ||
      chain == "container" || chain == "process" || chain == "web_identity" ||
      !assume_role.empty()) {
    verb = "generate";
  }
  string prefix = Format(
      "Secret Validation Failure: during `%s` using the following:\n", verb);
  prefix =
      profile.empty() ? prefix : prefix + Format("Profile: '%s'\n", profile);
  prefix = chain.empty() ? prefix
                         : prefix + Format("Credential Chain: '%s'\n", chain);
  prefix = assume_role.empty()
               ? prefix
               : prefix + Format("Role-arn: '%s'\n", assume_role);
  prefix = external_id.empty()
               ? prefix
               : prefix + Format("External-id: '%s'\n", external_id);
  prefix = web_identity_token_file.empty()
               ? prefix
               : prefix + Format("Web Identity Token File: '%s'\n",
                                 web_identity_token_file);
  prefix = session_name.empty()
               ? prefix
               : prefix + Format("Session Name: '%s'\n", session_name);
  return prefix;
}

static void CreateRDSSecretWithProvider(
    Factory &factory,
    std::shared_ptr<DuckDBCustomAWSCredentialsProviderChain> &provider,
    const AwsSecretInput &input, const string &region, Secret &result) {
  string user = input.GetString("rds_user");
  string host = input.GetString("rds_host");
  string port = input.GetString("rds_port");
  if (user.empty() || host.empty() || port.empty() || region.empty()) {
    throw InvalidInputException(
        "Invalid RDS secret parameters, 'RDS_USER', 'RDS_HOST', 'RDS_PORT' and "
        "'REGION' options must be specified");
  }

  ConstructBaseS3Secret({}, result);

  string template_secret_name = input.GetString("rds_template_secret_name");

  // When user creates a SECRET of type "rds", resulting secret is a "template"
  // that is used by duckdb-postgres to generate actual token. To effectively
  // call 'CreateAWSSecretFromCredentialChain' duckdb-postgres recreated the
  // secret with 'rds_template_secret_name' specified and reads its
  // 'secret_token' field. To allow it to do so, we put all the input fields
  // into the resulting "template" secret.
  // TODO: RDS token refresh mechanics should be improved
  bool generate_secret_token = !template_secret_name.empty();

  if (!generate_secret_token) {
    for (auto &en : input.options) {
      result.SetValue(en.first, CopyValue(factory, en.second));
    }
    return;
  }

  // "rds_template_secret_name" was specified when creting the secret,
  // so we are generating and returning actual token in "session_token" field
  int32_t port_num = Rds::ParsePort(port);
  string token = Rds::GenerateAuthToken(provider, host, port_num, region, user);

  // We do not throwing here if the resulting token was generated incorrectly,
  // instead the consumer must do appropriate checks and report the error
  // without including the whole input `CREATE SECRET` query into the error
  // message.
  result.SetValue("session_token", VarcharValue(factory, token));
}

static int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

//! This is the actual callback function
void FillAWSSecretFromCredentialChain(Context &context,
                                      const AwsSecretInput &input,
                                      Secret &result) {
  // the credential providers read files and make requests through the AWS SDK,
  // outside of the file systems of DuckDB
  if (!IsEnabledExternalAccess(context)) {
    throw PermissionException(
        "The credential_chain provider cannot be used when external access is "
        "disabled (enable_external_access)");
  }
  auto &factory = context.GetFactory();
  AwsInstanceBinding aws_binding(context.GetInstanceRef());
  Aws::Auth::AWSCredentials credentials;

  string profile = input.GetString("profile");
  if (profile.empty()) {
    // The SDK providers taking an explicit profile name store it verbatim, so
    // an empty string would select the literal profile "". Resolve the name
    // here the way the SDK's no-arg constructors do: AWS_PROFILE, then
    // AWS_DEFAULT_PROFILE, then "default" (#177).
    profile = Aws::Auth::GetConfigProfileName().c_str();
  }
  context.Log(LogLevel::LOG_DEBUG,
              Format("aws.CredentialChain: using profile '%s'", profile));
  string assume_role = input.GetString("assume_role_arn");
  string external_id = input.GetString("external_id");
  string chain = input.GetString("chain");
  string web_identity_token_file = input.GetString("web_identity_token_file");
  string session_name = input.GetString("session_name");
  string validation = Lower(input.GetString("validation"));

  if (!assume_role.empty() && chain.empty()) {
    throw InvalidConfigurationException(
        "Must pass CHAIN value when passing ASSUME_ROLE_ARN");
  }

  bool require_credentials = true; // aka default != "none"
  if (!validation.empty()) {
    if (!IsValidationOption(validation)) {
      throw InvalidInputException(
          Format("Unknown AWS validation mode: `%s`", validation));
    }
    if (validation == "none") {
      require_credentials = false;
    }
  }

  // Log the container-credentials configuration when the chain includes
  // 'container': the AWS_CONTAINER_* values decide whether the provider is
  // usable, and failures otherwise leave no trace of what the environment
  // contained. The auth token value itself is never logged.
  for (const auto &item : Split(chain, ';')) {
    if (item == "container") {
      using Aws::Auth::GeneralHTTPCredentialsProvider;
      context.Log(
          LogLevel::LOG_DEBUG,
          Format("aws.CredentialChain: container credentials config: "
                 "relative_uri='%s', full_uri='%s', "
                 "auth_token_file='%s', auth_token %s",
                 GetEnv(context, GeneralHTTPCredentialsProvider::
                                     AWS_CONTAINER_CREDENTIALS_RELATIVE_URI),
                 GetEnv(context, GeneralHTTPCredentialsProvider::
                                     AWS_CONTAINER_CREDENTIALS_FULL_URI),
                 GetEnv(context, GeneralHTTPCredentialsProvider::
                                     AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE),
                 GetEnv(context, GeneralHTTPCredentialsProvider::
                                     AWS_CONTAINER_AUTHORIZATION_TOKEN)
                         .empty()
                     ? "unset"
                     : "set"));
      if (!ContainerCredentialsEndpointSet(context) &&
          Split(chain, ';').size() > 1) {
        context.Log(LogLevel::LOG_DEBUG,
                    Format("aws.CredentialChain: no container credentials "
                           "endpoint set, skipping 'container' "
                           "in chain '%s'",
                           chain));
      }
      break;
    }
  }

  // Region MUST be set according to the SDK
  // https://docs.aws.amazon.com/sdkref/latest/guide/feature-region.html
  string region = ResolveAwsRegion(context, input.GetString("region"), profile);

  if (input.type == "rds") {
    if (chain.empty()) {
      throw InvalidConfigurationException(
          "Invalid RDS secret parameters, 'CHAIN' option must be specified");
    }
    auto provider = Aws::MakeShared<DuckDBCustomAWSCredentialsProviderChain>(
        "rds", context, chain, require_credentials, profile, assume_role,
        external_id, web_identity_token_file, session_name);
    CreateRDSSecretWithProvider(factory, provider, input, region, result);
    return;
  }

  if (region.empty()) {
    context.Log(LogLevel::LOG_WARNING,
                "Set region explicitly using REGION 'us-east-1' in your CREATE "
                "SECRET statement, adding a region "
                "to your profile in ~/.aws/config or configure the AWS_REGION "
                "or AWS_DEFAULT_REGION environment "
                "variables.");
  }

  if (!chain.empty()) {
    DuckDBCustomAWSCredentialsProviderChain provider(
        context, chain, require_credentials, profile, assume_role, external_id,
        web_identity_token_file, session_name);
    credentials = provider.GetAWSCredentials();
  } else {
    if (input.Find("profile")) {
      EnsureAwsSdkInitialized();
      Aws::Auth::ProfileConfigFileAWSCredentialsProvider provider(
          profile.c_str());
      credentials = provider.GetAWSCredentials();
    } else {
      credentials =
          BuildDefaultAwsCredentialsProvider(context)->GetAWSCredentials();
    }
  }

  if (credentials.IsEmpty() && chain.empty()) {
    // handle case where requested profile uses STS, but no chain was declared.
    // In this case, The aws-spp-sdk will not pick up credentials via sts.
    // Unclear why. Instead we need to find the profile and grab the
    // arn&external_id using "config" chain. Then we create the credentials
    // using an sts provider. This (should) be the default behavior of the SDK
    // see
    // https://docs.aws.amazon.com/sdk-for-cpp/v1/developer-guide/credproviders.html
    chain = "config";
    DuckDBCustomAWSCredentialsProviderChain provider(
        context, chain, require_credentials, profile, assume_role, external_id);
    credentials = provider.GetAWSCredentials();
  }

  if (credentials.IsEmpty() && require_credentials) {
    throw InvalidConfigurationException(
        ConstructErrorMessage(chain, profile, assume_role, external_id,
                              web_identity_token_file, session_name));
  }

  auto scope = input.scope;
  if (scope.empty()) {
    if (input.type == "s3") {
      scope.push_back("s3://");
      scope.push_back("s3n://");
      scope.push_back("s3a://");
    } else if (input.type == "r2") {
      scope.push_back("r2://");
    } else if (input.type == "gcs") {
      scope.push_back("gcs://");
      scope.push_back("gs://");
    } else if (input.type == "aws") {
      scope.push_back("");
    } else {
      throw InternalException(Format(
          "Unknown secret type found in aws extension: '%s'", input.type));
    }
  }

  ConstructBaseS3Secret(scope, result);

  if (!region.empty()) {
    result.SetValue("region", VarcharValue(factory, region));
  }

  // REFRESH defaults to auto: a credential_chain secret can always re-run its
  // chain, and most chains (instance/container/process/sts/...) hand out
  // temporary credentials that expire within hours. An explicit REFRESH 'none'
  // (or 'false') opts out.
  string refresh_param = input.GetString("refresh");
  string refresh = Lower(refresh_param);
  bool refresh_enabled;
  if (refresh.empty() || refresh == "auto" || refresh == "true" ||
      refresh == "on" || refresh == "1") {
    refresh_enabled = true;
  } else if (refresh == "none" || refresh == "false" || refresh == "off" ||
             refresh == "0") {
    refresh_enabled = false;
  } else {
    throw InvalidInputException(
        Format("Unknown REFRESH value '%s' for a credential_chain secret: "
               "expected 'auto' "
               "('true'/'on'/'1') or 'none' ('false'/'off'/'0')",
               refresh_param));
  }

  if (refresh_enabled) {
    vector<std::pair<string, Value>> struct_fields;
    for (const auto &named_param : input.options) {
      struct_fields.emplace_back(Lower(named_param.first),
                                 CopyValue(factory, named_param.second));
    }
    result.SetValue("refresh_info",
                    Value::CreateStruct(factory, struct_fields));
  }

  if (!credentials.IsExpiredOrEmpty()) {
    result.SetValue(
        "key_id",
        VarcharValue(factory, credentials.GetAWSAccessKeyId().c_str()));
    result.SetValue(
        "secret", VarcharValue(factory, credentials.GetAWSSecretKey().c_str()));
    result.SetValue(
        "session_token",
        VarcharValue(factory, credentials.GetSessionToken().c_str()));

    // Store credential expiration as epoch milliseconds so consumers (e.g.,
    // duckdb-iceberg) can refresh proactively at ~80% TTL instead of guessing
    // with a fixed timer.
    int64_t now_epoch_ms = NowEpochMs();
    int64_t fallback_epoch_ms =
        now_epoch_ms + (Aws::Auth::DEFAULT_CREDS_LOAD_FREQ_SECONDS * 1000LL);
    // AWSCredentials defaults m_expiration to time_point::max ("never
    // expires"), so a provider that never sets an expiry reports a sentinel in
    // year 294247, not a real one. The instance chain always lands there: the
    // SDK's IMDS loader drops the Expiration field even though instance role
    // credentials expire (~6h). DateTime() (the epoch) is equally not a real
    // expiry, and the CRT bridge converts "no expiry" (UINT64_MAX seconds) into
    // yet another far-future value. Rather than enumerate the sentinels, a real
    // expiry is one in the sane future: past now (an already-expired one is no
    // basis for proactive refresh) and within ten years (no credential source
    // issues longer-lived temporary credentials).
    auto expiration = credentials.GetExpiration();
    auto expiration_ms = expiration.Millis();
    const int64_t ten_years_ms = 10LL * 365 * 24 * 60 * 60 * 1000;
    bool real_expiration = expiration_ms > now_epoch_ms &&
                           expiration_ms - now_epoch_ms < ten_years_ms;
    if (chain == "sts") {
      // For the STS chain we cannot read the real expiration from
      // `credentials.GetExpiration()`: the SDK's
      // STSAssumeRoleCredentialsProvider builds the returned AWSCredentials
      // with the 3-arg constructor, which leaves m_expiration at its default
      // sentinel (time_point::max, i.e. year 294247). The true expiry is kept
      // private in the provider's m_expiry and is never exposed. Since we
      // always request STS credentials with a duration of
      // DEFAULT_CREDS_LOAD_FREQ_SECONDS, compute the expiration from now() +
      // that duration.
      result.SetValue("expiration_epoch_ms",
                      BigIntValue(factory, fallback_epoch_ms));
    } else if (real_expiration) {
      result.SetValue("expiration_epoch_ms",
                      BigIntValue(factory, expiration_ms));
    } else {
      result.SetValue("expiration_epoch_ms",
                      BigIntValue(factory, fallback_epoch_ms));
    }
  }

  // S3 requests are made by httpfs, not an SDK S3 client, so resolve configured
  // endpoints explicitly. Keep the complete URL for httpfs (scheme, port and
  // base path), and apply SQL options afterwards so explicit ENDPOINT values
  // win.
  if (input.type == "s3") {
    EnsureAwsSdkInitialized(); // the SDK config loader needs its runtime
    auto endpoint =
        Aws::Config::EndpointResolver::EndpointSource("s3", profile.c_str());
    if (!endpoint.empty()) {
      result.SetValue("endpoint",
                      VarcharValue(factory, string(endpoint.c_str())));
    }
  }

  ParseCoreS3Config(factory, input, result);
  ParseServerSideEncryptionConfig(factory, input, result);

  // Set endpoint defaults TODO: move to consumer side of secret
  auto endpoint = GetSecretString(result, "endpoint");
  if (endpoint.empty()) {
    if (input.type == "s3") {
      result.SetValue("endpoint", VarcharValue(factory, "s3.amazonaws.com"));
    } else if (input.type == "r2") {
      if (input.Find("account_id")) {
        result.SetValue("endpoint",
                        VarcharValue(factory, input.GetString("account_id") +
                                                  ".r2.cloudflarestorage.com"));
      }
    } else if (input.type == "gcs") {
      result.SetValue("endpoint",
                      VarcharValue(factory, "storage.googleapis.com"));
    } else if (input.type == "aws") {
      // this is a nop?
    } else {
      throw InternalException(Format(
          "Unknown secret type found in httpfs extension: '%s'", input.type));
    }
  }

  // Set endpoint defaults TODO: move to consumer side of secret
  auto url_style = GetSecretString(result, "url_style");
  if (url_style.empty()) {
    if (input.type == "gcs" || input.type == "r2") {
      result.SetValue("url_style", VarcharValue(factory, "path"));
    }
  }
}

//! The default scope of a secret of this type
static vector<string> DefaultScope(const string &type) {
  if (type == "s3") {
    return {"s3://", "s3n://", "s3a://"};
  }
  if (type == "r2") {
    return {"r2://"};
  }
  if (type == "gcs") {
    return {"gcs://", "gs://"};
  }
  return {""};
}

void FillAWSSecretWithoutCredentials(Secret &result,
                                     const vector<string> &scope) {
  ConstructBaseS3Secret(scope.empty() ? DefaultScope(result.GetType()) : scope,
                        result);
}

//! The CREATE SECRET options, as the providers read them
static AwsSecretInput SecretInputOf(const Secret &statement) {
  AwsSecretInput input;
  input.type = statement.GetType();
  input.provider = statement.GetProvider();
  input.scope = statement.GetScopes();
  for (auto &key : statement.GetKeys()) {
    auto value = statement.GetValue(key);
    if (value) {
      input.options.emplace_back(key, std::move(*value));
    }
  }
  return input;
}

static void
CreateAWSSecretFromCredentialChain(SecretFunction::CreateInput &input) {
  FillAWSSecretFromCredentialChain(
      input.GetContext(), SecretInputOf(input.GetInput()), input.GetOutput());
}

static void CreateAWSSecretFromNone(SecretFunction::CreateInput &input) {
  FillAWSSecretWithoutCredentials(input.GetOutput(),
                                  input.GetInput().GetScopes());
}

std::shared_ptr<Aws::Auth::AWSCredentialsProvider> BuildAwsCredentialsProvider(
    const Context &context, const std::string &chain, bool require_credentials,
    const std::string &profile, const std::string &assume_role_arn,
    const std::string &external_id, const std::string &web_identity_token_file,
    const std::string &session_name) {
  if (chain.empty()) {
    if (!profile.empty()) {
      EnsureAwsSdkInitialized();
      return Aws::MakeShared<
          Aws::Auth::ProfileConfigFileAWSCredentialsProvider>(
          "DuckDBAwsProfile", profile.c_str());
    }
    return BuildDefaultAwsCredentialsProvider(context);
  }
  return Aws::MakeShared<DuckDBCustomAWSCredentialsProviderChain>(
      "DuckDBCustomChain", context, chain, require_credentials, profile,
      assume_role_arn, external_id, web_identity_token_file, session_name);
}

void CreateAwsSecretFunctions::InitializeCurlCertificates(Context &context) {
  // The CA path is process state, read whenever a client is configured. LOAD
  // can run for several databases at the same time (duckdb/duckdb#28518), so it
  // is detected exactly once and never written again.
  static std::once_flag detected;
  std::call_once(detected, [] {
    for (auto ca_file : CERT_FILE_LOCATIONS) {
      struct stat buf;
      if (stat(ca_file, &buf) == 0) {
        SELECTED_CURL_CERT_PATH = ca_file;
        return;
      }
    }
  });
  if (!SELECTED_CURL_CERT_PATH.empty()) {
    context.Log(LogLevel::LOG_DEBUG,
                Format("aws.CaCertificateDetection: CA path: %s",
                       SELECTED_CURL_CERT_PATH));
  }
}

void CreateAwsSecretFunctions::Register(Extension &extension,
                                        Factory &factory) {
  // The s3/r2/gcs/aws secret types are registered by httpfs, and rds by the
  // postgres extension. Redshift has no secret type of its own: `ATTACH (TYPE
  // redshift)` reads an 'aws' or 's3' secret, since all it needs is an AWS
  // identity. See redshift_storage.cpp.
  vector<string> types = {"s3", "r2", "gcs", "aws", "rds"};
  auto varchar = factory.ParseType("VARCHAR");
  auto boolean = factory.ParseType("BOOLEAN");

  for (const auto &type : types) {
    // Register the credential_chain secret provider
    auto cred_chain_function = SecretFunction::Create(factory);
    cred_chain_function.SetType(type).SetProvider("credential_chain");
    cred_chain_function.SetCreateCallback(CreateAWSSecretFromCredentialChain);

    // Params for adding / overriding settings to the automatically fetched ones
    cred_chain_function.AddNamedParameter("key_id", varchar);
    cred_chain_function.AddNamedParameter("secret", varchar);
    cred_chain_function.AddNamedParameter("region", varchar);
    cred_chain_function.AddNamedParameter("session_token", varchar);
    cred_chain_function.AddNamedParameter("endpoint", varchar);
    cred_chain_function.AddNamedParameter("url_style", varchar);
    cred_chain_function.AddNamedParameter("use_ssl", boolean);
    cred_chain_function.AddNamedParameter("url_compatibility_mode", boolean);
    // Same as REQUESTER_PAYS on the httpfs `config` provider: httpfs reads it
    // from the secret when signing
    cred_chain_function.AddNamedParameter("requester_pays", boolean);

    cred_chain_function.AddNamedParameter("assume_role_arn", varchar);
    cred_chain_function.AddNamedParameter("external_id", varchar);
    cred_chain_function.AddNamedParameter("web_identity_token_file", varchar);
    cred_chain_function.AddNamedParameter("session_name", varchar);

    cred_chain_function.AddNamedParameter("http_proxy", varchar);
    cred_chain_function.AddNamedParameter("http_proxy_username", varchar);
    cred_chain_function.AddNamedParameter("http_proxy_password", varchar);

    cred_chain_function.AddNamedParameter("refresh", varchar);

    // Server-side encryption, registered for the same types as on the httpfs
    // `config` provider
    if (type != "rds") {
      cred_chain_function.AddNamedParameter("kms_key_id", varchar);
    }
    if (type == "s3") {
      cred_chain_function.AddNamedParameter("sse_c_key", varchar);
    }

    if (type == "r2") {
      cred_chain_function.AddNamedParameter("account_id", varchar);
    }

    if (type == "rds") {
      cred_chain_function.AddNamedParameter("rds_user", varchar);
      cred_chain_function.AddNamedParameter("rds_host", varchar);
      cred_chain_function.AddNamedParameter("rds_port", varchar);
      cred_chain_function.AddNamedParameter("rds_template_secret_name",
                                            varchar);
    }

    // Param for configuring the chain that is used
    cred_chain_function.AddNamedParameter("chain", varchar);

    // Params for configuring the credential loading
    cred_chain_function.AddNamedParameter("profile", varchar);
    cred_chain_function.AddNamedParameter("validation", varchar);

    extension.Register(cred_chain_function);

    if (type != "rds") {
      // requests matched by a secret without credentials are sent unsigned,
      // which overrides the default secret
      auto none_function = SecretFunction::Create(factory);
      none_function.SetType(type).SetProvider("none");
      none_function.SetCreateCallback(CreateAWSSecretFromNone);
      extension.Register(none_function);
    }
  }
}

} // namespace duckdb_aws
