#pragma once

// The engine vocabulary the aws_sdk_models library (src/aws_sdk_models) is written in, for a
// build on the stable C++ API (duckdb_cpp.hpp), which does not offer the engine's own headers.
//
// The library files are carried from upstream duckdb-aws unchanged except for their #include
// lines: they keep `namespace duckdb {` and plain `Value`, `LogicalType`, `ClientContext`, ...
// Everything here is defined in namespace duckdb_aws_shim and only aliased into namespace
// duckdb, so no definition clashes with the engine's own classes when the extension is linked
// statically into duckdb. The subset is deliberately small: what the library uses, no more.
//
// This header must not include any engine header, nor duckdb_cpp.hpp: the library TUs see
// only this vocabulary. The parts that need the stable API (casts through a Factory, the
// facades over Context, FileSystem and ObjectCache) are implemented in aws_duckdb_shim.cpp.

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifndef D_ASSERT
#ifdef NDEBUG
#define D_ASSERT(condition) ((void)0)
#else
#define D_ASSERT(condition) assert(condition)
#endif
#endif

namespace duckdb_aws_shim {

using std::make_pair;
using std::map;
using std::mutex;
using std::pair;
using std::set;
using std::shared_ptr;
using std::string;
using std::to_string;
using std::unique_ptr;
using std::unordered_map;
using std::unordered_set;
using std::vector;
using std::weak_ptr;
template <class T>
using lock_guard = std::lock_guard<T>;
template <class T>
using unique_lock = std::unique_lock<T>;

typedef uint64_t idx_t;
typedef uint8_t data_t;
typedef data_t *data_ptr_t;
typedef const data_t *const_data_ptr_t;

static constexpr idx_t STANDARD_VECTOR_SIZE = 2048;

struct DConstants {
	static constexpr idx_t INVALID_INDEX = static_cast<idx_t>(-1);
};

template <class T, class... ARGS>
unique_ptr<T> make_uniq(ARGS &&...args) { // NOLINT: the engine's name
	return unique_ptr<T>(new T(std::forward<ARGS>(args)...));
}

template <class T, class... ARGS>
shared_ptr<T> make_shared_ptr(ARGS &&...args) { // NOLINT: the engine's name
	return std::make_shared<T>(std::forward<ARGS>(args)...);
}

template <class SRC>
const_data_ptr_t const_data_ptr_cast(const SRC *src) { // NOLINT
	return reinterpret_cast<const_data_ptr_t>(src);
}
template <class SRC>
data_ptr_t data_ptr_cast(SRC *src) { // NOLINT
	return reinterpret_cast<data_ptr_t>(src);
}
template <class SRC>
const char *const_char_ptr_cast(const SRC *src) { // NOLINT
	return reinterpret_cast<const char *>(src);
}
template <class SRC>
char *char_ptr_cast(SRC *src) { // NOLINT
	return reinterpret_cast<char *>(src);
}

template <class T>
constexpr T MinValue(T a, T b) {
	return a < b ? a : b;
}
template <class T>
constexpr T MaxValue(T a, T b) {
	return a > b ? a : b;
}

template <class T>
struct NumericLimits {
	static constexpr T Minimum() {
		return std::numeric_limits<T>::lowest();
	}
	static constexpr T Maximum() {
		return std::numeric_limits<T>::max();
	}
};

//===--------------------------------------------------------------------===//
// optional_ptr / optional_idx
//===--------------------------------------------------------------------===//
template <class T>
class optional_ptr { // NOLINT: the engine's name
public:
	optional_ptr() noexcept : ptr(nullptr) {
	}
	optional_ptr(std::nullptr_t) noexcept : ptr(nullptr) { // NOLINT: implicit
	}
	optional_ptr(T *ptr_p) noexcept : ptr(ptr_p) { // NOLINT: implicit
	}
	optional_ptr(T &ref) noexcept : ptr(&ref) { // NOLINT: implicit
	}
	template <class U, class = typename std::enable_if<std::is_convertible<U *, T *>::value>::type>
	optional_ptr(optional_ptr<U> other) noexcept : ptr(other.get()) { // NOLINT: implicit
	}
	template <class U, class = typename std::enable_if<std::is_convertible<U *, T *>::value>::type>
	optional_ptr(const unique_ptr<U> &other) noexcept : ptr(other.get()) { // NOLINT: implicit
	}

	operator bool() const { // NOLINT: implicit
		return ptr != nullptr;
	}
	T &operator*() const {
		CheckValid();
		return *ptr;
	}
	T *operator->() const {
		CheckValid();
		return ptr;
	}
	T *get() const { // NOLINT: the engine's name
		return ptr;
	}
	bool operator==(const optional_ptr<T> &other) const {
		return ptr == other.ptr;
	}
	bool operator!=(const optional_ptr<T> &other) const {
		return ptr != other.ptr;
	}

private:
	void CheckValid() const;

	T *ptr;
};

void ThrowNullOptionalPtr();

template <class T>
void optional_ptr<T>::CheckValid() const {
	if (!ptr) {
		ThrowNullOptionalPtr();
	}
}

class optional_idx { // NOLINT: the engine's name
public:
	optional_idx() : index(INVALID_INDEX) {
	}
	optional_idx(idx_t index_p) : index(index_p) { // NOLINT: implicit
	}
	bool IsValid() const {
		return index != INVALID_INDEX;
	}
	idx_t GetIndex() const;

private:
	static constexpr idx_t INVALID_INDEX = static_cast<idx_t>(-1);
	idx_t index;
};

//===--------------------------------------------------------------------===//
// Exceptions
//===--------------------------------------------------------------------===//
enum class ExceptionType : uint8_t {
	INVALID,
	OUT_OF_RANGE,
	CONVERSION,
	INVALID_INPUT,
	NOT_IMPLEMENTED,
	BINDER,
	IO,
	PERMISSION,
	INVALID_CONFIGURATION,
	INTERRUPT,
	INTERNAL,
	OUT_OF_MEMORY
};

//! The engine's name of an exception type, as its error messages carry it ("Invalid Input").
const char *ExceptionTypeName(ExceptionType type);

//! printf-style formatting as the engine's StringUtil::Format does it: every conversion takes
//! the next argument; numbers honour the conversion's flags, width and precision, and a string
//! is inserted as is whatever the conversion character.
struct FormatArgument {
	enum class Kind : uint8_t { SIGNED, UNSIGNED, FLOATING, STRING };
	Kind kind;
	int64_t signed_value = 0;
	uint64_t unsigned_value = 0;
	double floating_value = 0;
	string string_value;

