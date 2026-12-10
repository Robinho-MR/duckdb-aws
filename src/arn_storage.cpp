#include "arn_storage.hpp"

#include "arn.hpp"
#include "redshift/redshift_utils.hpp"
#include "utils/host_extension.hpp"

#include <map>

namespace duckdb_aws {

using AttachInput = ForwardingDatabaseType::AttachInput;

//! The name the database types of this extension are registered under, which
//! tells its stand-ins apart from the types the extensions they stand for
//! register
static constexpr const char *AWS_EXTENSION_NAME = "aws";

//===--------------------------------------------------------------------===//
// ARN storage dispatch
//
// ATTACH 'arn:aws:<service>:...' without a TYPE goes to the storage type that
// serves the ARN's service, with the ARN as its path: the type reads region,
// account and resource off it. A service may instead resolve the ARN into a
// path its type serves (ArnService::resolve): the redshift ARNs that name their
// target by ID become the target's redshift:// endpoint. An explicit TYPE
// bypasses this and names the type directly, so `(TYPE redshift_postgres)` is
// this extension's own Redshift-over-Postgres backend, and
// `(TYPE redshift)` the redshift extension published at aws.amazon.com, which
// is also the default for the service. To add a service, add a row to
// ArnServices().
//===--------------------------------------------------------------------===//

struct ArnService {
  //! Storage type the ATTACH is handed to, with the ARN as its path, or the
  //! path `resolve` made of it
  string type;
  //! Autoload the extension of that name when the type is not registered (core
  //! extensions only); the types this extension registers itself are always
  //! there
  bool autoload = false;
  //! VARCHAR options the type expects on top of the ARN, injected into the
  //! ATTACH; setting one explicitly is an error
  vector<std::pair<string, string>> options;
  //! Optional. For an ARN the type cannot serve as given, rewrites the ATTACH's
  //! path and options into a form it serves. ArnAttach calls it after loading
  //! the type and before handing the ATTACH on; it leaves any ARN the type
  //! serves itself untouched
  void (*resolve)(AttachInput &input, const ParsedArn &arn) = nullptr;
};

//! The services by name; ParsedArn lower-cases the service it reads
static const std::map<string, ArnService> &ArnServices() {
  static const std::map<string, ArnService> services{
      // The iceberg extension takes the full ARN as its warehouse, and reads
      // endpoint_type
      {"s3tables",
       ArnService{"iceberg", true, {{"endpoint_type", "s3_tables"}}}},
      {"rds", ArnService{"rds", false, {}}},
      // The redshift extension makes no AWS call of its own, so it cannot turn
      // a namespace or workgroup ID into
      // the endpoint it names: for those ARNs, ResolveArnById looks the target
      // up and hands the extension a
      // redshift:// path to it instead (see redshift_storage.cpp)
      {"redshift", ArnService{"redshift", false, {}, Redshift::ResolveArnById}},
      {"redshift-serverless",
       ArnService{"redshift", false, {}, Redshift::ResolveArnById}},
      {"athena", ArnService{"athena", false, {}}},
  };
  return services;
}

static const ArnService &ResolveArnService(const ParsedArn &arn) {
  auto &services = ArnServices();
  auto entry = services.find(Lower(arn.service));
  if (entry == services.end()) {
    vector<string> names;
    for (auto &it : services) {
      names.push_back(it.first);
    }
    throw NotImplementedException(
        Format("ATTACH of AWS ARN service '%s' is not supported. Supported "
               "options are: %s",
               arn.service, Join(names, ", ")));
  }
  return entry->second;
}

static ParsedArn GetArn(const AttachInput &input) {
  auto original_path = input.GetOriginalPath();
  if (!original_path) {
    throw InvalidInputException(
        "ATTACH via the aws extension requires an ARN path");
  }
  return ParsedArn::Parse(*original_path);
}

static void RequireBackend(Context &context, const ArnService &service,
                           const string &arn) {
  if (service.autoload) {
    context.AutoloadExtension(service.type);
  }
  if (!context.FindDatabaseType(service.type)) {
    throw InvalidConfigurationException(Format(
        "the '%s' storage type is required to attach '%s'", service.type, arn));
  }
}

//! The ARN determines these options, so setting them in ATTACH is always an
//! error, even to the same value. Option names preserve the case the user
//! typed, hence the case-insensitive scan.
static void ApplyServiceOptions(AttachInput &input, const ArnService &service) {
  auto &factory = input.GetContext().GetFactory();
  for (auto &option : service.options) {
    for (auto &existing : input.GetOptionNames()) {
      if (CIEquals(existing, option.first)) {
        throw InvalidInputException(
            Format("ATTACH option '%s' is derived from the ARN and cannot be "
                   "set explicitly",
                   existing));
      }
    }
    input.SetOption(option.first, VarcharValue(factory, option.second));
  }
}

//===--------------------------------------------------------------------===//
// A storage type served by an extension from a repository host
//
// Some types are served by extensions published through an extension
// repository, which core's autoload cannot reach. Each is registered as a
// stand-in that, when attached, loads the extension from its host and hands the
// ATTACH to the type the extension registered under the same name; from then on
// the extension answers directly.
//===--------------------------------------------------------------------===//

//! What the stand-in stands for: the type it is registered as, the extension
//! from a host that really serves it, and the other way to proceed, if any,
//! named by the not-installed error
struct HostExtensionInfo {
  HostExtensionInfo(string type_name_p, string extension_name, string host,
                    string alternative_p)
      : type_name(std::move(type_name_p)),
        extension(std::move(extension_name), std::move(host)),
        alternative(std::move(alternative_p)) {}

