//! The parts of the aws_sdk_models vocabulary built on the stable C++ API: the per-thread
//! connection binding, the casts the shim does not do natively, the conversions between the two
//! value models and the ClientContext / DatabaseInstance / FileSystem / ObjectCache facades.

#include "aws_duckdb_bridge.hpp"
#include "aws_duckdb_shim_internal.hpp"

#include <filesystem>

namespace duckdb_aws_shim {

namespace cx = duckdb::cxx;

//===--------------------------------------------------------------------===//
// Exceptions between the two worlds
//===--------------------------------------------------------------------===//
static ExceptionType TypeOfCxx(const cx::Exception &ex) {
	if (dynamic_cast<const cx::InvalidInputException *>(&ex)) {
		return ExceptionType::INVALID_INPUT;
	}
	if (dynamic_cast<const cx::InterruptException *>(&ex)) {
		return ExceptionType::INTERRUPT;
	}
	if (dynamic_cast<const cx::ConversionException *>(&ex)) {
		return ExceptionType::CONVERSION;
	}
	if (dynamic_cast<const cx::OutOfRangeException *>(&ex)) {
		return ExceptionType::OUT_OF_RANGE;
	}
	if (dynamic_cast<const cx::NotImplementedException *>(&ex)) {
		return ExceptionType::NOT_IMPLEMENTED;
	}
	if (dynamic_cast<const cx::BinderException *>(&ex)) {
		return ExceptionType::BINDER;
	}
	if (dynamic_cast<const cx::OutOfMemoryException *>(&ex)) {
		return ExceptionType::OUT_OF_MEMORY;
	}
	if (dynamic_cast<const cx::InternalException *>(&ex)) {
		return ExceptionType::INTERNAL;
	}
	if (dynamic_cast<const cx::IOException *>(&ex) || dynamic_cast<const cx::FileNotFoundException *>(&ex) ||
	    dynamic_cast<const cx::FileExistsException *>(&ex)) {
		return ExceptionType::IO;
	}
	if (dynamic_cast<const cx::InvalidConfigurationException *>(&ex)) {
		return ExceptionType::INVALID_CONFIGURATION;
	}
	if (dynamic_cast<const cx::PermissionException *>(&ex)) {
		return ExceptionType::PERMISSION;
	}
	return ExceptionType::INVALID;
}

void RethrowAsShim() {
	try {
		throw;
	} catch (const cx::Exception &ex) {
		auto &raw = ex.GetRawMessage();
		throw Exception(TypeOfCxx(ex), raw.empty() ? string(ex.what()) : raw);
	}
}

void RethrowAsCxx() {
	try {
		throw;
	} catch (const Exception &ex) {
		auto &raw = ex.RawMessage();
		switch (ex.GetType()) {
		case ExceptionType::OUT_OF_RANGE:
			throw cx::OutOfRangeException(raw, raw);
		case ExceptionType::CONVERSION:
			throw cx::ConversionException(raw, raw);
		case ExceptionType::NOT_IMPLEMENTED:
			throw cx::NotImplementedException(raw, raw);
		case ExceptionType::BINDER:
			throw cx::BinderException(raw, raw);
		case ExceptionType::IO:
			throw cx::IOException(raw, raw);
		case ExceptionType::PERMISSION:
			throw cx::PermissionException(raw, raw);
		case ExceptionType::INVALID_CONFIGURATION:
			throw cx::InvalidConfigurationException(raw, raw);
		case ExceptionType::INTERRUPT:
			throw cx::InterruptException(raw, raw);
		case ExceptionType::INTERNAL:
			throw cx::InternalException(raw, raw);
		case ExceptionType::OUT_OF_MEMORY:
			throw cx::OutOfMemoryException(raw, raw);
		default:
			throw cx::InvalidInputException(raw, raw);
		}
	}
}

//! Runs a stable-API call from inside the shim: its exceptions come out as the shim's.
template <class F>
static auto CallCxx(F &&call) -> decltype(call()) {
	try {
		return call();
	} catch (const cx::Exception &) {
		RethrowAsShim();
	}
}

//===--------------------------------------------------------------------===//
// The per-thread connection binding
//===--------------------------------------------------------------------===//
namespace {

struct ShimBinding {
	ClientContext *facade;
	cx::Context *context;
	const ShimBinding *previous;
};

// a plain pointer: nothing to destroy at thread or process exit
thread_local const ShimBinding *current_binding = nullptr;

//! The connection state that owns a connection's ClientContext facade.
class ShimConnectionState : public cx::ContextState {
public:
	explicit ShimConnectionState(shared_ptr<ClientContext> facade_p) : facade(std::move(facade_p)) {
	}
	shared_ptr<ClientContext> facade;
};

constexpr const char *SHIM_STATE_KEY = "duckdb_aws_shim.client_context";
constexpr const char *SHIM_CACHE_TYPE = "duckdb_aws_shim";

const ShimBinding &RequireBinding(const char *what) {
	if (!current_binding) {
		throw InternalException("aws_sdk_models: %s needs a DuckDB connection, but none is bound to this thread "
		                        "(called outside a SQL function's callback)",
		                        what);
	}
	return *current_binding;
}

//! The binding of `facade`: the innermost one on this thread that belongs to it.
const ShimBinding &RequireBinding(const ClientContext &facade, const char *what) {
	for (auto binding = current_binding; binding; binding = binding->previous) {
		if (binding->facade == &facade) {
			return *binding;
		}
	}
	RequireBinding(what);
	throw InternalException("aws_sdk_models: %s was called for a connection that is not bound to this thread", what);
}

cx::Factory &BoundFactory(const char *what) {
	return RequireBinding(what).context->GetFactory();
}

} // namespace

cx::Context &BoundContext(ClientContext &facade) {
	return *RequireBinding(facade, "a call into the extension").context;
}

ShimCallScope::ShimCallScope(cx::Context &context) : previous(current_binding) {
	auto &state = CallCxx([&]() -> ShimConnectionState & {
		return context.GetOrCreateState<ShimConnectionState>(SHIM_STATE_KEY, [](cx::Context &ctx) {
			auto instance = std::make_shared<ShimInstance>(ctx.GetInstanceRef());
			return std::make_unique<ShimConnectionState>(std::make_shared<ClientContext>(std::move(instance)));
		});
	});
	facade = state.facade;
	current_binding = new ShimBinding {facade.get(), &context, current_binding};
}

ShimCallScope::~ShimCallScope() {
	auto binding = current_binding;
	current_binding = static_cast<const ShimBinding *>(previous);
	delete binding;
}

//===--------------------------------------------------------------------===//
// Types
//===--------------------------------------------------------------------===//
static bool IsModelledPrimitive(cx::LogicalTypeId id) {
	switch (id) {
	case cx::LogicalTypeId::BOOLEAN:
	case cx::LogicalTypeId::TINYINT:
	case cx::LogicalTypeId::SMALLINT:
	case cx::LogicalTypeId::INTEGER:
	case cx::LogicalTypeId::BIGINT:
	case cx::LogicalTypeId::UTINYINT:
	case cx::LogicalTypeId::USMALLINT:
	case cx::LogicalTypeId::UINTEGER:
	case cx::LogicalTypeId::UBIGINT:
	case cx::LogicalTypeId::FLOAT:
	case cx::LogicalTypeId::DOUBLE:
	case cx::LogicalTypeId::BLOB:
	case cx::LogicalTypeId::INTERVAL:
	case cx::LogicalTypeId::TIMESTAMP_TZ:
	case cx::LogicalTypeId::SQLNULL:
	case cx::LogicalTypeId::ANY:
		return true;
	default:
		return false;
	}
}

LogicalType FromCxxType(const cx::LogicalType &type) {
	auto id = type.GetTypeId();
	auto shim_id = static_cast<LogicalTypeId>(static_cast<uint32_t>(id));
	string name(type.GetName());
	if (id == cx::LogicalTypeId::VARCHAR) {
		if (name == "JSON") {
			return LogicalType::JSON();
		}
		if (name == "VARCHAR") {
			return LogicalType(LogicalTypeId::VARCHAR);
		}
		return LogicalType::Foreign(shim_id, type.ToText());
	}
	if (IsModelledPrimitive(id)) {
		return LogicalType(shim_id);
	}
	switch (id) {
	case cx::LogicalTypeId::VARIANT:
		return LogicalType::VARIANT();
	case cx::LogicalTypeId::LIST:
		return LogicalType::LIST(FromCxxType(type.GetListChildType()));
	case cx::LogicalTypeId::MAP:
		return LogicalType::MAP(FromCxxType(type.GetMapKeyType()), FromCxxType(type.GetMapValueType()));
	case cx::LogicalTypeId::STRUCT: {
		child_list_t<LogicalType> children;
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			children.emplace_back(type.GetStructChildName(i), FromCxxType(type.GetStructChildType(i)));
		}
		return LogicalType::STRUCT(std::move(children));
	}
	case cx::LogicalTypeId::UNION: {
		child_list_t<LogicalType> members;
		for (idx_t i = 0; i < type.GetUnionMemberCount(); i++) {
			members.emplace_back(type.GetUnionMemberName(i), FromCxxType(type.GetUnionMemberType(i)));
		}
		return LogicalType::UNION(std::move(members));
	}
	default:
		return LogicalType::Foreign(shim_id, type.ToText());
	}
}

