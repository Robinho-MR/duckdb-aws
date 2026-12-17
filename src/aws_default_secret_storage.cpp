#include "aws_default_secret_storage.hpp"
#include "aws_secret.hpp"
#include "utils/utils.hpp"

#include <chrono>
#include <mutex>

namespace duckdb_aws {

static constexpr const char *DEFAULT_CREDENTIALS_SETTING =
    "aws_default_credentials";
//! Testing only: treats the resolved default credentials as expired, so the
//! next lookup resolves the chain again. Credentials expire after minutes to
//! hours, which a test cannot wait for.
static constexpr const char *DEBUG_EXPIRED_SETTING =
    "debug_aws_default_credentials_expired";

//! A secret of the storage, holding no credentials yet: the type's default
//! scope
static Secret SecretWithoutCredentials(Factory &factory, const string &type,
                                       const string &name,
                                       const string &provider) {
  auto secret = Secret::Create(factory);
  secret.SetType(type);
  secret.SetProvider(provider);
  secret.SetName(name);
  secret.SetStorage(AwsDefaultSecretStorage::STORAGE_NAME);
  secret.SetPersistType("TEMPORARY");
  FillAWSSecretWithoutCredentials(secret, {});
  return secret;
}

//! One of the two default secrets, holding the identity the chain resolved to:
//! the type decides the scope. It keeps the identity and the region only, the
//! endpoint and URL style keep coming from the settings. It also keeps the
//! refresh_info, which is what a consumer replays to rebuild the secret on an
//! expired-token error.
static Secret ViewOfIdentity(Factory &factory, const Secret &identity,
                             const string &type, const string &name) {
  auto secret =
      SecretWithoutCredentials(factory, type, name, identity.GetProvider());
  for (auto &key : identity.GetKeys()) {
    if (identity.IsKeyRedacted(key)) {
      secret.AddRedactedKey(key);
    }
    if (key == "endpoint" || key == "url_style") {
      continue;
    }
    auto value = identity.GetValue(key);
    if (value) {
      secret.SetValue(key, *value);
    }
  }
  return secret;
}

//! The state of the storage, shared by every context of the database
struct DefaultSecretState {
  explicit DefaultSecretState(Factory &factory)
      : s3_secret(SecretWithoutCredentials(
            factory, "s3", AwsDefaultSecretStorage::S3_SECRET_NAME, "lazy")),
        aws_secret(SecretWithoutCredentials(
            factory, "aws", AwsDefaultSecretStorage::AWS_SECRET_NAME, "lazy")) {
  }

  std::mutex lock;
  bool resolved = false;
  bool dropped = false;
  Secret s3_secret;
  Secret aws_secret;

  //! Sets both secrets from the identity the chain resolved to, or that a
  //! consumer refreshed: a secret of either type
  void SetSecrets(Factory &factory, const Secret &identity) {
    s3_secret = ViewOfIdentity(factory, identity, "s3",
                               AwsDefaultSecretStorage::S3_SECRET_NAME);
    aws_secret = ViewOfIdentity(factory, identity, "aws",
                                AwsDefaultSecretStorage::AWS_SECRET_NAME);
  }