	FormatArgument(const string &value) : kind(Kind::STRING), string_value(value) { // NOLINT: implicit
	}
	FormatArgument(const char *value) // NOLINT: implicit
	    : kind(Kind::STRING), string_value(value ? value : "(null)") {
	}
	FormatArgument(char *value) : FormatArgument(static_cast<const char *>(value)) { // NOLINT: implicit
	}
	template <class T, typename std::enable_if<std::is_integral<T>::value && std::is_signed<T>::value, int>::type = 0>
	FormatArgument(T value) : kind(Kind::SIGNED), signed_value(value) { // NOLINT: implicit
	}
	template <class T, typename std::enable_if<std::is_integral<T>::value && !std::is_signed<T>::value, int>::type = 0>
	FormatArgument(T value) : kind(Kind::UNSIGNED), unsigned_value(value) { // NOLINT: implicit
	}
	template <class T, typename std::enable_if<std::is_floating_point<T>::value, int>::type = 0>
	FormatArgument(T value) : kind(Kind::FLOATING), floating_value(static_cast<double>(value)) { // NOLINT: implicit
	}
	template <class T, typename std::enable_if<std::is_enum<T>::value, int>::type = 0>
	FormatArgument(T value) // NOLINT: implicit
	    : kind(Kind::SIGNED), signed_value(static_cast<int64_t>(value)) {
	}
};

string FormatMessage(const string &format, const vector<FormatArgument> &arguments);

class Exception : public std::exception {
public:
	Exception(ExceptionType type, const string &message);

	const char *what() const noexcept override {
		return json_message.c_str();
	}
	ExceptionType GetType() const {
		return type;
	}
	//! The message without the "<type> Error: " framing.
	const string &RawMessage() const {
		return raw_message;
	}

	template <typename... ARGS>
	static string ConstructMessage(const string &msg, ARGS const &...params) {
		return FormatMessage(msg, vector<FormatArgument> {FormatArgument(params)...});
	}

private:
	ExceptionType type;
	string raw_message;
	//! what(): the engine's JSON rendering, {"exception_type":...,"exception_message":...}
	string json_message;
};

#define DUCKDB_AWS_SHIM_EXCEPTION(NAME, TYPE)                                                                          \
	class NAME : public Exception {                                                                                    \
	public:                                                                                                            \
		explicit NAME(const string &msg) : Exception(ExceptionType::TYPE, msg) {                                       \
		}                                                                                                              \
		template <typename... ARGS>                                                                                    \
		explicit NAME(const string &msg, ARGS const &...params) : NAME(ConstructMessage(msg, params...)) {             \
		}                                                                                                              \
	};

DUCKDB_AWS_SHIM_EXCEPTION(InvalidInputException, INVALID_INPUT)
DUCKDB_AWS_SHIM_EXCEPTION(NotImplementedException, NOT_IMPLEMENTED)
DUCKDB_AWS_SHIM_EXCEPTION(InternalException, INTERNAL)
DUCKDB_AWS_SHIM_EXCEPTION(IOException, IO)
DUCKDB_AWS_SHIM_EXCEPTION(PermissionException, PERMISSION)
DUCKDB_AWS_SHIM_EXCEPTION(InvalidConfigurationException, INVALID_CONFIGURATION)
DUCKDB_AWS_SHIM_EXCEPTION(ConversionException, CONVERSION)
DUCKDB_AWS_SHIM_EXCEPTION(BinderException, BINDER)
DUCKDB_AWS_SHIM_EXCEPTION(OutOfRangeException, OUT_OF_RANGE)

#undef DUCKDB_AWS_SHIM_EXCEPTION

template <class DST, class SRC>
DST NumericCast(SRC value) {
	bool lossy = false;
	if constexpr (std::is_same<DST, SRC>::value) {
		lossy = false;
	} else if constexpr (std::is_signed<SRC>::value && !std::is_signed<DST>::value) {
		lossy = value < 0 || static_cast<uint64_t>(value) > static_cast<uint64_t>(NumericLimits<DST>::Maximum());
	} else if constexpr (std::is_signed<SRC>::value) {
		lossy = static_cast<int64_t>(value) < static_cast<int64_t>(NumericLimits<DST>::Minimum()) ||
		        static_cast<int64_t>(value) > static_cast<int64_t>(NumericLimits<DST>::Maximum());
	} else {
		lossy = static_cast<uint64_t>(value) > static_cast<uint64_t>(NumericLimits<DST>::Maximum());
	}
	if (lossy) {
		throw InternalException("Information loss on integer cast: value %d outside of target range [%d, %d]", value,
		                        NumericLimits<DST>::Minimum(), NumericLimits<DST>::Maximum());
	}
	return static_cast<DST>(value);
}

template <class DST, class SRC>
DST UnsafeNumericCast(SRC value) {
	return static_cast<DST>(value);
}

//===--------------------------------------------------------------------===//
// Strings
//===--------------------------------------------------------------------===//
//! A borrowed byte string, as the engine's string_t is passed around (never inlined here).
class string_t { // NOLINT: the engine's name
public:
	string_t() : data(nullptr), size(0) {
	}
	string_t(const char *data_p, uint32_t size_p) : data(data_p), size(size_p) {
	}
	string_t(const string &value) // NOLINT: implicit
	    : data(value.data()), size(static_cast<uint32_t>(value.size())) {
	}
	string_t(const char *data_p) // NOLINT: implicit
	    : data(data_p), size(static_cast<uint32_t>(std::strlen(data_p))) {
	}

	const char *GetData() const {
		return data;
	}
	idx_t GetSize() const {
		return size;
	}
	string GetString() const {
		return string(data, size);
	}

private:
	const char *data;
	uint32_t size;
};

struct CaseInsensitiveStringHashFunction {
	uint64_t operator()(const string &str) const;
};

struct CaseInsensitiveStringEquality {
	bool operator()(const string &a, const string &b) const;
};

template <typename T>
using case_insensitive_map_t = // NOLINT
    unordered_map<string, T, CaseInsensitiveStringHashFunction, CaseInsensitiveStringEquality>;
using case_insensitive_set_t = // NOLINT
    unordered_set<string, CaseInsensitiveStringHashFunction, CaseInsensitiveStringEquality>;

class StringUtil {
public:
	static bool CharacterIsSpace(char c) {
		return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
	}
	static bool CharacterIsDigit(char c) {
		return c >= '0' && c <= '9';
	}
	static bool CharacterIsAlpha(char c) {
		return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
	}
	static bool CharacterIsAlphaNumeric(char c) {
		return CharacterIsAlpha(c) || CharacterIsDigit(c);
	}
	static char CharacterToLower(char c) {
		return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
	}
	static char CharacterToUpper(char c) {
		return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
	}

	static string Lower(const string &str);
	static string Upper(const string &str);
	static bool CIEquals(const string &l1, const string &l2);
	static bool CILessThan(const string &l1, const string &l2);
	static uint64_t CIHash(const string &str);
	static bool Contains(const string &haystack, const string &needle);
	static bool Contains(const string &haystack, char needle);
	static bool StartsWith(const string &str, const string &prefix);
	static bool EndsWith(const string &str, const string &suffix);
	static vector<string> Split(const string &str, char delimiter);
	static string Join(const vector<string> &input, const string &separator);
	static string Replace(string source, const string &from, const string &to);
	static void LTrim(string &str);
	static void RTrim(string &str);
	static void Trim(string &str);
	static string CandidatesErrorMessage(const vector<string> &strings, const string &target,
	                                     const string &message_prefix, idx_t n = 5);