static cx::Value TypeValue(cx::Factory &factory, const LogicalType &type) {
	return cx::Value::Create(factory, ToCxxType(type, factory));
}

cx::LogicalType ToCxxType(const LogicalType &type, cx::Factory &factory) {
	return CallCxx([&]() -> cx::LogicalType {
		if (!type.ForeignText().empty()) {
			return factory.ParseType(type.ForeignText());
		}
		if (type.IsJSONType()) {
			return factory.CreateType(cx::LogicalTypeId::VARCHAR).WithAlias(factory, "JSON");
		}
		auto id = static_cast<cx::LogicalTypeId>(static_cast<uint32_t>(type.id()));
		switch (type.id()) {
		case LogicalTypeId::SQLNULL:
			// an untyped NULL: the engine's NULL literal binds as one too
			return factory.CreateType(cx::LogicalTypeId::VARCHAR);
		case LogicalTypeId::VARIANT:
			return factory.ParseType("VARIANT");
		case LogicalTypeId::LIST: {
			std::vector<cx::TypeParam> params;
			params.emplace_back(TypeValue(factory, ListType::GetChildType(type)));
			return factory.CreateType(cx::LogicalTypeId::LIST, params);
		}
		case LogicalTypeId::MAP: {
			std::vector<cx::TypeParam> params;
			params.emplace_back(TypeValue(factory, MapType::KeyType(type)));
			params.emplace_back(TypeValue(factory, MapType::ValueType(type)));
			return factory.CreateType(cx::LogicalTypeId::MAP, params);
		}
		case LogicalTypeId::STRUCT:
		case LogicalTypeId::UNION: {
			std::vector<cx::TypeParam> params;
			for (auto &child : type.Children()) {
				params.emplace_back(child.first.GetIdentifierName(), TypeValue(factory, child.second));
			}
			return factory.CreateType(id, params);
		}
		default:
			return factory.CreateType(id);
		}
	});
}