  const Secret *SecretOfType(std::string_view type) const {
    if (dropped) {
      return nullptr;
    }
    if (type == "s3") {
      return &s3_secret;
    }
    if (type == "aws") {
      return &aws_secret;
    }
    return nullptr;
  }
};

static bool DefaultCredentialsEnabled(const Context &context) {
  if (!BooleanSetting(context, DEFAULT_CREDENTIALS_SETTING, true)) {
    return false;
  }
  // the credential chain reads files and the environment outside of the file
  // systems of DuckDB
  return IsEnabledExternalAccess(context);
}

//! Whether S3 is configured through the httpfs settings, which a default S3
//! secret would override
static bool S3ConfiguredBySettings(const Context &context) {
  for (auto name : {"s3_access_key_id", "s3_secret_access_key",
                    "s3_session_token", "s3_endpoint"}) {
    auto value = TryGetSetting(context, name);
    if (value && !value->IsNull() && !value->ToText().empty()) {
      return true;
    }
  }
  return false;
}

//! Whether the credentials the chain resolved to are past the expiry it
//! recorded (see expiration_epoch_ms in FillAWSSecretFromCredentialChain: the
//! expiry temporary credentials report, or DEFAULT_CREDS_LOAD_FREQ_SECONDS from
//! now for credentials that report none, such as the keys in a profile file). A
//! minute of margin, so a call that starts just before the deadline does not
//! fail with them mid-flight. Without credentials there is no expiry.
static bool CredentialsExpired(const Secret &secret) {
  auto expiration = secret.GetValue("expiration_epoch_ms");
  if (!expiration || expiration->IsNull()) {
    return false;
  }
  auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
  return expiration->Get<int64_t>() <= now_ms + 60 * 1000;
}

//! Resolves the credential chain once; afterwards the result is used until it
//! is refreshed or dropped
static void Resolve(DefaultSecretState &state, Context &context,
                    Factory &factory) {
  state.resolved = true;
  AwsSecretInput input;
  input.type = "s3";
  input.provider = "credential_chain";
  input.options.emplace_back("validation", VarcharValue(factory, "none"));
  input.options.emplace_back("refresh", VarcharValue(factory, "auto"));
  try {
    auto result = Secret::Create(factory);
    result.SetType("s3");
    result.SetProvider("credential_chain");
    result.SetName(AwsDefaultSecretStorage::S3_SECRET_NAME);
    FillAWSSecretFromCredentialChain(context, input, result);
    auto key_id = result.GetValue("key_id");
    if (key_id && !key_id->IsNull()) {
      state.SetSecrets(factory, result);
      return;
    }
    context.Log(LogLevel::LOG_DEBUG, "aws.DefaultCredentials: the default "
                                     "credential chain found no credentials");
  } catch (std::exception &ex) {
    context.Log(LogLevel::LOG_DEBUG,
                Format("aws.DefaultCredentials: resolving the default "
                       "credential chain failed: %s",
                       RawMessage(ex)));
  }
  // no credentials: requests stay unsigned, as without the default secrets
  state.SetSecrets(
      factory, SecretWithoutCredentials(factory, "s3",
                                        AwsDefaultSecretStorage::S3_SECRET_NAME,
                                        "none"));
}

//! Resolves the chain on the first lookup, and again when the credentials it
//! found have expired
static void EnsureResolved(DefaultSecretState &state, Context &context,
                           Factory &factory) {
  if (!state.resolved) {
    Resolve(state, context, factory);
    return;
  }
  // Temporary credentials expire; the chain is where fresh ones come from (a
  // renewed SSO login, the container or instance metadata, a rotated profile),
  // so resolve it again rather than keep failing.
  if (CredentialsExpired(state.s3_secret) ||
      BooleanSetting(context, DEBUG_EXPIRED_SETTING, false)) {
    context.Log(LogLevel::LOG_DEBUG,
                "aws.DefaultCredentials: the default credentials expired, "
                "resolving the chain again");
    Resolve(state, context, factory);
  }
}

static vector<Secret> LookupDefaultSecret(SecretStorage::Info &info,
                                          std::string_view path,
                                          std::string_view type) {
  vector<Secret> result;
  if (type != "s3" && type != "aws") {
    return result;
  }
  auto context = info.TryGetContext();
  if (!context || !DefaultCredentialsEnabled(*context)) {
    return result;
  }
  if (type == "s3" && S3ConfiguredBySettings(*context)) {
    return result;
  }
  auto &state = info.GetUserData<DefaultSecretState>();
  auto &factory = info.GetFactory();
  std::lock_guard<std::mutex> guard(state.lock);
  if (state.dropped) {
    return result;
  }
  EnsureResolved(state, *context, factory);
  result.push_back(CopySecret(factory, *state.SecretOfType(type)));
  return result;
}

static Secret StoreDefaultSecret(SecretStorage::Info &info,
                                 const Secret &secret,
                                 SecretOnConflict on_conflict) {
  // Only a refresh of one of the two secrets is stored here: a consumer that
  // gets an expired-token error replays the refresh_info of the secret it used
  // (httpfs for the S3 one; Iceberg or Glue for the AWS one) as a replacement
  // of that secret. Whichever of the two was refreshed sets both, so they stay
  // views of one identity.
  auto name = secret.GetName();
  auto type = secret.GetType();
  auto refresh_of_s3 =
      CIEquals(name, AwsDefaultSecretStorage::S3_SECRET_NAME) &&
      CIEquals(type, "s3");
  auto refresh_of_aws =
      CIEquals(name, AwsDefaultSecretStorage::AWS_SECRET_NAME) &&
      CIEquals(type, "aws");
  if ((!refresh_of_s3 && !refresh_of_aws) ||
      on_conflict != SecretOnConflict::REPLACE) {
    throw InvalidInputException(
        Format("Secrets cannot be created in the '%s' secret storage",
               AwsDefaultSecretStorage::STORAGE_NAME));
  }
  auto &state = info.GetUserData<DefaultSecretState>();
  auto &factory = info.GetFactory();
  std::lock_guard<std::mutex> guard(state.lock);
  state.resolved = true;
  state.dropped = false;
  state.SetSecrets(factory, secret);
  return CopySecret(factory,
                    refresh_of_s3 ? state.s3_secret : state.aws_secret);
}

static vector<Secret> ListDefaultSecrets(SecretStorage::Info &info) {
  vector<Secret> result;
  auto &state = info.GetUserData<DefaultSecretState>();
  auto &factory = info.GetFactory();
  std::lock_guard<std::mutex> guard(state.lock);
  if (!state.dropped) {
    result.push_back(CopySecret(factory, state.aws_secret));
    result.push_back(CopySecret(factory, state.s3_secret));
  }
  return result;
}

static bool DropDefaultSecret(SecretStorage::Info &info,
                              std::string_view name) {
  auto &state = info.GetUserData<DefaultSecretState>();
  std::lock_guard<std::mutex> guard(state.lock);
  if (state.dropped ||
      (!CIEquals(name, AwsDefaultSecretStorage::AWS_SECRET_NAME) &&
       !CIEquals(name, AwsDefaultSecretStorage::S3_SECRET_NAME))) {
    return false;
  }
  // both are views of one identity; dropped, they are not resolved again for
  // the lifetime of the database
  state.dropped = true;
  return true;
}

static std::optional<Secret> GetDefaultSecretByName(SecretStorage::Info &info,
                                                    std::string_view name) {
  auto &state = info.GetUserData<DefaultSecretState>();
  auto &factory = info.GetFactory();
  std::lock_guard<std::mutex> guard(state.lock);
  if (state.dropped) {
    return std::nullopt;
  }
  if (CIEquals(name, AwsDefaultSecretStorage::AWS_SECRET_NAME)) {
    return CopySecret(factory, state.aws_secret);
  }
  if (CIEquals(name, AwsDefaultSecretStorage::S3_SECRET_NAME)) {
    return CopySecret(factory, state.s3_secret);
  }
  return std::nullopt;
}

void AwsDefaultSecretStorage::Register(Extension &extension, Factory &factory) {
  auto boolean = factory.ParseType("BOOLEAN");

  auto default_credentials = CustomOption::Create(factory);
  default_credentials.SetName(DEFAULT_CREDENTIALS_SETTING)
      .SetDescription("Use the credentials the default AWS credential chain "
                      "finds when no secret matches")
      .SetType(boolean)
      .SetDefaultValue(BoolValue(factory, true));
  extension.Register(default_credentials);

  auto debug_expired = CustomOption::Create(factory);
  debug_expired.SetName(DEBUG_EXPIRED_SETTING)
      .SetDescription("Treat the default AWS credentials as expired, so the "
                      "next lookup resolves the "
                      "credential chain again (testing only)")
      .SetType(boolean)
      .SetDefaultValue(BoolValue(factory, false))
      .SetDefaultScope(SettingScope::SESSION)
      .SetDebug(true);
  extension.Register(debug_expired);

  auto storage = SecretStorage::Create(factory);
  storage.SetName(STORAGE_NAME)
      .SetTieBreakOffset(TIE_BREAK_OFFSET)
      .SetLookupCallback(LookupDefaultSecret)
      .SetListCallback(ListDefaultSecrets)
      .SetGetCallback(GetDefaultSecretByName)
      .SetStoreCallback(StoreDefaultSecret)
      .SetDropCallback(DropDefaultSecret)
      .SetUserData<DefaultSecretState>(factory);
  extension.Register(storage);
}

bool AwsDefaultSecretStorage::IsDefaultSecret(const Secret &secret) {
  return secret.GetStorage() == STORAGE_NAME;
}

std::optional<Secret>
AwsDefaultSecretStorage::GetDefaultAwsSecret(const Context &context) {
  auto match = context.LookupSecret("", "aws");
  if (!match || !IsDefaultSecret(*match)) {
    return std::nullopt;
  }
  return match;
}

} // namespace duckdb_aws