	template <typename... ARGS>
	static string Format(const string &fmt_str, ARGS const &...params) {
		return FormatMessage(fmt_str, vector<FormatArgument> {FormatArgument(params)...});
	}
};

class Blob {
public:
	static string ToBase64(string_t blob);
	static string FromBase64(string_t str);
	//! The engine's text rendering of a BLOB: printable ASCII as is, everything else as \xNN.
	static string ToString(string_t blob);
};

class Utf8Proc {
public:
	static bool IsValid(const char *s, size_t len);
};

enum class OutputStream : uint8_t { STREAM_STDOUT = 1, STREAM_STDERR = 2 };

class Printer {
public:
	static void RawPrint(OutputStream stream, const string &str);
};

//! gzip compression, through zlib (the engine's MiniZStream compressed to gzip with miniz).
class MiniZStream {
public:
	static idx_t MaxCompressedLength(idx_t input_size);
	void Compress(const char *uncompressed_data, size_t uncompressed_size, char *out_data, size_t *out_size);
};

//===--------------------------------------------------------------------===//
// Time
//===--------------------------------------------------------------------===//
struct timestamp_t { // NOLINT: the engine's name
	int64_t value;
	timestamp_t() : value(0) {
	}
	explicit timestamp_t(int64_t value_p) : value(value_p) {
	}
};

struct timestamp_tz_t : public timestamp_t { // NOLINT: the engine's name
	timestamp_tz_t() = default;
	explicit timestamp_tz_t(int64_t value_p) : timestamp_t(value_p) {
	}
};

struct interval_t { // NOLINT: the engine's name
	int32_t months = 0;
	int32_t days = 0;
	int64_t micros = 0;
};

struct Interval {
	static constexpr int64_t MICROS_PER_MSEC = 1000;
	static constexpr int64_t MICROS_PER_SEC = 1000000;
	static constexpr int64_t MICROS_PER_MINUTE = MICROS_PER_SEC * 60;
	static constexpr int64_t MICROS_PER_HOUR = MICROS_PER_MINUTE * 60;
	static constexpr int64_t MICROS_PER_DAY = MICROS_PER_HOUR * 24;
};

class Timestamp {
public:
	static timestamp_t GetCurrentTimestamp();
	static int64_t GetEpochSeconds(timestamp_t timestamp);
};

struct ShimUUID {
	string text;
};

class UUID {
public:
	static ShimUUID GenerateRandomUUID();
	static string ToString(const ShimUUID &uuid) {
		return uuid.text;
	}
};

//===--------------------------------------------------------------------===//
// Types
//===--------------------------------------------------------------------===//
//! The numeric values of the stable API's LogicalTypeId (checked against it in
//! aws_duckdb_shim.cpp).
enum class LogicalTypeId : uint32_t {
	INVALID = 0,
	SQLNULL = 1,
	UNKNOWN = 2,
	ANY = 3,
	BOOLEAN = 10,
	TINYINT = 11,
	SMALLINT = 12,
	INTEGER = 13,
	BIGINT = 14,
	DATE = 15,
	TIME = 16,
	TIMESTAMP_SEC = 17,
	TIMESTAMP_MS = 18,
	TIMESTAMP = 19,
	TIMESTAMP_NS = 20,
	DECIMAL = 21,
	FLOAT = 22,
	DOUBLE = 23,
	VARCHAR = 25,
	BLOB = 26,
	INTERVAL = 27,
	UTINYINT = 28,
	USMALLINT = 29,
	UINTEGER = 30,
	UBIGINT = 31,
	TIMESTAMP_TZ = 32,
	HUGEINT = 50,
	STRUCT = 100,
	LIST = 101,
	MAP = 102,
	UNION = 107,
	VARIANT = 109,
};

//! A struct field or union member name.
class Identifier {
public:
	Identifier() = default;
	Identifier(string name_p) : name(std::move(name_p)) { // NOLINT: implicit
	}
	Identifier(const char *name_p) : name(name_p) { // NOLINT: implicit
	}
	const string &GetIdentifierName() const {
		return name;
	}

private:
	string name;
};

template <class T>
using child_list_t = vector<pair<Identifier, T>>; // NOLINT

struct ShimTypeInfo;

//! A SQL type: the scalar kinds and composites the library builds, plus an opaque "foreign" type
//! (its SQL text) for whatever else arrives from SQL.
class LogicalType {
public:
	LogicalType() : type_id(LogicalTypeId::INVALID) {
	}
	LogicalType(LogicalTypeId id) : type_id(id) { // NOLINT: implicit, like the engine's
	}

	LogicalTypeId id() const { // NOLINT: the engine's name
		return type_id;
	}
	bool IsJSONType() const;
	bool IsNumeric() const;
	bool IsIntegral() const;
	bool IsNested() const;
	bool HasAlias() const;
	const string &GetAlias() const;
	//! The type as SQL spells it, e.g. "INTEGER", "JSON", "STRUCT(a INTEGER)".
	string ToString() const;
	bool operator==(const LogicalType &rhs) const;
	bool operator!=(const LogicalType &rhs) const {
		return !(*this == rhs);
	}

	static constexpr const LogicalTypeId SQLNULL = LogicalTypeId::SQLNULL;
	static constexpr const LogicalTypeId ANY = LogicalTypeId::ANY;
	static constexpr const LogicalTypeId BOOLEAN = LogicalTypeId::BOOLEAN;
	static constexpr const LogicalTypeId TINYINT = LogicalTypeId::TINYINT;
	static constexpr const LogicalTypeId SMALLINT = LogicalTypeId::SMALLINT;
	static constexpr const LogicalTypeId INTEGER = LogicalTypeId::INTEGER;
	static constexpr const LogicalTypeId BIGINT = LogicalTypeId::BIGINT;
	static constexpr const LogicalTypeId UTINYINT = LogicalTypeId::UTINYINT;
	static constexpr const LogicalTypeId USMALLINT = LogicalTypeId::USMALLINT;
	static constexpr const LogicalTypeId UINTEGER = LogicalTypeId::UINTEGER;
	static constexpr const LogicalTypeId UBIGINT = LogicalTypeId::UBIGINT;
	static constexpr const LogicalTypeId FLOAT = LogicalTypeId::FLOAT;
	static constexpr const LogicalTypeId DOUBLE = LogicalTypeId::DOUBLE;
	static constexpr const LogicalTypeId VARCHAR = LogicalTypeId::VARCHAR;
	static constexpr const LogicalTypeId BLOB = LogicalTypeId::BLOB;
	static constexpr const LogicalTypeId INTERVAL = LogicalTypeId::INTERVAL;
	static constexpr const LogicalTypeId TIMESTAMP_TZ = LogicalTypeId::TIMESTAMP_TZ;