//===--------------------------------------------------------------------===//
// Values
//===--------------------------------------------------------------------===//
static cx::Value CopyCxx(const cx::Value &value, cx::Factory &factory) {
	return value.Cast(factory, value.GetLogicalType());
}

static cx::Value ToCxxNull(const LogicalType &type, cx::Factory &factory) {
	return cx::Value::CreateNull(factory, ToCxxType(type, factory));
}

static cx::Value ToCxxInternal(const Value &value, cx::Factory &factory) {
	if (value.Foreign()) {
		return CopyCxx(value.Foreign()->value, factory);
	}
	auto &type = value.type();
	if (value.IsNull()) {
		return ToCxxNull(type, factory);
	}
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return cx::Value::Create(factory, value.UnsignedPayload() != 0);
	case LogicalTypeId::TINYINT:
		return cx::Value::Create(factory, static_cast<int8_t>(value.SignedPayload()));
	case LogicalTypeId::SMALLINT:
		return cx::Value::Create(factory, static_cast<int16_t>(value.SignedPayload()));
	case LogicalTypeId::INTEGER:
		return cx::Value::Create(factory, static_cast<int32_t>(value.SignedPayload()));
	case LogicalTypeId::BIGINT:
		return cx::Value::Create(factory, static_cast<int64_t>(value.SignedPayload()));
	case LogicalTypeId::UTINYINT:
		return cx::Value::Create(factory, static_cast<uint8_t>(value.UnsignedPayload()));
	case LogicalTypeId::USMALLINT:
		return cx::Value::Create(factory, static_cast<uint16_t>(value.UnsignedPayload()));
	case LogicalTypeId::UINTEGER:
		return cx::Value::Create(factory, static_cast<uint32_t>(value.UnsignedPayload()));
	case LogicalTypeId::UBIGINT:
		return cx::Value::Create(factory, static_cast<uint64_t>(value.UnsignedPayload()));
	case LogicalTypeId::FLOAT:
		return cx::Value::Create(factory, static_cast<float>(value.FloatingPayload()));
	case LogicalTypeId::DOUBLE:
		return cx::Value::Create(factory, value.FloatingPayload());
	case LogicalTypeId::VARCHAR: {
		auto result = cx::Value::Create(factory, cx::varchar_t(std::string_view(value.StringPayload())));
		if (type.IsJSONType()) {
			return result.Cast(factory, ToCxxType(type, factory));
		}
		return result;
	}
	case LogicalTypeId::BLOB:
		return cx::Value::Create(factory, cx::blob_t(std::string_view(value.StringPayload())));
	case LogicalTypeId::INTERVAL: {
		auto &interval = value.IntervalPayload();
		return cx::Value::Create(factory, cx::interval_t {interval.months, interval.days, interval.micros});
	}
	case LogicalTypeId::TIMESTAMP_TZ:
		return cx::Value::Create(factory, cx::timestamp_tz_t {value.SignedPayload()});
	case LogicalTypeId::STRUCT: {
		std::vector<std::pair<std::string, cx::Value>> children;
		auto &values = value.ChildValues();
		for (idx_t i = 0; i < values.size(); i++) {
			children.emplace_back(StructType::GetChildName(type, i).GetIdentifierName(),
			                      ToCxxInternal(values[i], factory));
		}
		auto result = cx::Value::CreateStruct(factory, children);
		// the struct's type comes from its children; cast where the declared one differs (a NULL child)
		auto declared = ToCxxType(type, factory);
		return result.GetLogicalType() == declared ? std::move(result) : result.Cast(factory, declared);
	}
	case LogicalTypeId::LIST: {
		auto &values = value.ChildValues();
		auto child_type = ToCxxType(ListType::GetChildType(type), factory);
		if (values.empty()) {
			return cx::Value::CreateList(factory, child_type);
		}
		std::vector<cx::Value> children;
		for (auto &child : values) {
			children.push_back(ToCxxInternal(child, factory));
		}
		auto result = cx::Value::CreateList(factory, children);
		auto declared = ToCxxType(type, factory);
		return result.GetLogicalType() == declared ? std::move(result) : result.Cast(factory, declared);
	}
	case LogicalTypeId::MAP: {
		auto &entries = value.ChildValues();
		if (entries.empty()) {
			return cx::Value::CreateMap(factory, ToCxxType(MapType::KeyType(type), factory),
			                            ToCxxType(MapType::ValueType(type), factory));
		}
		std::vector<std::pair<cx::Value, cx::Value>> pairs;
		for (auto &entry : entries) {
			auto &kv = entry.ChildValues();
			pairs.emplace_back(ToCxxInternal(kv[0], factory), ToCxxInternal(kv[1], factory));
		}
		auto result = cx::Value::CreateMap(factory, pairs);
		auto declared = ToCxxType(type, factory);
		return result.GetLogicalType() == declared ? std::move(result) : result.Cast(factory, declared);
	}
	case LogicalTypeId::UNION: {
		// a union of the one member first, so the cast to the full union cannot pick another member
		auto tag = value.UnionTag();
		auto member = ToCxxInternal(value.ChildValues()[0], factory);
		auto single = LogicalType::UNION({{UnionType::GetMemberName(type, tag), UnionType::GetMemberType(type, tag)}});
		return member.Cast(factory, ToCxxType(single, factory)).Cast(factory, ToCxxType(type, factory));
	}
	case LogicalTypeId::VARIANT:
		return ToCxxInternal(value.ChildValues()[0], factory).Cast(factory, ToCxxType(type, factory));
	default:
		throw InternalException("shim: no stable-API form of a %s value", type.ToString());
	}
}

