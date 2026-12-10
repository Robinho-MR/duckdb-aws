#include "utils/host_extension.hpp"

namespace duckdb_aws {

//! An identifier quoted for SQL
static string QuoteIdentifier(const string &name) {
  return "\"" + Replace(name, "\"", "\"\"") + "\"";
}

void HostExtension::RequireRepositoryIsTheHost(Context &context,
                                               const string &purpose) const {
  auto repository = context.GetExtensionRepository(host);
  if (!repository) {
    // nothing stored under the name: the install check says what to run
    return;
  }
  if (repository->host != host) {
    throw PermissionException(
        Format("%s through the '%s' extension from %s is refused: the "
               "extension repository named "
               "'%s' was added with a prefix ('%s'), not resolved from the "
               "host, so its signing keys "
               "are not the host's. Drop it and run `CREATE EXTENSION "
               "REPOSITORY %s;` to add the "
               "host's own repository",
               purpose, extension_name, host, host, repository->path, host));
  }
}

bool HostExtension::IsInstalled(Context &context) const {
  return context.IsExtensionInstalledFrom(extension_name, host);
}

void HostExtension::Load(Context &context, const string &purpose,
                         const string &alternative) const {
  RequireRepositoryIsTheHost(context, purpose);
  if (!IsInstalled(context)) {
    auto message =
        Format("%s requires the '%s' extension from %s, which is not "
               "installed. Run `INSTALL "
               "%s FROM %s;` first (and `CREATE EXTENSION REPOSITORY %s;` if "
               "that repository "
               "was not added yet)",
               purpose, extension_name, host, extension_name, host, host);
    if (!alternative.empty()) {
      message += ", or " + alternative;
    }
    throw MissingExtensionException(message);
  }
  auto connection = context.Connect();
  connection
      .Execute("LOAD " + QuoteIdentifier(extension_name) + " FROM " +
               SqlLiteral(context.GetFactory(), host))
      .Drain();
}

} // namespace duckdb_aws