	static LogicalType JSON();                                                // NOLINT
	static LogicalType VARIANT();                                             // NOLINT
	static LogicalType STRUCT(child_list_t<LogicalType> children);            // NOLINT
	static LogicalType LIST(const LogicalType &child);                        // NOLINT
	static LogicalType MAP(const LogicalType &key, const LogicalType &value); // NOLINT
	static LogicalType UNION(child_list_t<LogicalType> members);              // NOLINT
	//! A type outside the modelled subset, kept as its SQL text.
	static LogicalType Foreign(LogicalTypeId id, string sql_text);

	//! Composite children: STRUCT fields, UNION members, the LIST element, the MAP key and value.
	const child_list_t<LogicalType> &Children() const;
	//! A foreign type's SQL text (empty for the modelled types).
	const string &ForeignText() const;

private:
	static LogicalType Make(LogicalTypeId id, child_list_t<LogicalType> children, string alias = string(),
	                        string foreign_text = string());

	LogicalTypeId type_id;
	shared_ptr<const ShimTypeInfo> info;
};

struct ShimTypeInfo {
	child_list_t<LogicalType> children;
	string alias;
	string foreign_text;
};

struct StructType {
	static idx_t GetChildCount(const LogicalType &type);
	static const Identifier &GetChildName(const LogicalType &type, idx_t index);
	static const LogicalType &GetChildType(const LogicalType &type, idx_t index);
};

struct ListType {
	static const LogicalType &GetChildType(const LogicalType &type);
};

struct MapType {
	static const LogicalType &KeyType(const LogicalType &type);
	static const LogicalType &ValueType(const LogicalType &type);
};

struct UnionType {
	static idx_t GetMemberCount(const LogicalType &type);
	static const string &GetMemberName(const LogicalType &type, idx_t index);
	static const LogicalType &GetMemberType(const LogicalType &type, idx_t index);
};

//===--------------------------------------------------------------------===//
// Value
//===--------------------------------------------------------------------===//
class ShimForeignValue;

//! A copyable SQL value of the modelled subset (BOOLEAN, the integers, FLOAT, DOUBLE, VARCHAR and
//! JSON, BLOB, TIMESTAMP WITH TIME ZONE, INTERVAL, STRUCT, LIST, MAP, UNION, VARIANT); any other
//! value that arrives from SQL is held as the stable API's own value ("foreign"). Strings and
//! children are shared between copies, so a reference to a string stays valid as long as any copy.
class Value {
public:
	Value() : value_type(LogicalTypeId::SQLNULL), is_null(true) {
	}
	Value(const LogicalType &type_p) : value_type(type_p), is_null(true) { // NOLINT: implicit, like the engine's
	}
	Value(LogicalTypeId id) : Value(LogicalType(id)) { // NOLINT: implicit, like the engine's
	}
	Value(string text);                             // NOLINT: implicit, like the engine's
	Value(const char *text) : Value(string(text)) { // NOLINT: implicit, like the engine's
	}

	const LogicalType &type() const { // NOLINT: the engine's name
		return value_type;
	}
	bool IsNull() const {
		return is_null;
	}
	//! The value as the engine renders it.
	string ToString() const;

	template <class T>
	T GetValue() const;

	//! The engine's DefaultCastAs: a cast by the built-in rules, independent of any session
	//! setting (time zone) or extension-registered cast.
	Value DefaultCastAs(const LogicalType &target_type, bool strict = false) const;
	std::optional<Value> DefaultTryCastAs(const LogicalType &target_type, string *error_message = nullptr,
	                                      bool strict = false) const;

	bool operator==(const Value &rhs) const;
	bool operator!=(const Value &rhs) const {
		return !(*this == rhs);
	}

	static Value BOOLEAN(bool value);                                                                // NOLINT
	static Value TINYINT(int8_t value);                                                              // NOLINT
	static Value SMALLINT(int16_t value);                                                            // NOLINT
	static Value INTEGER(int32_t value);                                                             // NOLINT
	static Value BIGINT(int64_t value);                                                              // NOLINT
	static Value UTINYINT(uint8_t value);                                                            // NOLINT
	static Value USMALLINT(uint16_t value);                                                          // NOLINT
	static Value UINTEGER(uint32_t value);                                                           // NOLINT
	static Value UBIGINT(uint64_t value);                                                            // NOLINT
	static Value FLOAT(float value);                                                                 // NOLINT
	static Value DOUBLE(double value);                                                               // NOLINT
	static Value BLOB(const_data_ptr_t data, idx_t len);                                             // NOLINT
	static Value BLOB_RAW(const string &data);                                                       // NOLINT
	static Value INTERVAL(int32_t months, int32_t days, int64_t micros);                             // NOLINT
	static Value TIMESTAMPTZ(timestamp_tz_t value);                                                  // NOLINT
	static Value STRUCT(child_list_t<Value> values);                                                 // NOLINT
	static Value STRUCT(const LogicalType &type, vector<Value> struct_values);                       // NOLINT
	static Value LIST(const LogicalType &child_type, vector<Value> values);                          // NOLINT
	static Value MAP(const LogicalType &key_type, const LogicalType &value_type, vector<Value> keys, // NOLINT
	                 vector<Value> values);
	static Value UNION(child_list_t<LogicalType> members, uint8_t tag, Value value); // NOLINT