cx::Value ToCxx(const Value &value, cx::Factory &factory) {
	return CallCxx([&]() { return ToCxxInternal(value, factory); });
}

static Value FromCxxInternal(const cx::Value &value, cx::Factory &factory) {
	auto cx_type = value.GetLogicalType();
	auto type = FromCxxType(cx_type);
	auto id = cx_type.GetTypeId();
	if (value.IsNull()) {
		return Value(type);
	}
	bool native = (IsModelledPrimitive(id) && id != cx::LogicalTypeId::SQLNULL && id != cx::LogicalTypeId::ANY) ||
	              (id == cx::LogicalTypeId::VARCHAR && type.ForeignText().empty()) || id == cx::LogicalTypeId::STRUCT ||
	              id == cx::LogicalTypeId::LIST || id == cx::LogicalTypeId::MAP || id == cx::LogicalTypeId::UNION;
	if (!native) {
		auto foreign = std::make_shared<ShimForeignValue>(CopyCxx(value, factory), value.ToText());
		return Value::FromForeign(std::move(type), false, std::move(foreign));
	}
	switch (id) {
	case cx::LogicalTypeId::BOOLEAN:
		return Value::BOOLEAN(value.Get<bool>());
	case cx::LogicalTypeId::TINYINT:
		return Value::TINYINT(value.Get<int8_t>());
	case cx::LogicalTypeId::SMALLINT:
		return Value::SMALLINT(value.Get<int16_t>());
	case cx::LogicalTypeId::INTEGER:
		return Value::INTEGER(value.Get<int32_t>());
	case cx::LogicalTypeId::BIGINT:
		return Value::BIGINT(value.Get<int64_t>());
	case cx::LogicalTypeId::UTINYINT:
		return Value::UTINYINT(value.Get<uint8_t>());
	case cx::LogicalTypeId::USMALLINT:
		return Value::USMALLINT(value.Get<uint16_t>());
	case cx::LogicalTypeId::UINTEGER:
		return Value::UINTEGER(value.Get<uint32_t>());
	case cx::LogicalTypeId::UBIGINT:
		return Value::UBIGINT(value.Get<uint64_t>());
	case cx::LogicalTypeId::FLOAT:
		return Value::FLOAT(value.Get<float>());
	case cx::LogicalTypeId::DOUBLE:
		return Value::DOUBLE(value.Get<double>());
	case cx::LogicalTypeId::VARCHAR: {
		auto text = value.Get<cx::varchar_t>();
		return Value::WithType(Value(string(text.view())), type);
	}
	case cx::LogicalTypeId::BLOB: {
		auto bytes = value.Get<cx::blob_t>();
		return Value::BLOB_RAW(string(bytes.view()));
	}
	case cx::LogicalTypeId::INTERVAL: {
		auto interval = value.Get<cx::interval_t>();
		return Value::INTERVAL(interval.months, interval.days, interval.micros);
	}
	case cx::LogicalTypeId::TIMESTAMP_TZ:
		return Value::TIMESTAMPTZ(timestamp_tz_t(value.Get<cx::timestamp_tz_t>().micros));
	case cx::LogicalTypeId::STRUCT: {
		vector<Value> children;
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			children.push_back(FromCxxInternal(value.GetChild(i), factory));
		}
		return Value::STRUCT(type, std::move(children));
	}
	case cx::LogicalTypeId::LIST: {
		vector<Value> children;
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			children.push_back(FromCxxInternal(value.GetChild(i), factory));
		}
		return Value::LIST(ListType::GetChildType(type), std::move(children));
	}
	case cx::LogicalTypeId::MAP: {
		// the children alternate key and value
		vector<Value> keys;
		vector<Value> values;
		for (idx_t i = 0; i + 1 < value.GetChildCount(); i += 2) {
			keys.push_back(FromCxxInternal(value.GetChild(i), factory));
			values.push_back(FromCxxInternal(value.GetChild(i + 1), factory));
		}
		return Value::MAP(MapType::KeyType(type), MapType::ValueType(type), std::move(keys), std::move(values));
	}
	case cx::LogicalTypeId::UNION: {
		// the children are the tag, then the member
		auto tag = value.GetChild(0).Get<uint8_t>();
		auto member = FromCxxInternal(value.GetChild(1), factory);
		return Value::UNION(type.Children(), tag, std::move(member));
	}
	default:
		throw InternalException("shim: unexpected stable-API value of type %s", cx_type.ToText());
	}
}

