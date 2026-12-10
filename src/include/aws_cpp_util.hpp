#pragma once

#include "duckdb_cpp.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

//! Small helpers standing in for the engine utilities (StringUtil,
//! StringUtil::Format, ErrorData, UUID, Value constructors) that the stable C++
//! API does not offer.
namespace duckdb_aws {

using namespace duckdb::cxx;
using std::string;
using std::to_string;
using std::vector;

namespace detail {

inline std::string FormatArgument(const std::string &value) { return value; }
inline std::string FormatArgument(std::string_view value) {
  return std::string(value);
}
inline std::string FormatArgument(const char *value) {
  return value ? std::string(value) : std::string("(null)");
}
inline std::string FormatArgument(char *value) {
  return FormatArgument(static_cast<const char *>(value));
}
inline std::string FormatArgument(bool value) { return value ? "1" : "0"; }
template <class T> inline std::string FormatArgument(const T &value) {
  static_assert(std::is_arithmetic<T>::value || std::is_enum<T>::value,
                "unsupported Format argument");
  if constexpr (std::is_enum<T>::value) {
    return std::to_string(static_cast<int64_t>(value));
  } else {
    return std::to_string(value);
  }
}

inline std::string FormatInternal(const std::string &format,
                                  const std::vector<std::string> &arguments) {
  std::string result;
  size_t next_argument = 0;
  for (size_t i = 0; i < format.size(); i++) {
    char c = format[i];
    if (c != '%' || i + 1 >= format.size()) {
      result += c;
      continue;
    }
    if (format[i + 1] == '%') {
      result += '%';
      i++;
      continue;
    }
    // skip flags, width, precision and length modifiers up to the conversion
    // character
    size_t j = i + 1;
    while (j < format.size() &&
           std::strchr("sdiufFeEgGxXcp", format[j]) == nullptr) {
      j++;
    }
    if (j >= format.size()) {
      result += format.substr(i);
      break;
    }
    if (next_argument < arguments.size()) {
      result += arguments[next_argument++];
    }
    i = j;
  }
  return result;
}

} // namespace detail

//! printf-style formatting the way the engine's exception constructors do it:
//! every conversion takes the next argument rendered as text, so `%s` and `%d`
//! both accept numbers and strings.
template <class... ARGS>
std::string Format(const std::string &format, const ARGS &...arguments) {
  return detail::FormatInternal(
      format, std::vector<std::string>{detail::FormatArgument(arguments)...});
}

//===--------------------------------------------------------------------===//
// Strings
//===--------------------------------------------------------------------===//

inline std::string Lower(std::string value) {
  for (auto &c : value) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return value;
}

inline char CharacterToLower(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool CharacterIsDigit(char c) { return c >= '0' && c <= '9'; }

inline bool CIEquals(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  for (size_t i = 0; i < left.size(); i++) {
    if (CharacterToLower(left[i]) != CharacterToLower(right[i])) {
      return false;
    }
  }
  return true;
}

inline bool StartsWith(std::string_view str, std::string_view prefix) {
  return prefix.size() <= str.size() && str.substr(0, prefix.size()) == prefix;
}

inline bool CIStartsWith(std::string_view str, std::string_view prefix) {
  return prefix.size() <= str.size() &&
         CIEquals(str.substr(0, prefix.size()), prefix);
}

inline bool EndsWith(std::string_view str, std::string_view suffix) {
  return suffix.size() <= str.size() &&
         str.substr(str.size() - suffix.size()) == suffix;
}

inline bool Contains(std::string_view haystack, std::string_view needle) {
  return haystack.find(needle) != std::string_view::npos;
}

//! Splits like the engine's StringUtil::Split(str, char): empty items between
//! delimiters are kept, a trailing one is not.
inline std::vector<std::string> Split(const std::string &str, char delimiter) {
  std::stringstream ss(str);
  std::vector<std::string> lines;
  std::string temp;
  while (std::getline(ss, temp, delimiter)) {
    lines.push_back(temp);
  }
  return lines;
}

inline std::string Join(const std::vector<std::string> &input,
                        const std::string &separator) {
  std::string result;
  for (size_t i = 0; i < input.size(); i++) {
    if (i > 0) {
      result += separator;
    }
    result += input[i];
  }
  return result;
}

inline std::string Replace(std::string source, const std::string &from,
                           const std::string &to) {
  if (from.empty()) {
    return source;
  }
  size_t start_pos = 0;
  while ((start_pos = source.find(from, start_pos)) != std::string::npos) {
    source.replace(start_pos, from.length(), to);
    start_pos += to.length();
  }
  return source;
}

//! The message of an error without the "<Type> Error: " prefix, as the engine's
//! ErrorData(ex).RawMessage() gives it.
inline std::string RawMessage(const std::exception &ex) {
  if (auto duckdb_ex = dynamic_cast<const Exception *>(&ex)) {
    if (!duckdb_ex->GetRawMessage().empty()) {
      return duckdb_ex->GetRawMessage();
    }
  }
  return ex.what();
}

namespace detail {

//! The engine's name of the type of an error the extension threw itself, which
//! carries no "<Type> Error: " prefix
inline const char *ExceptionTypeName(const Exception &ex) {
  if (dynamic_cast<const IOException *>(&ex)) {
    return "IO";
  }
  if (dynamic_cast<const InvalidInputException *>(&ex)) {
    return "Invalid Input";
  }
  if (dynamic_cast<const InvalidConfigurationException *>(&ex)) {
    return "Invalid Configuration";
  }
  if (dynamic_cast<const NotImplementedException *>(&ex)) {
    return "Not implemented";
  }
  if (dynamic_cast<const PermissionException *>(&ex)) {
    return "Permission";
  }
  if (dynamic_cast<const BinderException *>(&ex)) {
    return "Binder";
  }
  if (dynamic_cast<const InternalException *>(&ex)) {
    return "INTERNAL";
  }
  if (dynamic_cast<const OutOfRangeException *>(&ex)) {
    return "Out of Range";
  }
  if (dynamic_cast<const ConversionException *>(&ex)) {
    return "Conversion";
  }
  if (dynamic_cast<const InterruptException *>(&ex)) {
    return "INTERRUPT";
  }
  if (dynamic_cast<const MissingExtensionException *>(&ex)) {
    return "Missing Extension";
  }
  if (dynamic_cast<const OutOfMemoryException *>(&ex)) {
    return "Out of Memory";
  }
  if (dynamic_cast<const FileNotFoundException *>(&ex)) {
    return "File Not Found";
  }
  if (dynamic_cast<const DataCorruptionException *>(&ex)) {
    return "Data Corruption";
  }
  return "Invalid";
}

//! A JSON string literal, escaped the way the engine's JSON writer escapes it
inline std::string JSONString(const std::string &text) {
  static constexpr const char *HEX = "0123456789ABCDEF";
  std::string result = "\"";
  for (char c : text) {
    auto byte = static_cast<unsigned char>(c);
    switch (c) {
    case '"':
      result += "\\\"";
      break;
    case '\\':
      result += "\\\\";
      break;
    case '\b':
      result += "\\b";
      break;
    case '\f':
      result += "\\f";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (byte < 0x20) {
        result += "\\u00";
        result += HEX[byte >> 4];
        result += HEX[byte & 0xF];
      } else {
        result += c;
      }
    }
  }
  return result + "\"";
}

} // namespace detail

//! The text of an error as the engine's exceptions report it from `what()`: a
//! JSON object of its type and message. Errors that are not DuckDB's report
//! their own `what()`.
inline std::string EngineErrorText(const std::exception &ex) {
  auto duckdb_ex = dynamic_cast<const Exception *>(&ex);
  if (!duckdb_ex) {
    return ex.what();
  }
  std::string type = detail::ExceptionTypeName(*duckdb_ex);
  std::string message = ex.what();
  auto &raw = duckdb_ex->GetRawMessage();
  static constexpr const char *SEPARATOR = " Error: ";
  auto separator_length = std::strlen(SEPARATOR);
  if (!raw.empty() && message.size() >= raw.size() + separator_length &&
      EndsWith(message, raw) &&
      message.compare(message.size() - raw.size() - separator_length,
                      separator_length, SEPARATOR) == 0) {
    // the error came through the API, which prefixes the engine's name of its
    // type
    type = message.substr(0, message.size() - raw.size() - separator_length);
    message = raw;
  }
  return "{\"exception_type\":" + detail::JSONString(type) +
         ",\"exception_message\":" + detail::JSONString(message) + "}";
}

//! A random version-4 UUID in its canonical lower-case text form, as
//! UUID::ToString(UUID::GenerateRandomUUID()) gives.
inline std::string RandomUUIDString() {
  static thread_local std::mt19937_64 engine{std::random_device{}()};
  uint64_t upper = engine();
  uint64_t lower = engine();
  upper = (upper & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
  lower = (lower & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
  static constexpr const char *HEX = "0123456789abcdef";
  std::string result;
  auto append = [&](uint64_t value, int from_nibble, int to_nibble) {
    for (int i = from_nibble; i < to_nibble; i++) {
      result += HEX[(value >> (60 - 4 * i)) & 0xF];
    }
  };
  append(upper, 0, 8);
  result += '-';
  append(upper, 8, 12);
  result += '-';
  append(upper, 12, 16);
  result += '-';
  append(lower, 0, 4);
  result += '-';
  append(lower, 4, 16);
  return result;
}

//===--------------------------------------------------------------------===//
// Values
//===--------------------------------------------------------------------===//

inline LogicalType VarcharType(Factory &factory) {
  return factory.ParseType("VARCHAR");
}

inline LogicalType VarcharMapType(Factory &factory) {
  return factory.ParseType("MAP(VARCHAR, VARCHAR)");
}

inline Value VarcharValue(Factory &factory, std::string_view value) {
  return Value::Create(factory, varchar_t(value));
}

inline Value NullValue(Factory &factory, std::string_view type = "VARCHAR") {
  return Value::CreateNull(factory, factory.ParseType(type));
}

inline Value OptionalVarchar(Factory &factory,
                             const std::optional<std::string> &value) {
  return value ? VarcharValue(factory, *value) : NullValue(factory);
}

//! A VARCHAR value, or NULL for the empty string.
inline Value VarcharOrNull(Factory &factory, const std::string &value) {
  return value.empty() ? NullValue(factory) : VarcharValue(factory, value);
}

inline Value BoolValue(Factory &factory, bool value) {
  return Value::Create(factory, value);
}

inline Value BigIntValue(Factory &factory, int64_t value) {
  return Value::Create(factory, value);
}

//! The text of a VARCHAR value, which must not be NULL.
inline std::string GetString(const Value &value) {
  return std::string(value.Get<varchar_t>());
}

//! A MAP(VARCHAR, VARCHAR), with NULL values where the entry has none. Typed
//! even when empty or all-NULL.
inline Value
VarcharMap(Factory &factory,
           const std::vector<std::pair<std::string, std::optional<std::string>>>
               &entries) {
  if (entries.empty()) {
    return Value::CreateMap(factory, VarcharType(factory),
                            VarcharType(factory));
  }
  std::vector<std::pair<Value, Value>> values;
  values.reserve(entries.size());
  for (auto &entry : entries) {
    values.emplace_back(VarcharValue(factory, entry.first),
                        OptionalVarchar(factory, entry.second));
  }
  return Value::CreateMap(factory, values);
}

inline Value VarcharList(Factory &factory,
                         const std::vector<std::string> &items) {
  if (items.empty()) {
    return Value::CreateList(factory, VarcharType(factory));
  }
  std::vector<Value> values;
  values.reserve(items.size());
  for (auto &item : items) {
    values.push_back(VarcharValue(factory, item));
  }
  return Value::CreateList(factory, values);
}

//! The (key, value) entries of a MAP value; none for NULL.
inline std::vector<std::pair<Value, Value>> MapEntries(const Value &map) {
  std::vector<std::pair<Value, Value>> result;
  if (map.IsNull()) {
    return result;
  }
  auto count = map.GetChildCount();
  for (idx_t i = 0; i + 1 < count; i += 2) {
    result.emplace_back(map.GetChild(i), map.GetChild(i + 1));
  }
  return result;
}

//! The elements of a LIST value; none for NULL.
inline std::vector<Value> ListElements(const Value &list) {
  std::vector<Value> result;
  if (list.IsNull()) {
    return result;
  }
  auto count = list.GetChildCount();
  for (idx_t i = 0; i < count; i++) {
    result.push_back(list.GetChild(i));
  }
  return result;
}

//===--------------------------------------------------------------------===//
// Function arguments and output
//===--------------------------------------------------------------------===//

//! The value of a named argument, or nothing when the call did not pass it.
inline std::optional<Value> NamedArgument(FunctionBindInput &input,
                                          const std::string &name) {
  auto index = input.FindArg(name);
  if (!index) {
    return std::nullopt;
  }
  return input.GetConstantArgument(*index);
}

//! The column of an output chunk, sized to hold `row`: cells can only be
//! written within a vector's size.
inline Vector OutputVector(DataChunk &chunk, idx_t column, idx_t row) {
  auto vector = chunk.GetVector(column);
  if (row >= vector.GetSize()) {
    vector.SetSize(row + 1);
  }
  return vector;
}

//! Writes a value into one cell of an output chunk.
inline void SetOutput(DataChunk &chunk, idx_t column, idx_t row,
                      const Value &value) {
  OutputVector(chunk, column, row).SetValue(row, value);
}

//! Writes a NULL into one cell of an output chunk.
inline void SetOutputNull(DataChunk &chunk, idx_t column, idx_t row) {
  OutputVector(chunk, column, row).SetNull(row);
}

//! Gives an output chunk its row count, sizing every column alike.
inline void SetOutputSize(DataChunk &chunk, idx_t count) {
  for (idx_t column = 0; column < chunk.GetVectorCount(); column++) {
    chunk.GetVector(column).SetSize(count);
  }
}

//===--------------------------------------------------------------------===//
// Parallel fan-out
//===--------------------------------------------------------------------===//

//! Runs task(0) .. task(count - 1) concurrently, one thread each, and waits for
//! all of them. Tasks must not throw: each captures its own error. A thread
//! that cannot be started runs its task on the calling thread instead.
inline void RunInParallel(idx_t count, const std::function<void(idx_t)> &task) {
  std::vector<std::thread> threads;
  threads.reserve(count);
  for (idx_t i = 0; i < count; i++) {
    try {
      threads.emplace_back(task, i);
    } catch (const std::system_error &) {
      task(i);
    }
  }
  for (auto &thread : threads) {
    thread.join();
  }
}

//===--------------------------------------------------------------------===//
// Internal SQL
//===--------------------------------------------------------------------===//

//! The rows of a fully materialized query result, row-major.
using QueryRows = std::vector<std::vector<Value>>;

//! Runs `sql` on a new auto-commit connection of the context's database and
//! materializes every row, as the engine's `Connection(db).Query(sql)` did. Any
//! failure is rethrown as "<callback> failed: <error>".
inline QueryRows RunSQL(const Context &context, const std::string &sql,
                        const char *callback) {
  try {
    auto connection = context.Connect();
    auto result = connection.Execute(sql);
    QueryRows rows;
    while (true) {
      auto chunk = result.FetchChunk();
      if (!chunk) {
        break;
      }
      auto count = chunk.GetRowCount();
      if (count == 0) {
        break;
      }
      auto columns = chunk.GetVectorCount();
      for (idx_t row = 0; row < count; row++) {
        std::vector<Value> values;
        values.reserve(columns);
        for (idx_t col = 0; col < columns; col++) {
          values.push_back(chunk.GetVector(col).GetValue(row));
        }
        rows.push_back(std::move(values));
      }
    }
    return rows;
  } catch (const std::exception &ex) {
    throw IOException(Format("%s failed: %s", callback, ex.what()));
  }
}

//! One cell of a materialized result; out of range throws as the engine's
//! bounds-checked vector did.
inline const Value &ResultCell(const QueryRows &rows, idx_t row, idx_t column) {
  if (row >= rows.size()) {
    throw InternalException(
        Format("Attempted to access index %d within vector of size %d", row,
               static_cast<idx_t>(rows.size())));
  }
  if (column >= rows[row].size()) {
    throw InternalException(
        Format("Attempted to access index %d within vector of size %d", column,
               static_cast<idx_t>(rows[row].size())));
  }
  return rows[row][column];
}

//! Copies the next chunk's worth of `rows` (from `cursor`) into `output`, one
//! output column per result column.
inline void EmitRows(const QueryRows &rows, idx_t &cursor, DataChunk &output) {
  idx_t to_emit = std::min<idx_t>(rows.size() - cursor, output.GetCapacity());
  auto columns = output.GetVectorCount();
  for (idx_t i = 0; i < to_emit; i++) {
    for (idx_t col = 0; col < columns; col++) {
      SetOutput(output, col, i, ResultCell(rows, cursor + i, col));
    }
  }
  SetOutputSize(output, to_emit);
  cursor += to_emit;
}

//! A string as a SQL literal, as the engine's Value(str).ToSQLString() gives
//! it.
inline std::string SqlLiteral(Factory &factory, const std::string &value) {
  return VarcharValue(factory, value).ToSQLString();
}

//! 12 random hex characters, as the first 8 + next 4 hex digits of a random
//! UUID.
inline std::string ShortRandHex() {
  auto uuid_str = RandomUUIDString();
  return uuid_str.substr(0, 8) + uuid_str.substr(9, 4);
}

//! Case-insensitive lookup of a key in a MAP(VARCHAR, VARCHAR); "" when the
//! map, the key or its value is NULL/absent.
inline std::string MapLookup(const Value &map, const std::string &key) {
  for (auto &entry : MapEntries(map)) {
    if (!entry.first.IsNull() && CIEquals(GetString(entry.first), key)) {
      return entry.second.IsNull() ? std::string() : GetString(entry.second);
    }
  }
  return std::string();
}

} // namespace duckdb_aws