	//! Shim internals, for the accessor classes below and the stable-API bridge.
	const string &StringPayload() const;
	const vector<Value> &ChildValues() const;
	int64_t SignedPayload() const {
		return signed_value;
	}
	uint64_t UnsignedPayload() const {
		return unsigned_value;
	}
	double FloatingPayload() const {
		return floating_value;
	}
	const interval_t &IntervalPayload() const {
		return interval_value;
	}
	uint8_t UnionTag() const {
		return static_cast<uint8_t>(unsigned_value);
	}
	const shared_ptr<const ShimForeignValue> &Foreign() const {
		return foreign;
	}
	static Value FromForeign(LogicalType type, bool is_null, shared_ptr<const ShimForeignValue> foreign);
	static Value VariantOf(Value inner);
	//! The same payload under another type of the same representation (VARCHAR <-> JSON).
	static Value WithType(Value value, LogicalType type);

private:
	LogicalType value_type;
	bool is_null;
	int64_t signed_value = 0;
	uint64_t unsigned_value = 0;
	double floating_value = 0;
	interval_t interval_value;
	shared_ptr<const string> string_value;
	shared_ptr<const vector<Value>> children;
	shared_ptr<const ShimForeignValue> foreign;
};

template <>
bool Value::GetValue() const;
template <>
int8_t Value::GetValue() const;
template <>
int16_t Value::GetValue() const;
template <>
int32_t Value::GetValue() const;
template <>
int64_t Value::GetValue() const;
template <>
uint8_t Value::GetValue() const;
template <>
uint16_t Value::GetValue() const;
template <>
uint32_t Value::GetValue() const;
template <>
uint64_t Value::GetValue() const;
template <>
float Value::GetValue() const;
template <>
double Value::GetValue() const;
template <>
string Value::GetValue() const;
template <>
timestamp_tz_t Value::GetValue() const;
template <>
interval_t Value::GetValue() const;

struct StringValue {
	static const string &Get(const Value &value);
};

struct BooleanValue {
	static bool Get(const Value &value);
};

struct StructValue {
	static const vector<Value> &GetChildren(const Value &value);
};

struct ListValue {
	static const vector<Value> &GetChildren(const Value &value);
};

struct MapValue {
	//! The entries, each a STRUCT(key, value).
	static const vector<Value> &GetChildren(const Value &value);
};

//===--------------------------------------------------------------------===//
// Errors
//===--------------------------------------------------------------------===//
//! An error captured to be rethrown later, as the engine's ErrorData.
class ErrorData {
public:
	//! As the engine's: the type and message are read back from what(); Throw() raises an Exception
	//! of that type and message.
	explicit ErrorData(const std::exception &ex);
	explicit ErrorData(const string &message);

	[[noreturn]] void Throw() const;
	const string &RawMessage() const {
		return raw_message;
	}
	const string &Message() const {
		return message;
	}

	ExceptionType Type() const {
		return type;
	}

private:
	void Parse(const string &text);

	ExceptionType type = ExceptionType::INVALID;
	string raw_message;
	string message;
};

//===--------------------------------------------------------------------===//
// Database, connection, file system and object cache facades
//===--------------------------------------------------------------------===//
class ClientContext;
class DatabaseInstance;
class FileSystem;

//! An entry of the database's object cache.
class ObjectCacheEntry {
public:
	virtual ~ObjectCacheEntry() = default;
	virtual string GetObjectType() = 0;
	virtual optional_idx GetEstimatedCacheMemory() const = 0;
};

//! The object cache of the database the calling thread is bound to.
class ObjectCache {
public:
	explicit ObjectCache(DatabaseInstance &db_p) : db(db_p) {
	}
	static ObjectCache GetObjectCache(ClientContext &context);

	template <class T>
	shared_ptr<T> GetOrCreate(const string &key) {
		auto entry = GetOrCreateEntry(key, []() -> shared_ptr<ObjectCacheEntry> { return make_shared_ptr<T>(); });
		return std::static_pointer_cast<T>(std::move(entry));
	}

private:
	shared_ptr<ObjectCacheEntry> GetOrCreateEntry(const string &key,
	                                              const std::function<shared_ptr<ObjectCacheEntry>()> &create);

	DatabaseInstance &db;
};

struct ShimInstance;

//! The database a connection belongs to. One facade per connection, kept alive with it, so a
//! reference held across function calls (a pager between table-function pulls) stays valid.
class DatabaseInstance {
public:
	explicit DatabaseInstance(shared_ptr<ShimInstance> instance_p);
	~DatabaseInstance();

	static DatabaseInstance &GetDatabase(ClientContext &context);
	ObjectCache GetObjectCache() {
		return ObjectCache(*this);
	}
	//! The stable API's InstanceRef, as an opaque pointer for the bridge.
	ShimInstance &Instance() const {
		return *instance;
	}

private:
	shared_ptr<ShimInstance> instance;
};

namespace FileFlags { // NOLINT: the engine's spelling
static constexpr uint8_t FILE_FLAGS_READ = 1;
} // namespace FileFlags

class FileHandle {
public:
	virtual ~FileHandle() = default;
	virtual int64_t GetFileSize() = 0;
	//! Reads exactly `nr_bytes` at `location`; a short file throws.
	virtual void Read(void *buffer, idx_t nr_bytes, idx_t location) = 0;
};

//! The file system of the calling thread's bound connection.
class FileSystem {
public:
	explicit FileSystem(ClientContext &context_p) : context(context_p) {
	}

	static FileSystem &GetFileSystem(ClientContext &context);
	static string GetWorkingDirectory();
	//! The environment variable's value; empty when unset.
	static string GetEnvVariable(const string &name);

	string JoinPath(const string &a, const string &path);
	//! The last non-empty component of a path.
	string ExtractName(const string &path);
	string ExpandPath(const string &path);
	bool IsPathAbsolute(const string &path);
	bool DirectoryExists(const string &directory);
	bool FileExists(const string &filename);
	bool ListFiles(const string &directory, const std::function<void(const string &, bool)> &callback);
	unique_ptr<FileHandle> OpenFile(const string &path, uint8_t flags);

private:
	ClientContext &context;
};

//! One connection's context. Owned by the connection (shared, so an interrupt check can hold it
//! weakly); the stable-API Context of the call in flight is bound to it per thread, for the
//! duration of each SQL entry point (see ShimCallScope in aws_duckdb_bridge.hpp).
class ClientContext : public std::enable_shared_from_this<ClientContext> {
public:
	explicit ClientContext(shared_ptr<ShimInstance> instance);
	~ClientContext();

	bool TryGetCurrentSetting(const string &key, Value &result) const;
	//! Throws when the bound query was interrupted; a no-op outside a bound call.
	void BlockingInterruptCheck();

	DatabaseInstance &GetDatabase() {
		return db;
	}
	FileSystem &GetFileSystem() {
		return fs;
	}

private:
	DatabaseInstance db;
	FileSystem fs;
};

//===--------------------------------------------------------------------===//
// HTTP: status texts and the retry budget
//===--------------------------------------------------------------------===//
class HTTPUtil;

enum class HTTPStatusCode : uint16_t { INVALID = 0 };

class HTTPUtil {
public:
	static HTTPUtil &Get(DatabaseInstance &db);
	static HTTPStatusCode ToStatusCode(int32_t status_code);
	static string GetStatusMessage(HTTPStatusCode status);
};

//! The retry schedule HTTPRetryBudget reads, with the engine's defaults.
struct HTTPParams {
	explicit HTTPParams(HTTPUtil &) {
	}
	uint64_t retries = 3;
	uint64_t retry_wait_ms = 100;
	float retry_backoff = 4;
	bool retry_quota_throttled = false;
	uint64_t retry_throttled_wait_ms = 0;
};

class HTTPRetryDecision {
	friend class HTTPRetryBudget;

public:
	static HTTPRetryDecision Finish();
	static HTTPRetryDecision Success();
	static HTTPRetryDecision Failure();
	static HTTPRetryDecision Correction();
	static HTTPRetryDecision Retry();
	static HTTPRetryDecision Transient();
	static HTTPRetryDecision Throttled(const string &retry_after = string());

private:
	enum class Type : uint8_t { FINISH, SUCCESS, FAILURE, CORRECTION, RETRY, TRANSIENT, THROTTLED };
	explicit HTTPRetryDecision(Type type_p, string retry_after_p = {})
	    : type(type_p), retry_after(std::move(retry_after_p)) {
	}