Value FromCxx(const cx::Value &value, cx::Factory &factory) {
	return CallCxx([&]() { return FromCxxInternal(value, factory); });
}

namespace internal {

Value ForeignCast(const Value &value, const LogicalType &target) {
	auto &factory = BoundFactory("a value cast");
	return CallCxx([&]() {
		auto source = ToCxxInternal(value, factory);
		auto result = source.Cast(factory, ToCxxType(target, factory));
		return FromCxxInternal(result, factory);
	});
}

string ForeignToString(const Value &value) {
	auto &factory = BoundFactory("rendering a value");
	return CallCxx([&]() { return ToCxxInternal(value, factory).ToText(); });
}

string ForeignTypeToString(const LogicalType &type) {
	auto &factory = BoundFactory("rendering a type");
	return CallCxx([&]() { return ToCxxType(type, factory).ToText(); });
}

bool ForeignTimestampMicros(const Value &value, int64_t &micros) {
	if (!value.Foreign()) {
		return false;
	}
	switch (value.type().id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
		break;
	default:
		return false;
	}
	// the engine's default cast of these to TIMESTAMP WITH TIME ZONE takes the wall time as UTC: the
	// cast to TIMESTAMP gives the same microseconds, with no time zone setting involved
	auto &factory = BoundFactory("a value cast");
	micros = CallCxx([&]() {
		auto timestamp = value.Foreign()->value.Cast(factory, factory.CreateType(cx::LogicalTypeId::TIMESTAMP));
		return timestamp.Get<cx::timestamp_t>().micros;
	});
	return true;
}

const string &ForeignText(const ShimForeignValue &value) {
	return value.text;
}

} // namespace internal