  string type_name;
  HostExtension extension;
  string alternative;

  //! Whether the type is registered as something other than this extension's
  //! stand-in
  bool IsServedByExtension(const Context &context) const {
    auto registered = context.FindDatabaseType(type_name);
    return registered && *registered != AWS_EXTENSION_NAME;
  }

  //! Makes sure the extension from the host serves the type; loads the
  //! extension first when it is only installed
  void Resolve(Context &context, const string &path) const {
    if (IsServedByExtension(context)) {
      return;
    }
    extension.Load(context, Format("Attaching '%s'", path), alternative);
    if (!IsServedByExtension(context)) {
      throw InvalidConfigurationException(Format(
          "The '%s' extension from %s was loaded but did not register a '%s' "
          "storage type, so '%s' cannot be attached through it",
          extension.extension_name, extension.host, type_name, path));
    }
  }
};

//! The stand-ins: the types served by an extension of the same name from a host
static const vector<HostExtensionInfo> &HostExtensionTypes() {
  static const vector<HostExtensionInfo> types{
      HostExtensionInfo("redshift", "redshift", "aws.amazon.com",
                        "use TYPE redshift_postgres for the Postgres-based "
                        "attach of this extension"),
      HostExtensionInfo("athena", "athena", "aws.amazon.com", ""),
  };
  return types;
}

//! Loads the extension that will really serve the ATTACH, if needed.
//!
//! While the redshift extension is not loaded, `TYPE redshift` is the stand-in
//! above: it loads the extension only when HostAttach is handed the ATTACH.
//! ArnAttach needs it loaded earlier, before a resolve function makes its AWS
//! calls: otherwise a user without the extension would pay for the lookup and
//! could see a credentials error instead of the one that says to install the
//! extension. So for the stand-in this loads the extension now (or throws that
//! error). Any other type, including the redshift type once its extension is
//! loaded, is left as it is.
static void LoadHostExtension(Context &context, const string &type,
                              const string &path) {
  for (auto &host_type : HostExtensionTypes()) {
    if (host_type.type_name == type) {
      auto registered = context.FindDatabaseType(type);
      if (registered && *registered == AWS_EXTENSION_NAME) {
        host_type.Resolve(context, path);
      }
      return;
    }
  }
}

static void ArnAttach(AttachInput &input) {
  auto &context = input.GetContext();
  auto arn = GetArn(input);
  auto &service = ResolveArnService(arn);
  ApplyServiceOptions(input, service);
  // core read the type off the 'arn:' prefix and cut it from the path; the type
  // reads the whole ARN
  input.SetPath(arn.raw);

  RequireBackend(context, service, arn.raw);
  if (service.resolve) {
    // Load the extension that serves the type before resolving: without it, the
    // ATTACH fails on the missing extension, as it does for every other ARN,
    // before any AWS call is made
    LoadHostExtension(context, service.type, arn.raw);
    service.resolve(input, arn);
  }
  input.Forward(service.type);
}

static void HostAttach(AttachInput &input) {
  auto &self = input.GetUserData<HostExtensionInfo>();
  self.Resolve(input.GetContext(), input.GetPath());
  input.Forward(self.type_name);
}

//! Registers the stand-in for an extension from a host, unless something serves
//! the type already (the extension itself, when loaded before this one)
static void RegisterHostExtensionType(Extension &extension, Context &context,
                                      const HostExtensionInfo &info) {
  if (context.FindDatabaseType(info.type_name)) {
    return;
  }
  auto type = ForwardingDatabaseType::Create(context.GetFactory());
  type.SetName(info.type_name)
      .SetAttachCallback(HostAttach)
      .SetUserData<HostExtensionInfo>(info.type_name,
                                      info.extension.extension_name,
                                      info.extension.host, info.alternative);
  extension.Register(type);
}

void ArnStorage::RegisterStorageExtension(Extension &extension,
                                          Context &context) {
  // Core derives the db type from the 'arn:' path prefix, so a bare
  // `ATTACH '<arn>'` looks for a storage type named 'arn'. Registering it here
  // serves that form without a core arn->aws extension alias.
  auto arn_type = ForwardingDatabaseType::Create(context.GetFactory());
  arn_type.SetName("arn").SetAttachCallback(ArnAttach);
  extension.Register(arn_type);
  for (auto &host_type : HostExtensionTypes()) {
    RegisterHostExtensionType(extension, context, host_type);
  }
}

} // namespace duckdb_aws