	Type type;
	string retry_after;
};

enum class HTTPRetryOutcomeOwner : uint8_t { STATUS, COORDINATOR };

enum class HTTPRetryStopReason : uint8_t { NONE, RETRY_LIMIT, HOST_QUOTA, CORRECTION_LIMIT };

//! The engine's HTTPRetryBudget, reimplemented without the per-host retry quota (the library
//! never binds one): attempt numbering, retry admission (throttles earn extra retries),
//! corrections and the backoff schedule.
class HTTPRetryBudget {
public:
	static constexpr uint64_t MAX_BACKOFF_MS = 20000;
	static constexpr uint64_t THROTTLE_EXTRA_RETRIES = 5;
	static constexpr uint64_t MAX_CORRECTIONS = 4;

	explicit HTTPRetryBudget(const HTTPParams &params, HTTPRetryOutcomeOwner owner = HTTPRetryOutcomeOwner::STATUS);
	HTTPRetryBudget(const HTTPRetryBudget &) = delete;
	HTTPRetryBudget &operator=(const HTTPRetryBudget &) = delete;

	HTTPRetryStopReason Run(const std::function<HTTPRetryDecision()> &attempt);
	uint64_t ThrottledRetries() const {
		return throttled_retries;
	}
	uint64_t RetriesUsed() const {
		return retries_used;
	}
	uint64_t BeginAttempt() {
		return ++attempts;
	}
	uint64_t Corrections() const;
	uint64_t MaxAttempts() const;
	bool InRun() const {
		return run_depth > 0;
	}

	static uint64_t BackoffMs(uint64_t retry_wait_ms, float retry_backoff, uint64_t retry, uint64_t floor_ms,
	                          uint64_t random_value, bool throttled = false);
	static bool TryParseRetryAfterMs(const string &retry_after, uint64_t &delay_ms);

private:
	HTTPRetryStopReason ConsumeAndWait(const HTTPRetryDecision &decision);
	bool AdmitCorrection();
	uint64_t ThrottleExtraRetries() const;
	void RequireCoordinator(const char *what) const;

	const uint64_t retries;
	const uint64_t retry_wait_ms;
	const float retry_backoff;
	const uint64_t retry_throttled_wait_ms;
	const HTTPRetryOutcomeOwner owner;

	uint64_t retries_used = 0;
	uint64_t throttled_retries = 0;
	uint64_t attempts = 0;
	uint64_t corrections_admitted = 0;
	uint64_t run_depth = 0;
};

//===--------------------------------------------------------------------===//
// Checksums
//===--------------------------------------------------------------------===//
//! The engine's MD5 (src/common/crypto/md5.cpp), copied into aws_md5.cpp.
class MD5Context {
public:
	static constexpr idx_t MD5_HASH_LENGTH_BINARY = 16;
	static constexpr idx_t MD5_HASH_LENGTH_TEXT = 32;

	MD5Context();

	void Add(const_data_ptr_t data, idx_t len) {
		MD5Update(data, len);
	}
	void Add(const char *data);
	void Add(string_t string) {
		MD5Update(const_data_ptr_cast(string.GetData()), string.GetSize());
	}
	void Add(const string &data) {
		MD5Update(const_data_ptr_cast(data.c_str()), data.size());
	}

	//! Write the 16-byte (binary) digest to the specified location
	void Finish(data_ptr_t out_digest);
	//! Write the 32-character digest (in hexadecimal format) to the specified location
	void FinishHex(char *out_digest);
	//! Returns the 32-character digest (in hexadecimal format) as a string
	string FinishHex();

private:
	void MD5Update(const_data_ptr_t data, idx_t len);

	uint32_t buf[4];
	uint32_t bits[2];
	unsigned char in[64];
};

//===--------------------------------------------------------------------===//
// Function registration facade
//===--------------------------------------------------------------------===//
// The engine's table and scalar function interfaces as the library's SQL surface
// (aws_sdk_call.cpp, the test functions) is written against them. Vectors and chunks here are
// row buffers of Values; the bridge (aws_duckdb_bridge.cpp) registers the functions with the
// stable API and moves the rows in and out of its chunks.

class FunctionData {
public:
	virtual ~FunctionData() = default;
	template <class TARGET>
	TARGET &Cast() {
		return static_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		return static_cast<const TARGET &>(*this);
	}
};

class TableFunctionData : public FunctionData {};

class GlobalTableFunctionState {
public:
	virtual ~GlobalTableFunctionState() = default;
	template <class TARGET>
	TARGET &Cast() {
		return static_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		return static_cast<const TARGET &>(*this);
	}
};

//! Kept alive by a vector for as long as its data; unused by the row buffers (they copy).
class AuxiliaryDataHolder {
public:
	virtual ~AuxiliaryDataHolder() = default;
	virtual idx_t GetAllocationSize() const {
		return 0;
	}
};

struct count_t { // NOLINT: the engine's name
	explicit count_t(idx_t count_p) : count(count_p) {
	}
	idx_t count;
};

class Vector;

//! FlatVector::GetDataMutable<string_t>(vector)[index] = ...: writes a string cell of the row buffer.
class VectorStringSlot {
public:
	VectorStringSlot(Vector &vector_p, idx_t index_p) : vector(vector_p), index(index_p) {
	}
	VectorStringSlot &operator=(const string_t &value);

private:
	Vector &vector;
	idx_t index;
};

class VectorStringSlots {
public:
	explicit VectorStringSlots(Vector &vector_p) : vector(vector_p) {
	}
	VectorStringSlot operator[](idx_t index) {
		return VectorStringSlot(vector, index);
	}

private:
	Vector &vector;
};

class Vector {
public:
	explicit Vector(const LogicalType &type_p, idx_t capacity = STANDARD_VECTOR_SIZE) : vector_type(type_p) {
		values.reserve(MinValue<idx_t>(capacity, STANDARD_VECTOR_SIZE));
	}

	const LogicalType &GetType() const {
		return vector_type;
	}
	idx_t size() const { // NOLINT: the engine's name
		return values.size();
	}
	void Append(const Value &value) {
		values.push_back(value);
	}
	void SetValue(idx_t index, const Value &value);
	Value GetValue(idx_t index) const;
	//! Every row the same value.
	void Reference(const Value &value, count_t count);

	vector<Value> &Values() {
		return values;
	}
	const vector<Value> &Values() const {
		return values;
	}

private:
	LogicalType vector_type;
	vector<Value> values;
};

struct FlatVector {
	template <class T>
	static VectorStringSlots GetDataMutable(Vector &vector) {
		static_assert(std::is_same<T, string_t>::value, "only string cells are written by pointer");
		return VectorStringSlots(vector);
	}
};

struct StringVector {
	static void AddAuxiliaryData(Vector &, unique_ptr<AuxiliaryDataHolder>) {
	}
};

class DataChunk {
public:
	vector<Vector> data;