//===--------------------------------------------------------------------===//
// Facades
//===--------------------------------------------------------------------===//
DatabaseInstance::DatabaseInstance(shared_ptr<ShimInstance> instance_p) : instance(std::move(instance_p)) {
}

DatabaseInstance::~DatabaseInstance() = default;

DatabaseInstance &DatabaseInstance::GetDatabase(ClientContext &context) {
	return context.GetDatabase();
}

ObjectCache ObjectCache::GetObjectCache(ClientContext &context) {
	return ObjectCache(context.GetDatabase());
}

shared_ptr<ObjectCacheEntry>
ObjectCache::GetOrCreateEntry(const string &key, const std::function<shared_ptr<ObjectCacheEntry>()> &create) {
	auto &binding = RequireBinding("the object cache");
	return CallCxx([&]() {
		auto cache = binding.context->GetObjectCache();
		return cache.GetOrCreate<ObjectCacheEntry>(SHIM_CACHE_TYPE, key, [&](cx::idx_t &size_bytes) {
			auto entry = create();
			auto estimate = entry->GetEstimatedCacheMemory();
			// no estimate: the engine keeps such an entry; so does a size of 0 here
			size_bytes = estimate.IsValid() ? MaxValue<idx_t>(estimate.GetIndex(), 1) : 0;
			return entry;
		});
	});
}

ClientContext::ClientContext(shared_ptr<ShimInstance> instance) : db(std::move(instance)), fs(*this) {
}

ClientContext::~ClientContext() = default;

bool ClientContext::TryGetCurrentSetting(const string &key, Value &result) const {
	auto &binding = RequireBinding(*this, "reading a setting");
	return CallCxx([&]() {
		auto option = binding.context->GetConfig().TryGetOption(key);
		if (!option) {
			return false;
		}
		result = FromCxxInternal(option->value, binding.context->GetFactory());
		return true;
	});
}

void ClientContext::BlockingInterruptCheck() {
	for (auto binding = current_binding; binding; binding = binding->previous) {
		if (binding->facade == this) {
			CallCxx([&]() { binding->context->InterruptCheck(); });
			return;
		}
	}
}

FileSystem &FileSystem::GetFileSystem(ClientContext &context) {
	return context.GetFileSystem();
}

string FileSystem::GetWorkingDirectory() {
	std::error_code error;
	auto path = std::filesystem::current_path(error);
	return error ? string(".") : path.string();
}

static bool IsSeparator(char c) {
#ifdef _WIN32
	return c == '/' || c == '\\';
#else
	return c == '/';
#endif
}

string FileSystem::JoinPath(const string &a, const string &path) {
	if (a.empty()) {
		return path;
	}
	if (IsSeparator(a.back())) {
		return a + path;
	}
#ifdef _WIN32
	return a + "\\" + path;
#else
	return a + "/" + path;
#endif
}

string FileSystem::ExtractName(const string &path) {
	auto end = path.size();
	while (end > 0 && IsSeparator(path[end - 1])) {
		end--;
	}
	auto begin = end;
	while (begin > 0 && !IsSeparator(path[begin - 1])) {
		begin--;
	}
	return path.substr(begin, end - begin);
}

string FileSystem::ExpandPath(const string &path) {
	auto &binding = RequireBinding(context, "expanding a path");
	return CallCxx([&]() { return binding.context->GetFileSystem().Expand(path); });
}

bool FileSystem::IsPathAbsolute(const string &path) {
	if (!path.empty() && IsSeparator(path[0])) {
		return true;
	}
#ifdef _WIN32
	// a drive letter: C:\ or C:/
	return path.size() >= 3 && StringUtil::CharacterIsAlpha(path[0]) && path[1] == ':' && IsSeparator(path[2]);
#else
	return false;
#endif
}

static std::optional<cx::FileType> StatType(cx::Context &context, const string &path) {
	return CallCxx([&]() -> std::optional<cx::FileType> {
		auto metadata = context.GetFileSystem().Stat(path);
		if (!metadata) {
			return std::nullopt;
		}
		return metadata->GetType();
	});
}

bool FileSystem::DirectoryExists(const string &directory) {
	auto &binding = RequireBinding(context, "a file system call");
	auto type = StatType(*binding.context, directory);
	return type && *type == cx::FileType::DIRECTORY;
}

bool FileSystem::FileExists(const string &filename) {
	auto &binding = RequireBinding(context, "a file system call");
	auto type = StatType(*binding.context, filename);
	return type && *type == cx::FileType::REGULAR;
}

bool FileSystem::ListFiles(const string &directory, const std::function<void(const string &, bool)> &callback) {
	auto &binding = RequireBinding(context, "a file system call");
	auto type = StatType(*binding.context, directory);
	if (!type || *type != cx::FileType::DIRECTORY) {
		return false;
	}
	auto listing = CallCxx([&]() { return binding.context->GetFileSystem().List(directory); });
	for (idx_t i = 0; i < listing.GetEntryCount(); i++) {
		auto name = CallCxx([&]() { return listing.GetEntryPath(i); });
		auto entry_type = CallCxx([&]() { return listing.GetEntryType(i); });
		callback(name, entry_type == cx::FileType::DIRECTORY);
	}
	return true;
}

namespace {

class ShimFileHandle : public FileHandle {
public:
	ShimFileHandle(string path_p, cx::FileHandle handle_p) : path(std::move(path_p)), handle(std::move(handle_p)) {
	}

	int64_t GetFileSize() override {
		return static_cast<int64_t>(CallCxx([&]() { return handle.Size(); }));
	}

	void Read(void *buffer, idx_t nr_bytes, idx_t location) override {
		idx_t done = 0;
		while (done < nr_bytes) {
			auto read = CallCxx(
			    [&]() { return handle.ReadAt(static_cast<char *>(buffer) + done, nr_bytes - done, location + done); });
			if (read == 0) {
				throw IOException("Could not read all bytes from file \"%s\": wanted=%llu read=%llu", path, nr_bytes,
				                  done);
			}
			done += read;
		}
	}

private:
	string path;
	cx::FileHandle handle;
};

} // namespace

unique_ptr<FileHandle> FileSystem::OpenFile(const string &path, uint8_t flags) {
	if (flags != FileFlags::FILE_FLAGS_READ) {
		throw InternalException("shim: files are opened for reading only");
	}
	auto &binding = RequireBinding(context, "opening a file");
	auto handle = CallCxx([&]() { return binding.context->GetFileSystem().OpenFile(path, {cx::FileFlags::READ}); });
	return std::make_unique<ShimFileHandle>(path, std::move(handle));
}

} // namespace duckdb_aws_shim