	idx_t size() const { // NOLINT: the engine's name
		return count;
	}
	idx_t ColumnCount() const {
		return data.size();
	}
	void SetCardinality(idx_t count_p) {
		count = count_p;
	}
	//! Sets the row count; every column must hold exactly that many rows.
	void CheckCardinality(idx_t count_p);

private:
	idx_t count = 0;
};

struct VectorOperations {
	//! Casts `count` rows of `source` into `result` by DefaultCastAs.
	static void DefaultCast(Vector &source, Vector &result, idx_t count);
};

class ExpressionState {
public:
	explicit ExpressionState(optional_ptr<ClientContext> context_p) : context(context_p) {
	}
	ClientContext &GetContext();

private:
	optional_ptr<ClientContext> context;
};

enum class FunctionStability : uint8_t { CONSISTENT, VOLATILE, CONSISTENT_WITHIN_QUERY };
enum class FunctionNullHandling : uint8_t { DEFAULT_NULL_HANDLING, SPECIAL_HANDLING };

class TypedKwargs {
public:
	void Add(const string &name, const LogicalType &type) {
		entries.emplace_back(name, type);
	}
	vector<pair<string, LogicalType>> entries;
};

class FunctionSignature {
public:
	struct Parameter {
		string name;
		LogicalType type;
		bool positional = true;
		bool has_default = false;
		Value default_value;
	};
	struct KwargsGroup {
		string name;
		vector<pair<string, LogicalType>> entries;
	};

	FunctionSignature() = default;

	FunctionSignature &AddPositionalOnly(const string &name, const LogicalType &type);
	FunctionSignature &AddKeywordOnly(const string &name, const LogicalType &type, const Value &default_value);
	FunctionSignature &WithTypedKwargs(const string &name, const std::function<void(TypedKwargs &)> &configure);
	FunctionSignature &SetReturnType(const LogicalType &type) {
		return_type = type;
		return *this;
	}

	vector<Parameter> parameters;
	vector<KwargsGroup> kwargs;
	LogicalType return_type;
};

//! The named arguments of a table-function call, looked up case-insensitively like the engine's.
class NamedParameterMap : public vector<pair<Identifier, Value>> {
public:
	iterator find(const string &name) {
		return std::find_if(begin(), end(), [&](const value_type &entry) {
			return StringUtil::CIEquals(entry.first.GetIdentifierName(), name);
		});
	}
};

struct TableFunctionBindInput {
	vector<Value> inputs;
	NamedParameterMap named_parameters;
};

struct TableFunctionInitInput {
	optional_ptr<const FunctionData> bind_data;
};

struct TableFunctionInput {
	optional_ptr<const FunctionData> bind_data;
	optional_ptr<GlobalTableFunctionState> global_state;
};

typedef unique_ptr<FunctionData> (*table_function_bind_t)(ClientContext &context, TableFunctionBindInput &input,
                                                          vector<LogicalType> &return_types, vector<Identifier> &names);
typedef unique_ptr<GlobalTableFunctionState> (*table_function_init_global_t)(ClientContext &context,
                                                                             TableFunctionInitInput &input);
typedef void (*table_function_t)(ClientContext &context, TableFunctionInput &data, DataChunk &output);
typedef void (*scalar_function_t)(DataChunk &args, ExpressionState &state, Vector &result);

class TableFunction {
public:
	TableFunction(string name_p, FunctionSignature signature_p, table_function_t function_p,
	              table_function_bind_t bind_p, table_function_init_global_t init_global_p)
	    : name(std::move(name_p)), signature(std::move(signature_p)), function(function_p), bind(bind_p),
	      init_global(init_global_p) {
	}

	string name;
	FunctionSignature signature;
	table_function_t function;
	table_function_bind_t bind;
	table_function_init_global_t init_global;
};

class ScalarFunction {
public:
	ScalarFunction(string name_p, FunctionSignature signature_p, scalar_function_t function_p)
	    : name(std::move(name_p)), signature(std::move(signature_p)), function(function_p) {
	}
	ScalarFunction(vector<LogicalType> arguments, LogicalType return_type, scalar_function_t function_p)
	    : ScalarFunction(string(), std::move(arguments), std::move(return_type), function_p) {
	}
	ScalarFunction(string name_p, vector<LogicalType> arguments, LogicalType return_type, scalar_function_t function_p);

	void SetStability(FunctionStability stability_p) {
		stability = stability_p;
	}
	void SetFallible() {
		fallible = true;
	}
	void SetNullHandling(FunctionNullHandling null_handling_p) {
		null_handling = null_handling_p;
	}

	string name;
	FunctionSignature signature;
	scalar_function_t function;
	FunctionStability stability = FunctionStability::CONSISTENT;
	FunctionNullHandling null_handling = FunctionNullHandling::DEFAULT_NULL_HANDLING;
	bool fallible = false;
};

class TableFunctionSet {
public:
	explicit TableFunctionSet(string name_p) : name(std::move(name_p)) {
	}
	void AddFunction(TableFunction function) {
		functions.push_back(std::move(function));
	}
	string name;
	vector<TableFunction> functions;
};

class ScalarFunctionSet {
public:
	explicit ScalarFunctionSet(string name_p) : name(std::move(name_p)) {
	}
	void AddFunction(ScalarFunction function) {
		if (function.name.empty()) {
			function.name = name;
		}
		functions.push_back(std::move(function));
	}
	string name;
	vector<ScalarFunction> functions;
};

struct ShimFunctionDocs {
	string description;
	string example;
	string category;
};

struct CreateTableFunctionInfo {
	TableFunctionSet functions;
	ShimFunctionDocs docs;
};

struct CreateScalarFunctionInfo {
	ScalarFunctionSet functions;
	ShimFunctionDocs docs;
};

//! Collects what the library registers; the bridge hands it to the stable API's Extension.
class ExtensionLoader {
public:
	void RegisterFunction(CreateTableFunctionInfo info) {
		table_functions.push_back(std::move(info));
	}
	void RegisterFunction(CreateScalarFunctionInfo info) {
		scalar_functions.push_back(std::move(info));
	}

	vector<CreateTableFunctionInfo> table_functions;
	vector<CreateScalarFunctionInfo> scalar_functions;
};

} // namespace duckdb_aws_shim

//===--------------------------------------------------------------------===//
// The vocabulary, under the engine's names
//===--------------------------------------------------------------------===//
namespace duckdb {

using duckdb_aws_shim::child_list_t;
using duckdb_aws_shim::const_char_ptr_cast;
using duckdb_aws_shim::const_data_ptr_cast;
using duckdb_aws_shim::const_data_ptr_t;
using duckdb_aws_shim::data_ptr_cast;
using duckdb_aws_shim::data_ptr_t;
using duckdb_aws_shim::data_t;
using duckdb_aws_shim::idx_t;
using duckdb_aws_shim::lock_guard;
using duckdb_aws_shim::make_shared_ptr;
using duckdb_aws_shim::make_uniq;
using duckdb_aws_shim::MaxValue;
using duckdb_aws_shim::MinValue;
using duckdb_aws_shim::NumericCast;
using duckdb_aws_shim::STANDARD_VECTOR_SIZE;
using duckdb_aws_shim::unique_lock;
using duckdb_aws_shim::UnsafeNumericCast;
using std::make_pair;
using std::map;
using std::mutex;
using std::pair;
using std::set;
using std::shared_ptr;
using std::string;
using std::to_string;
using std::unique_ptr;
using std::unordered_map;
using std::unordered_set;
using std::vector;
using std::weak_ptr;

template <class T>
using optional_ptr = duckdb_aws_shim::optional_ptr<T>;
template <class T>
using NumericLimits = duckdb_aws_shim::NumericLimits<T>;
template <class T>
using case_insensitive_map_t = duckdb_aws_shim::case_insensitive_map_t<T>;
using case_insensitive_set_t = duckdb_aws_shim::case_insensitive_set_t;

using optional_idx = duckdb_aws_shim::optional_idx;
using DConstants = duckdb_aws_shim::DConstants;
using ExceptionType = duckdb_aws_shim::ExceptionType;
using Exception = duckdb_aws_shim::Exception;
using InvalidInputException = duckdb_aws_shim::InvalidInputException;
using NotImplementedException = duckdb_aws_shim::NotImplementedException;
using InternalException = duckdb_aws_shim::InternalException;
using IOException = duckdb_aws_shim::IOException;
using PermissionException = duckdb_aws_shim::PermissionException;
using InvalidConfigurationException = duckdb_aws_shim::InvalidConfigurationException;
using ConversionException = duckdb_aws_shim::ConversionException;
using BinderException = duckdb_aws_shim::BinderException;
using OutOfRangeException = duckdb_aws_shim::OutOfRangeException;
using string_t = duckdb_aws_shim::string_t;
using StringUtil = duckdb_aws_shim::StringUtil;
using Blob = duckdb_aws_shim::Blob;
using Utf8Proc = duckdb_aws_shim::Utf8Proc;
using OutputStream = duckdb_aws_shim::OutputStream;
using Printer = duckdb_aws_shim::Printer;
using MiniZStream = duckdb_aws_shim::MiniZStream;
using timestamp_t = duckdb_aws_shim::timestamp_t;
using timestamp_tz_t = duckdb_aws_shim::timestamp_tz_t;
using interval_t = duckdb_aws_shim::interval_t;
using Interval = duckdb_aws_shim::Interval;
using Timestamp = duckdb_aws_shim::Timestamp;
using UUID = duckdb_aws_shim::UUID;
using LogicalTypeId = duckdb_aws_shim::LogicalTypeId;
using Identifier = duckdb_aws_shim::Identifier;
using LogicalType = duckdb_aws_shim::LogicalType;
using StructType = duckdb_aws_shim::StructType;
using ListType = duckdb_aws_shim::ListType;
using MapType = duckdb_aws_shim::MapType;
using UnionType = duckdb_aws_shim::UnionType;
using Value = duckdb_aws_shim::Value;
using StringValue = duckdb_aws_shim::StringValue;
using BooleanValue = duckdb_aws_shim::BooleanValue;
using StructValue = duckdb_aws_shim::StructValue;
using ListValue = duckdb_aws_shim::ListValue;
using MapValue = duckdb_aws_shim::MapValue;
using ErrorData = duckdb_aws_shim::ErrorData;
using ObjectCacheEntry = duckdb_aws_shim::ObjectCacheEntry;
using ObjectCache = duckdb_aws_shim::ObjectCache;
using DatabaseInstance = duckdb_aws_shim::DatabaseInstance;
using FileHandle = duckdb_aws_shim::FileHandle;
using FileSystem = duckdb_aws_shim::FileSystem;
using ClientContext = duckdb_aws_shim::ClientContext;
namespace FileFlags = duckdb_aws_shim::FileFlags;
using HTTPUtil = duckdb_aws_shim::HTTPUtil;
using HTTPStatusCode = duckdb_aws_shim::HTTPStatusCode;
using HTTPParams = duckdb_aws_shim::HTTPParams;
using HTTPRetryDecision = duckdb_aws_shim::HTTPRetryDecision;
using HTTPRetryOutcomeOwner = duckdb_aws_shim::HTTPRetryOutcomeOwner;
using HTTPRetryStopReason = duckdb_aws_shim::HTTPRetryStopReason;
using HTTPRetryBudget = duckdb_aws_shim::HTTPRetryBudget;
using MD5Context = duckdb_aws_shim::MD5Context;
using FunctionData = duckdb_aws_shim::FunctionData;
using TableFunctionData = duckdb_aws_shim::TableFunctionData;
using GlobalTableFunctionState = duckdb_aws_shim::GlobalTableFunctionState;
using AuxiliaryDataHolder = duckdb_aws_shim::AuxiliaryDataHolder;
using count_t = duckdb_aws_shim::count_t;
using Vector = duckdb_aws_shim::Vector;
using FlatVector = duckdb_aws_shim::FlatVector;
using StringVector = duckdb_aws_shim::StringVector;
using DataChunk = duckdb_aws_shim::DataChunk;
using VectorOperations = duckdb_aws_shim::VectorOperations;
using ExpressionState = duckdb_aws_shim::ExpressionState;
using FunctionStability = duckdb_aws_shim::FunctionStability;
using FunctionNullHandling = duckdb_aws_shim::FunctionNullHandling;
using TypedKwargs = duckdb_aws_shim::TypedKwargs;
using FunctionSignature = duckdb_aws_shim::FunctionSignature;
using TableFunctionBindInput = duckdb_aws_shim::TableFunctionBindInput;
using TableFunctionInitInput = duckdb_aws_shim::TableFunctionInitInput;
using TableFunctionInput = duckdb_aws_shim::TableFunctionInput;
using TableFunction = duckdb_aws_shim::TableFunction;
using ScalarFunction = duckdb_aws_shim::ScalarFunction;
using TableFunctionSet = duckdb_aws_shim::TableFunctionSet;
using ScalarFunctionSet = duckdb_aws_shim::ScalarFunctionSet;
using CreateTableFunctionInfo = duckdb_aws_shim::CreateTableFunctionInfo;
using CreateScalarFunctionInfo = duckdb_aws_shim::CreateScalarFunctionInfo;
using ExtensionLoader = duckdb_aws_shim::ExtensionLoader;

} // namespace duckdb
