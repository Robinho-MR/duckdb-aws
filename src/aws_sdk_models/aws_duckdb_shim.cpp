//! The engine vocabulary of the aws_sdk_models library, for a build on the stable C++ API
//! (aws_duckdb_shim.hpp explains why). This file holds everything that does not need the stable
//! API: strings, formatting, base64, the native value model, the default timestamp parse, the
//! HTTP retry budget. The parts that do are in aws_duckdb_shim_cxx.cpp.
//!
//! Where a function reimplements an engine one, it follows the engine's source (named in its
//! comment) so results and error texts stay the same.

#include "aws_duckdb_shim_internal.hpp"

#include <cerrno>
#include <cstdarg>
#include <cinttypes>
#include <cstdlib>
#include <iostream>
#include <random>
#include <sstream>
#include <thread>

#include <zlib.h>

namespace duckdb_aws_shim {

void ThrowNullOptionalPtr() {
	throw InternalException("Attempting to dereference an optional pointer that is not set");
}

idx_t optional_idx::GetIndex() const {
	if (!IsValid()) {
		throw InternalException("Attempting to get the index of an optional_idx that is not set");
	}
	return index;
}

//===--------------------------------------------------------------------===//
// Exceptions
//===--------------------------------------------------------------------===//
const char *ExceptionTypeName(ExceptionType type) {
	// Exception::ExceptionTypeToString
	switch (type) {
	case ExceptionType::OUT_OF_RANGE:
		return "Out of Range";
	case ExceptionType::CONVERSION:
		return "Conversion";
	case ExceptionType::INVALID_INPUT:
		return "Invalid Input";
	case ExceptionType::NOT_IMPLEMENTED:
		return "Not implemented";
	case ExceptionType::BINDER:
		return "Binder";
	case ExceptionType::IO:
		return "IO";
	case ExceptionType::PERMISSION:
		return "Permission";
	case ExceptionType::INVALID_CONFIGURATION:
		return "Invalid Configuration";
	case ExceptionType::INTERRUPT:
		return "INTERRUPT";
	case ExceptionType::INTERNAL:
		return "INTERNAL";
	case ExceptionType::OUT_OF_MEMORY:
		return "Out of Memory";
	default:
		return "Invalid";
	}
}

namespace internal {

static string JSONString(const string &text) {
	// The escaping of the engine's JSON writer (StringUtil::ExceptionToJSONMap).
	static constexpr const char *HEX = "0123456789ABCDEF";
	string result = "\"";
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

string ExceptionJSON(ExceptionType type, const string &message) {
	return "{\"exception_type\":" + JSONString(ExceptionTypeName(type)) +
	       ",\"exception_message\":" + JSONString(message) + "}";
}

} // namespace internal

Exception::Exception(ExceptionType type_p, const string &message)
    : type(type_p), raw_message(message), json_message(internal::ExceptionJSON(type_p, message)) {
}

//===--------------------------------------------------------------------===//
// Formatting
//===--------------------------------------------------------------------===//
static string FormatWithSpec(const string &spec, const char *length, int conversion, ...) {
	string format = spec + length + static_cast<char>(conversion);
	char buffer[512];
	va_list args;
	va_start(args, conversion);
	auto written = vsnprintf(buffer, sizeof(buffer), format.c_str(), args);
	va_end(args);
	if (written < 0) {
		return string();
	}
	if (static_cast<size_t>(written) < sizeof(buffer)) {
		return string(buffer, static_cast<size_t>(written));
	}
	string result(static_cast<size_t>(written) + 1, '\0');
	va_start(args, conversion);
	vsnprintf(&result[0], result.size(), format.c_str(), args);
	va_end(args);
	result.resize(static_cast<size_t>(written));
	return result;
}

string FormatMessage(const string &format, const vector<FormatArgument> &arguments) {
	// StringUtil::Format (duckdb_fmt::sprintf): each conversion takes the next argument.
	string result;
	idx_t next_argument = 0;
	for (idx_t i = 0; i < format.size(); i++) {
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
		// flags, width and precision
		idx_t j = i + 1;
		while (j < format.size() && std::strchr("-+ #0", format[j])) {
			j++;
		}
		while (j < format.size() && (StringUtil::CharacterIsDigit(format[j]) || format[j] == '.')) {
			j++;
		}
		string spec = format.substr(i, j - i);
		// length modifiers carry no meaning here: the argument knows its own width
		while (j < format.size() && std::strchr("hlLqjzt", format[j])) {
			j++;
		}
		if (j >= format.size() || next_argument >= arguments.size()) {
			result += format.substr(i, j + 1 - i);
			i = j;
			continue;
		}
		char conversion = format[j];
		auto &argument = arguments[next_argument++];
		bool integer_conversion = std::strchr("diouxXc", conversion) != nullptr;
		bool float_conversion = std::strchr("fFeEgGaA", conversion) != nullptr;
		switch (argument.kind) {
		case FormatArgument::Kind::STRING:
			if (conversion == 's' && spec.size() > 1) {
				result += FormatWithSpec(spec, "", 's', argument.string_value.c_str());
			} else {
				result += argument.string_value;
			}
			break;
		case FormatArgument::Kind::SIGNED:
			if (float_conversion) {
				result += FormatWithSpec(spec, "", conversion, static_cast<double>(argument.signed_value));
			} else if (conversion == 'd' || conversion == 'i') {
				result += FormatWithSpec(spec, "ll", 'd', static_cast<long long>(argument.signed_value));
			} else if (integer_conversion && conversion != 'c') {
				result +=
				    FormatWithSpec(spec, "ll", conversion, static_cast<unsigned long long>(argument.signed_value));
			} else {
				result += std::to_string(argument.signed_value);
			}
			break;
		case FormatArgument::Kind::UNSIGNED:
			if (float_conversion) {
				result += FormatWithSpec(spec, "", conversion, static_cast<double>(argument.unsigned_value));
			} else if (conversion == 'd' || conversion == 'i') {
				result += FormatWithSpec(spec, "ll", 'u', static_cast<unsigned long long>(argument.unsigned_value));
			} else if (integer_conversion && conversion != 'c') {
				result +=
				    FormatWithSpec(spec, "ll", conversion, static_cast<unsigned long long>(argument.unsigned_value));
			} else {
				result += std::to_string(argument.unsigned_value);
			}
			break;
		case FormatArgument::Kind::FLOATING:
			if (float_conversion) {
				result += FormatWithSpec(spec, "", conversion, argument.floating_value);
			} else {
				result += internal::RenderDouble(argument.floating_value);
			}
			break;
		}
		i = j;
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Strings
//===--------------------------------------------------------------------===//
uint64_t CaseInsensitiveStringHashFunction::operator()(const string &str) const {
	return StringUtil::CIHash(str);
}

bool CaseInsensitiveStringEquality::operator()(const string &a, const string &b) const {
	return StringUtil::CIEquals(a, b);
}

string StringUtil::Lower(const string &str) {
	string copy(str);
	for (auto &c : copy) {
		c = CharacterToLower(c);
	}
	return copy;
}

string StringUtil::Upper(const string &str) {
	string copy(str);
	for (auto &c : copy) {
		c = CharacterToUpper(c);
	}
	return copy;
}

bool StringUtil::CIEquals(const string &l1, const string &l2) {
	if (l1.size() != l2.size()) {
		return false;
	}
	for (idx_t c = 0; c < l1.size(); c++) {
		if (CharacterToLower(l1[c]) != CharacterToLower(l2[c])) {
			return false;
		}
	}
	return true;
}

bool StringUtil::CILessThan(const string &s1, const string &s2) {
	const idx_t length = MinValue<idx_t>(s1.length(), s2.length());
	for (idx_t i = 0; i < length; i++) {
		const auto u1 = static_cast<unsigned char>(CharacterToUpper(s1[i]));
		const auto u2 = static_cast<unsigned char>(CharacterToUpper(s2[i]));
		if (u1 != u2) {
			return u1 < u2;
		}
	}
	return s1.length() < s2.length();
}

uint64_t StringUtil::CIHash(const string &str) {
	// Jenkins one-at-a-time over the lower-cased bytes, as the engine's CIHash
	uint32_t hash = 0;
	for (auto c : str) {
		hash += static_cast<uint32_t>(static_cast<uint8_t>(CharacterToLower(c)));
		hash += hash << 10;
		hash ^= hash >> 6;
	}
	hash += hash << 3;
	hash ^= hash >> 11;
	hash += hash << 15;
	return hash;
}

bool StringUtil::Contains(const string &haystack, const string &needle) {
	return haystack.find(needle) != string::npos;
}

bool StringUtil::Contains(const string &haystack, char needle) {
	return haystack.find(needle) != string::npos;
}

bool StringUtil::StartsWith(const string &str, const string &prefix) {
	return prefix.size() <= str.size() && str.compare(0, prefix.size(), prefix) == 0;
}

bool StringUtil::EndsWith(const string &str, const string &suffix) {
	return suffix.size() <= str.size() && str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

vector<string> StringUtil::Split(const string &str, char delimiter) {
	std::stringstream ss(str);
	vector<string> lines;
	string temp;
	while (std::getline(ss, temp, delimiter)) {
		lines.push_back(temp);
	}
	return lines;
}

string StringUtil::Join(const vector<string> &input, const string &separator) {
	string result;
	for (idx_t i = 0; i < input.size(); i++) {
		if (i > 0) {
			result += separator;
		}
		result += input[i];
	}
	return result;
}

string StringUtil::Replace(string source, const string &from, const string &to) {
	if (from.empty()) {
		return source;
	}
	idx_t start_pos = 0;
	while ((start_pos = source.find(from, start_pos)) != string::npos) {
		source.replace(start_pos, from.length(), to);
		start_pos += to.length();
	}
	return source;
}

void StringUtil::LTrim(string &str) {
	auto it = str.begin();
	while (it != str.end() && CharacterIsSpace(*it)) {
		it++;
	}
	str.erase(str.begin(), it);
}

void StringUtil::RTrim(string &str) {
	str.erase(std::find_if(str.rbegin(), str.rend(), [](char ch) { return !CharacterIsSpace(ch); }).base(), str.end());
}

void StringUtil::Trim(string &str) {
	LTrim(str);
	RTrim(str);
}

static idx_t LevenshteinDistance(const string &s1_p, const string &s2_p, idx_t not_equal_penalty) {
	// StringUtil::LevenshteinDistance
	auto s1 = StringUtil::Lower(s1_p);
	auto s2 = StringUtil::Lower(s2_p);
	idx_t len1 = s1.size();
	idx_t len2 = s2.size();
	if (len1 == 0) {
		return len2;
	}
	if (len2 == 0) {
		return len1;
	}
	vector<idx_t> dist((len1 + 1) * (len2 + 1));
	auto score = [&](idx_t i, idx_t j) -> idx_t & {
		return dist[j * (len1 + 1) + i];
	};
	for (idx_t i = 0; i <= len1; i++) {
		score(i, 0) = i;
	}
	for (idx_t j = 0; j <= len2; j++) {
		score(0, j) = j;
	}
	for (idx_t i = 1; i <= len1; i++) {
		for (idx_t j = 1; j <= len2; j++) {
			auto equal = s1[i - 1] == s2[j - 1] ? 0 : not_equal_penalty;
			idx_t t = MinValue<idx_t>(score(i - 1, j) + 1, score(i, j - 1) + 1);
			score(i, j) = MinValue<idx_t>(t, score(i - 1, j - 1) + equal);
		}
	}
	return score(len1, len2);
}

static vector<string> TopNStrings(vector<pair<string, double>> scores, idx_t n, double threshold) {
	// StringUtil::TopNStrings
	if (scores.empty()) {
		return vector<string>();
	}
	std::sort(scores.begin(), scores.end(), [](const pair<string, double> &a, const pair<string, double> &b) {
		if (a.second != b.second) {
			return a.second > b.second;
		}
		return StringUtil::CILessThan(a.first, b.first);
	});
	vector<string> result;
	result.push_back(scores[0].first);
	for (idx_t i = 1; i < MinValue<idx_t>(scores.size(), n); i++) {
		if (scores[i].second < threshold) {
			break;
		}
		result.push_back(scores[i].first);
	}
	return result;
}

string StringUtil::CandidatesErrorMessage(const vector<string> &strings, const string &target,
                                          const string &message_prefix, idx_t n) {
	// TopNLevenshtein (threshold 5) followed by CandidatesMessage
	static constexpr idx_t THRESHOLD = 5;
	vector<pair<string, idx_t>> scores;
	scores.reserve(strings.size());
	for (auto &str : strings) {
		if (target.size() < str.size()) {
			scores.emplace_back(str, LevenshteinDistance(str.substr(0, target.size()), target, 3));
		} else {
			scores.emplace_back(str, LevenshteinDistance(str, target, 3));
		}
	}
	idx_t max_score = THRESHOLD;
	for (auto &score : scores) {
		max_score = MaxValue<idx_t>(max_score, score.second);
	}
	auto normalize = [&](idx_t score) {
		return 1.0 - static_cast<double>(score) / static_cast<double>(max_score);
	};
	vector<pair<string, double>> normalized;
	for (auto &score : scores) {
		normalized.emplace_back(score.first, normalize(score.second));
	}
	auto closest = TopNStrings(std::move(normalized), n, normalize(THRESHOLD));
	string result;
	if (!closest.empty()) {
		result = "\n" + message_prefix + ": ";
		for (idx_t i = 0; i < closest.size(); i++) {
			if (i > 0) {
				result += ", ";
			}
			result += "\"" + closest[i] + "\"";
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Blob
//===--------------------------------------------------------------------===//
static constexpr const char *BASE64_MAP = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static constexpr char BASE64_PADDING = '=';

string Blob::ToBase64(string_t blob) {
	// Blob::ToBase64
	auto input = const_data_ptr_cast(blob.GetData());
	auto size = blob.GetSize();
	string output;
	output.reserve(((size + 2) / 3) * 4);
	idx_t i;
	for (i = 0; i + 2 < size; i += 3) {
		output += BASE64_MAP[(input[i] >> 2) & 0x3F];
		output += BASE64_MAP[((input[i] & 0x3) << 4) | ((input[i + 1] & 0xF0) >> 4)];
		output += BASE64_MAP[((input[i + 1] & 0xF) << 2) | ((input[i + 2] & 0xC0) >> 6)];
		output += BASE64_MAP[input[i + 2] & 0x3F];
	}
	if (i < size) {
		output += BASE64_MAP[(input[i] >> 2) & 0x3F];
		if (i == size - 1) {
			output += BASE64_MAP[((input[i] & 0x3) << 4)];
			output += BASE64_PADDING;
		} else {
			output += BASE64_MAP[((input[i] & 0x3) << 4) | ((input[i + 1] & 0xF0) >> 4)];
			output += BASE64_MAP[((input[i + 1] & 0xF) << 2)];
		}
		output += BASE64_PADDING;
	}
	return output;
}

static int Base64DecodeByte(data_t byte) {
	if (byte >= 'A' && byte <= 'Z') {
		return byte - 'A';
	}
	if (byte >= 'a' && byte <= 'z') {
		return byte - 'a' + 26;
	}
	if (byte >= '0' && byte <= '9') {
		return byte - '0' + 52;
	}
	if (byte == '+') {
		return 62;
	}
	if (byte == '/') {
		return 63;
	}
	return -1;
}

static uint32_t DecodeBase64Bytes(const string_t &str, const_data_ptr_t input, idx_t base_idx, bool allow_padding) {
	int decoded[4];
	if (allow_padding && input[base_idx + 2] == BASE64_PADDING && input[base_idx + 3] != BASE64_PADDING) {
		throw ConversionException("Could not decode string \"%s\" as base64: data after the padding at position %d",
		                          str.GetString(), base_idx + 3);
	}
	for (idx_t decode_idx = 0; decode_idx < 4; decode_idx++) {
		if (allow_padding && decode_idx >= 2 && input[base_idx + decode_idx] == BASE64_PADDING) {
			decoded[decode_idx] = 0;
		} else {
			decoded[decode_idx] = Base64DecodeByte(input[base_idx + decode_idx]);
		}
		if (decoded[decode_idx] < 0) {
			throw ConversionException(
			    "Could not decode string \"%s\" as base64: invalid byte value '%d' at position %d", str.GetString(),
			    input[base_idx + decode_idx], base_idx + decode_idx);
		}
	}
	return static_cast<uint32_t>((decoded[0] << 18) + (decoded[1] << 12) + (decoded[2] << 6) + decoded[3]);
}

string Blob::FromBase64(string_t str) {
	// Blob::FromBase64Size + Blob::FromBase64
	auto input_data = str.GetData();
	auto input_size = str.GetSize();
	if (input_size % 4 != 0) {
		throw ConversionException("Could not decode string \"%s\" as base64: length must be a multiple of 4",
		                          str.GetString());
	}
	if (input_size < 4) {
		return string();
	}
	auto output_size = input_size / 4 * 3;
	if (input_data[input_size - 2] == BASE64_PADDING) {
		output_size -= 2;
	} else if (input_data[input_size - 1] == BASE64_PADDING) {
		output_size -= 1;
	}
	auto input = const_data_ptr_cast(input_data);
	string output;
	output.reserve(output_size);
	idx_t i = 0;
	for (i = 0; i + 4 < input_size; i += 4) {
		auto combined = DecodeBase64Bytes(str, input, i, false);
		output += static_cast<char>((combined >> 16) & 0xFF);
		output += static_cast<char>((combined >> 8) & 0xFF);
		output += static_cast<char>(combined & 0xFF);
	}
	auto combined = DecodeBase64Bytes(str, input, i, true);
	output += static_cast<char>((combined >> 16) & 0xFF);
	if (output.size() < output_size) {
		output += static_cast<char>((combined >> 8) & 0xFF);
	}
	if (output.size() < output_size) {
		output += static_cast<char>(combined & 0xFF);
	}
	return output;
}

string Blob::ToString(string_t blob) {
	// Blob::ToString: printable ASCII as is (but \ ' "), everything else as \xNN
	static constexpr const char *HEX = "0123456789ABCDEF";
	auto data = const_data_ptr_cast(blob.GetData());
	string result;
	for (idx_t i = 0; i < blob.GetSize(); i++) {
		auto c = data[i];
		if (c >= 32 && c <= 126 && c != '\\' && c != '\'' && c != '"') {
			result += static_cast<char>(c);
		} else {
			result += "\\x";
			result += HEX[c >> 4];
			result += HEX[c & 0x0F];
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// UTF-8
//===--------------------------------------------------------------------===//
enum class Utf8Problem : uint8_t { NONE, BYTE_MISMATCH, INVALID_UNICODE };

static Utf8Problem AnalyzeUtf8(const char *s, size_t len) {
	// Utf8Proc::Analyze
	for (size_t i = 0; i < len; i++) {
		int c = static_cast<int>(s[i]);
		if ((c & 0x80) == 0) {
			continue;
		}
		size_t extra;
		int codepoint;
		int mask;
		if ((c & 0xE0) == 0xC0) {
			extra = 1;
			codepoint = c & 0x1F;
			mask = 0x000780;
		} else if ((c & 0xF0) == 0xE0) {
			extra = 2;
			codepoint = c & 0x0F;
			mask = 0x00F800;
		} else if ((c & 0xF8) == 0xF0) {
			extra = 3;
			codepoint = c & 0x07;
			mask = 0x1F0000;
		} else {
			return Utf8Problem::BYTE_MISMATCH;
		}
		if (len - i < extra + 1) {
			return Utf8Problem::BYTE_MISMATCH;
		}
		for (size_t j = 0; j < extra; j++) {
			int next = static_cast<int>(s[++i]);
			if ((next & 0xC0) != 0x80) {
				return Utf8Problem::BYTE_MISMATCH;
			}
			codepoint = (codepoint << 6) | (next & 0x3F);
		}
		if ((codepoint & mask) == 0 || codepoint > 0x10FFFF || (codepoint & 0x1FFF800) == 0xD800) {
			return Utf8Problem::INVALID_UNICODE;
		}
	}
	return Utf8Problem::NONE;
}

bool Utf8Proc::IsValid(const char *s, size_t len) {
	return AnalyzeUtf8(s, len) == Utf8Problem::NONE;
}

string FileSystem::GetEnvVariable(const string &name) {
	if (name.empty()) {
		return string();
	}
	const char *value = std::getenv(name.c_str());
	return value ? string(value) : string();
}

//===--------------------------------------------------------------------===//
// Printer, compression, time, UUID
//===--------------------------------------------------------------------===//
void Printer::RawPrint(OutputStream stream, const string &str) {
	auto &out = stream == OutputStream::STREAM_STDERR ? std::cerr : std::cout;
	out << str;
	out.flush();
}

idx_t MiniZStream::MaxCompressedLength(idx_t input_size) {
	// deflate's bound plus the gzip header and footer
	return compressBound(static_cast<uLong>(input_size)) + 18;
}

void MiniZStream::Compress(const char *uncompressed_data, size_t uncompressed_size, char *out_data, size_t *out_size) {
	z_stream stream {};
	// windowBits 15 + 16: a gzip wrapper, as the engine's MiniZStream writes
	if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
		throw InternalException("Failed to initialize gzip compression");
	}
	stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(uncompressed_data)); // NOLINT: zlib is not const
	stream.avail_in = static_cast<uInt>(uncompressed_size);
	stream.next_out = reinterpret_cast<Bytef *>(out_data);
	stream.avail_out = static_cast<uInt>(*out_size);
	auto rc = deflate(&stream, Z_FINISH);
	auto total = stream.total_out;
	deflateEnd(&stream);
	if (rc != Z_STREAM_END) {
		throw InternalException("Failed to compress data with gzip (zlib rc %d)", rc);
	}
	*out_size = total;
}

timestamp_t Timestamp::GetCurrentTimestamp() {
	auto now = std::chrono::system_clock::now();
	return timestamp_t(std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
}

int64_t Timestamp::GetEpochSeconds(timestamp_t timestamp) {
	return timestamp.value / Interval::MICROS_PER_SEC;
}

ShimUUID UUID::GenerateRandomUUID() {
	// A version-4 UUID in its canonical lower-case text form
	static thread_local std::mt19937_64 engine {std::random_device {}()};
	uint64_t upper = engine();
	uint64_t lower = engine();
	upper = (upper & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
	lower = (lower & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
	static constexpr const char *HEX = "0123456789abcdef";
	ShimUUID result;
	auto append = [&](uint64_t value, int from_nibble, int to_nibble) {
		for (int i = from_nibble; i < to_nibble; i++) {
			result.text += HEX[(value >> (60 - 4 * i)) & 0xF];
		}
	};
	append(upper, 0, 8);
	result.text += '-';
	append(upper, 8, 12);
	result.text += '-';
	append(upper, 12, 16);
	result.text += '-';
	append(lower, 0, 4);
	result.text += '-';
	append(lower, 4, 16);
	return result;
}

//===--------------------------------------------------------------------===//
// Timestamps (the engine's default, non-ICU rules)
//===--------------------------------------------------------------------===//
namespace {

constexpr int64_t TIMESTAMP_INFINITY = NumericLimits<int64_t>::Maximum();
constexpr int64_t TIMESTAMP_NINFINITY = -NumericLimits<int64_t>::Maximum();
constexpr int64_t MICROS_PER_DAY = Interval::MICROS_PER_DAY;

enum class TimestampParse : uint8_t { SUCCESS, ERROR_INCORRECT_FORMAT, ERROR_NON_UTC_TIMEZONE, ERROR_RANGE };
enum class DateParse : uint8_t { SUCCESS, ERROR_INCORRECT_FORMAT, ERROR_RANGE, INFINITY_DATE, NINFINITY_DATE };

int64_t DaysFromCivil(int64_t y, int64_t m, int64_t d) {
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const int64_t yoe = y - era * 400;
	const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

void CivilFromDays(int64_t z, int64_t &y, int64_t &m, int64_t &d) {
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const int64_t doe = z - era * 146097;
	const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const int64_t mp = (5 * doy + 2) / 153;
	d = doy - (153 * mp + 2) / 5 + 1;
	m = mp < 10 ? mp + 3 : mp - 9;
	y = yoe + era * 400 + (m <= 2);
}

bool IsLeapYear(int64_t year) {
	return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

bool ParseDoubleDigit(const char *buf, idx_t len, idx_t &pos, int32_t &result) {
	// Date::ParseDoubleDigit
	if (pos < len && StringUtil::CharacterIsDigit(buf[pos])) {
		result = buf[pos++] - '0';
		if (pos < len && StringUtil::CharacterIsDigit(buf[pos])) {
			result = (buf[pos++] - '0') + result * 10;
		}
		return true;
	}
	return false;
}

bool TryConvertDateSpecial(const char *buf, idx_t len, idx_t &pos, const char *special, idx_t abbr) {
	// Date::TryConvertDateSpecial
	auto p = pos;
	auto s = special;
	for (; p < len && *s; ++p) {
		const auto c = *s++;
		if (!c || StringUtil::CharacterToLower(buf[p]) != c) {
			return false;
		}
	}
	if (*s && (p - pos) != abbr) {
		return false;
	}
	pos = p;
	return true;
}

DateParse TryConvertDate(const char *buf, idx_t len, idx_t &pos, int64_t &days) {
	// Date::TryConvertDate, non-strict
	pos = 0;
	if (len == 0) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	int32_t day = 0;
	int32_t month = -1;
	int64_t year = 0;
	bool yearneg = false;
	while (pos < len && StringUtil::CharacterIsSpace(buf[pos])) {
		pos++;
	}
	if (pos >= len) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	if (buf[pos] == '-') {
		yearneg = true;
		pos++;
		if (pos >= len) {
			return DateParse::ERROR_INCORRECT_FORMAT;
		}
	}
	if (!StringUtil::CharacterIsDigit(buf[pos])) {
		DateParse result;
		if (TryConvertDateSpecial(buf, len, pos, "infinity", 3)) {
			result = yearneg ? DateParse::NINFINITY_DATE : DateParse::INFINITY_DATE;
		} else if (TryConvertDateSpecial(buf, len, pos, "epoch", 5)) {
			days = 0;
			result = DateParse::SUCCESS;
		} else {
			return DateParse::ERROR_INCORRECT_FORMAT;
		}
		while (pos < len && StringUtil::CharacterIsSpace(buf[pos])) {
			pos++;
		}
		return pos == len ? result : DateParse::ERROR_INCORRECT_FORMAT;
	}
	for (; pos < len && StringUtil::CharacterIsDigit(buf[pos]); pos++) {
		if (year >= 100000000) {
			return DateParse::ERROR_RANGE;
		}
		year = (buf[pos] - '0') + year * 10;
	}
	if (yearneg) {
		year = -year;
	}
	if (pos >= len) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	char sep = buf[pos++];
	if (sep != ' ' && sep != '-' && sep != '/' && sep != '\\') {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	if (!ParseDoubleDigit(buf, len, pos, month)) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	if (pos >= len) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	if (buf[pos++] != sep) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	if (pos >= len) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	if (!ParseDoubleDigit(buf, len, pos, day)) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	if (len - pos >= 5 && StringUtil::CharacterIsSpace(buf[pos]) && buf[pos + 1] == '(' &&
	    StringUtil::CharacterToLower(buf[pos + 2]) == 'b' && StringUtil::CharacterToLower(buf[pos + 3]) == 'c' &&
	    buf[pos + 4] == ')') {
		if (yearneg || year == 0) {
			return DateParse::ERROR_INCORRECT_FORMAT;
		}
		year = -year + 1;
		pos += 5;
	}
	if (pos < len && StringUtil::CharacterIsDigit(buf[pos])) {
		return DateParse::ERROR_INCORRECT_FORMAT;
	}
	// Date::IsValid: the engine's date range is [5877642-06-25 (BC), 5881580-07-10]
	static constexpr int32_t NORMAL_DAYS[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	if (month < 1 || month > 12 || day < 1) {
		return DateParse::ERROR_RANGE;
	}
	auto max_day = NORMAL_DAYS[month] + (month == 2 && IsLeapYear(year) ? 1 : 0);
	if (day > max_day) {
		return DateParse::ERROR_RANGE;
	}
	if (year < -5877641 || year > 5881580) {
		return DateParse::ERROR_RANGE;
	}
	days = DaysFromCivil(year, month, day);
	return DateParse::SUCCESS;
}

bool TryConvertTime(const char *buf, idx_t len, idx_t &pos, int64_t &result) {
	// Time::TryConvertInternal, non-strict, microsecond precision, not negative
	int64_t hour = -1;
	int32_t min = -1, sec = -1, micros = -1;
	pos = 0;
	if (len == 0) {
		return false;
	}
	while (pos < len && StringUtil::CharacterIsSpace(buf[pos])) {
		pos++;
	}
	if (pos >= len || !StringUtil::CharacterIsDigit(buf[pos])) {
		return false;
	}
	hour = 0;
	for (int32_t digits = 10; pos < len && StringUtil::CharacterIsDigit(buf[pos]); ++pos) {
		if (digits-- > 0) {
			hour = hour * 10 + (buf[pos] - '0');
		} else {
			return false;
		}
	}
	if (pos >= len) {
		return false;
	}
	char sep = buf[pos++];
	if (sep != ':') {
		return false;
	}
	if (pos == len) {
		min = 0;
	} else {
		if (!ParseDoubleDigit(buf, len, pos, min)) {
			return false;
		}
		if (min < 0 || min >= 60) {
			return false;
		}
	}
	if (pos == len) {
		sec = 0;
	} else {
		if (buf[pos++] != sep) {
			return false;
		}
		if (pos == len) {
			sec = 0;
		} else {
			if (!ParseDoubleDigit(buf, len, pos, sec)) {
				return false;
			}
			if (sec < 0 || sec >= 60) {
				return false;
			}
		}
	}
	micros = 0;
	if (pos < len && buf[pos] == '.') {
		pos++;
		int32_t mult = 100000;
		int32_t round_digit = -1;
		bool round_nonzero = false;
		for (; pos < len && StringUtil::CharacterIsDigit(buf[pos]); pos++, mult /= 10) {
			if (mult > 0) {
				micros += (buf[pos] - '0') * mult;
			} else if (round_digit < 0) {
				round_digit = buf[pos] - '0';
			} else if (buf[pos] != '0') {
				round_nonzero = true;
			}
		}
		// round half to even
		if (round_digit >= 5 && (round_digit > 5 || round_nonzero || micros % 2 != 0)) {
			micros++;
		}
	}
	auto sub_hour = (static_cast<int64_t>(min) * 60 + sec) * Interval::MICROS_PER_SEC + micros;
	if (hour > NumericLimits<int64_t>::Maximum() / Interval::MICROS_PER_HOUR) {
		return false;
	}
	result = hour * Interval::MICROS_PER_HOUR + sub_hour;
	return true;
}

bool TryParseUTCOffset(const char *str, idx_t &pos, idx_t len, int &hh, int &mm, int &ss) {
	// Timestamp::TryParseUTCOffset, non-strict
	hh = 0;
	mm = 0;
	ss = 0;
	idx_t curpos = pos;
	if (curpos + 2 > len) {
		return true;
	}
	char sign_char = str[curpos];
	if (sign_char != '+' && sign_char != '-') {
		return false;
	}
	curpos++;
	if (!StringUtil::CharacterIsDigit(str[curpos])) {
		return false;
	}
	hh = (str[curpos++] - '0');
	if (StringUtil::CharacterIsDigit(str[curpos])) {
		hh = hh * 10 + (str[curpos++] - '0');
	}
	if (sign_char == '-') {
		hh = -hh;
	}
	if (curpos >= len) {
		pos = curpos;
		return true;
	}
	const bool colons_used = (str[curpos] == ':');
	if (colons_used) {
		curpos++;
	}
	if (curpos + 1 > len || !StringUtil::CharacterIsDigit(str[curpos])) {
		if (colons_used) {
			return false;
		}
		pos = curpos;
		return true;
	}
	mm = (str[curpos++] - '0');
	if (StringUtil::CharacterIsDigit(str[curpos])) {
		mm = mm * 10 + (str[curpos++] - '0');
	}
	if (sign_char == '-') {
		mm = -mm;
	}
	if (curpos >= len || !colons_used || (str[curpos] != ':')) {
		pos = curpos;
		return true;
	}
	curpos++;
	if (curpos + 1 > len || !StringUtil::CharacterIsDigit(str[curpos])) {
		return false;
	}
	ss = (str[curpos++] - '0');
	if (StringUtil::CharacterIsDigit(str[curpos])) {
		ss = ss * 10 + (str[curpos++] - '0');
	}
	if (sign_char == '-') {
		ss = -ss;
	}
	pos = curpos;
	return true;
}

bool CanStartTimestampSuffix(char c) {
	return c == 'Z' || c == '+' || c == '-' || StringUtil::CharacterIsSpace(c);
}

bool CharacterIsTimeZone(char c) {
	return StringUtil::CharacterIsAlpha(c) || StringUtil::CharacterIsDigit(c) || c == '_' || c == '/' || c == '+' ||
	       c == '-' || c == ':';
}

bool TryAddInt64(int64_t a, int64_t b, int64_t &result) {
	if ((b > 0 && a > NumericLimits<int64_t>::Maximum() - b) || (b < 0 && a < NumericLimits<int64_t>::Minimum() - b)) {
		return false;
	}
	result = a + b;
	return true;
}

bool TryCombine(int64_t days, int64_t time, int64_t &result) {
	// Timestamp::TryFromDatetime: days * MICROS_PER_DAY + time, checked, and finite
	if (days > NumericLimits<int64_t>::Maximum() / MICROS_PER_DAY ||
	    days < NumericLimits<int64_t>::Minimum() / MICROS_PER_DAY) {
		return false;
	}
	if (!TryAddInt64(days * MICROS_PER_DAY, time, result)) {
		return false;
	}
	return result != TIMESTAMP_INFINITY && result != TIMESTAMP_NINFINITY;
}

TimestampParse TryConvertTimestampTZ(const char *str, idx_t len, int64_t &result) {
	// Timestamp::TryConvertTimestamp(use_offset = true) via TryConvertTimestampTZ
	idx_t pos;
	int64_t days = 0;
	switch (TryConvertDate(str, len, pos, days)) {
	case DateParse::ERROR_INCORRECT_FORMAT:
		return TimestampParse::ERROR_INCORRECT_FORMAT;
	case DateParse::ERROR_RANGE:
		return TimestampParse::ERROR_RANGE;
	case DateParse::INFINITY_DATE:
		result = TIMESTAMP_INFINITY;
		return TimestampParse::SUCCESS;
	case DateParse::NINFINITY_DATE:
		result = TIMESTAMP_NINFINITY;
		return TimestampParse::SUCCESS;
	default:
		break;
	}
	if (pos == len) {
		return TryCombine(days, 0, result) ? TimestampParse::SUCCESS : TimestampParse::ERROR_RANGE;
	}
	if (str[pos] == ' ' || str[pos] == 'T') {
		pos++;
	}
	// TimestampTimeLength: leading spaces, then up to the first character that can start a suffix
	idx_t time_len = 0;
	auto time_str = str + pos;
	auto time_avail = len - pos;
	while (time_len < time_avail && StringUtil::CharacterIsSpace(time_str[time_len])) {
		time_len++;
	}
	while (time_len < time_avail && !CanStartTimestampSuffix(time_str[time_len])) {
		time_len++;
	}
	idx_t time_pos = 0;
	int64_t time = 0;
	if (!TryConvertTime(time_str, time_len, time_pos, time) || time_pos != time_len) {
		return TimestampParse::ERROR_INCORRECT_FORMAT;
	}
	if (time > MICROS_PER_DAY) {
		return TimestampParse::ERROR_RANGE;
	}
	pos += time_pos;
	if (!TryCombine(days, time, result)) {
		return TimestampParse::ERROR_RANGE;
	}
	string tz;
	if (pos < len) {
		int hh, mm, ss;
		if (str[pos] == 'Z') {
			pos++;
		} else if (TryParseUTCOffset(str, pos, len, hh, mm, ss)) {
			const int64_t delta =
			    hh * Interval::MICROS_PER_HOUR + mm * Interval::MICROS_PER_MINUTE + ss * Interval::MICROS_PER_SEC;
			if (delta == NumericLimits<int64_t>::Minimum() || !TryAddInt64(result, -delta, result)) {
				return TimestampParse::ERROR_RANGE;
			}
		} else {
			if (str[pos++] != ' ') {
				return TimestampParse::ERROR_NON_UTC_TIMEZONE;
			}
			auto tz_name = str + pos;
			for (; pos < len && CharacterIsTimeZone(str[pos]); ++pos) {
			}
			tz = string(tz_name, static_cast<size_t>(str + pos - tz_name));
		}
		while (pos < len && StringUtil::CharacterIsSpace(str[pos])) {
			pos++;
		}
		if (pos < len) {
			return TimestampParse::ERROR_INCORRECT_FORMAT;
		}
	}
	// without ICU only UTC is understood
	if (!tz.empty() && !StringUtil::CIEquals(tz, "utc")) {
		return TimestampParse::ERROR_NON_UTC_TIMEZONE;
	}
	return TimestampParse::SUCCESS;
}

string FormatTwoDigits(int64_t value) {
	char buffer[8];
	snprintf(buffer, sizeof(buffer), "%02" PRId64, value);
	return buffer;
}

} // namespace

namespace internal {

bool ParseTimestampTZ(const string &text, int64_t &micros, string &error) {
	switch (TryConvertTimestampTZ(text.c_str(), text.size(), micros)) {
	case TimestampParse::SUCCESS:
		return true;
	case TimestampParse::ERROR_INCORRECT_FORMAT:
		error = StringUtil::Format("invalid timestamp field format: \"%s\", "
		                           "expected format is (YYYY-MM-DD HH:MM[:SS[.US]][±HH[:MM[:SS]]| ZONE])",
		                           text);
		return false;
	case TimestampParse::ERROR_NON_UTC_TIMEZONE:
		error = StringUtil::Format("timestamp field value \"%s\" has a timestamp that is not UTC.\nUse the "
		                           "TIMESTAMPTZ type with the ICU extension loaded to handle non-UTC timestamps.",
		                           text);
		return false;
	case TimestampParse::ERROR_RANGE:
	default:
		error = StringUtil::Format("timestamp field value out of range: \"%s\"", text);
		return false;
	}
}

string RenderTimestampTZ(int64_t micros) {
	// StringFromTimestamp<timestamp_tz_t>: "YYYY-MM-DD[ (BC)] HH:MM:SS[.fraction]+00"
	if (micros == TIMESTAMP_INFINITY) {
		return "infinity";
	}
	if (micros == TIMESTAMP_NINFINITY) {
		return "-infinity";
	}
	int64_t days = micros / MICROS_PER_DAY;
	int64_t time = micros % MICROS_PER_DAY;
	if (time < 0) {
		time += MICROS_PER_DAY;
		days--;
	}
	int64_t year, month, day;
	CivilFromDays(days, year, month, day);
	bool bc = year <= 0;
	if (bc) {
		year = -year + 1;
	}
	char year_buffer[32];
	snprintf(year_buffer, sizeof(year_buffer), "%04" PRId64, year);
	string result = string(year_buffer) + "-" + FormatTwoDigits(month) + "-" + FormatTwoDigits(day);
	if (bc) {
		result += " (BC)";
	}
	auto hours = time / Interval::MICROS_PER_HOUR;
	time %= Interval::MICROS_PER_HOUR;
	auto minutes = time / Interval::MICROS_PER_MINUTE;
	time %= Interval::MICROS_PER_MINUTE;
	auto seconds = time / Interval::MICROS_PER_SEC;
	auto fraction = time % Interval::MICROS_PER_SEC;
	result += " " + FormatTwoDigits(hours) + ":" + FormatTwoDigits(minutes) + ":" + FormatTwoDigits(seconds);
	if (fraction != 0) {
		char fraction_buffer[16];
		snprintf(fraction_buffer, sizeof(fraction_buffer), "%06" PRId64, fraction);
		string digits(fraction_buffer);
		while (!digits.empty() && digits.back() == '0') {
			digits.pop_back();
		}
		result += "." + digits;
	}
	return result + "+00";
}

template <class T>
static string RenderFloating(T value, int max_precision) {
	// duckdb_fmt "{}": the shortest text that round-trips; fixed notation for exponents in
	// [-4, 16), scientific otherwise; integral values keep a ".0".
	if (std::isnan(value)) {
		return "nan";
	}
	if (std::isinf(value)) {
		return value > 0 ? "inf" : "-inf";
	}
	char buffer[64];
	int precision = 1;
	for (; precision < max_precision; precision++) {
		snprintf(buffer, sizeof(buffer), "%.*e", precision - 1, static_cast<double>(value));
		T parsed = std::is_same<T, float>::value ? static_cast<T>(std::strtof(buffer, nullptr))
		                                         : static_cast<T>(std::strtod(buffer, nullptr));
		if (parsed == value) {
			break;
		}
	}
	snprintf(buffer, sizeof(buffer), "%.*e", precision - 1, static_cast<double>(value));
	// buffer: [-]d[.ddd]e[+-]XX
	string text(buffer);
	bool negative = text[0] == '-';
	if (negative) {
		text = text.substr(1);
	}
	auto e_pos = text.find('e');
	string mantissa = text.substr(0, e_pos);
	int exponent = std::atoi(text.c_str() + e_pos + 1);
	string digits;
	for (auto c : mantissa) {
		if (c != '.') {
			digits += c;
		}
	}
	while (digits.size() > 1 && digits.back() == '0') {
		digits.pop_back();
	}
	string result;
	if (exponent >= -4 && exponent < 16) {
		if (exponent < 0) {
			result = "0." + string(static_cast<size_t>(-exponent - 1), '0') + digits;
		} else if (static_cast<idx_t>(exponent) + 1 >= digits.size()) {
			result = digits + string(static_cast<size_t>(exponent) + 1 - digits.size(), '0') + ".0";
		} else {
			result = digits.substr(0, static_cast<size_t>(exponent) + 1) + "." +
			         digits.substr(static_cast<size_t>(exponent) + 1);
		}
	} else {
		result = digits.substr(0, 1);
		if (digits.size() > 1) {
			result += "." + digits.substr(1);
		}
		char exponent_buffer[16];
		snprintf(exponent_buffer, sizeof(exponent_buffer), "e%c%02d", exponent < 0 ? '-' : '+', std::abs(exponent));
		result += exponent_buffer;
	}
	return negative ? "-" + result : result;
}

string RenderDouble(double value) {
	return RenderFloating<double>(value, 17);
}

string RenderFloat(float value) {
	return RenderFloating<float>(value, 9);
}

} // namespace internal

//===--------------------------------------------------------------------===//
// LogicalType
//===--------------------------------------------------------------------===//
LogicalType LogicalType::Make(LogicalTypeId id, child_list_t<LogicalType> children, string alias, string foreign_text) {
	auto info = std::make_shared<ShimTypeInfo>();
	info->children = std::move(children);
	info->alias = std::move(alias);
	info->foreign_text = std::move(foreign_text);
	LogicalType result(id);
	result.info = std::move(info);
	return result;
}

LogicalType LogicalType::JSON() {
	return Make(LogicalTypeId::VARCHAR, {}, "JSON");
}

LogicalType LogicalType::VARIANT() {
	return LogicalType(LogicalTypeId::VARIANT);
}

LogicalType LogicalType::STRUCT(child_list_t<LogicalType> children) {
	return Make(LogicalTypeId::STRUCT, std::move(children));
}

LogicalType LogicalType::LIST(const LogicalType &child) {
	return Make(LogicalTypeId::LIST, {{"child", child}});
}

LogicalType LogicalType::MAP(const LogicalType &key, const LogicalType &value) {
	return Make(LogicalTypeId::MAP, {{"key", key}, {"value", value}});
}

LogicalType LogicalType::UNION(child_list_t<LogicalType> members) {
	return Make(LogicalTypeId::UNION, std::move(members));
}

LogicalType LogicalType::Foreign(LogicalTypeId id, string sql_text) {
	return Make(id, {}, string(), std::move(sql_text));
}

const child_list_t<LogicalType> &LogicalType::Children() const {
	static const child_list_t<LogicalType> empty; // NOLINT: an empty vector frees nothing at exit
	return info ? info->children : empty;
}

const string &LogicalType::ForeignText() const {
	static const string empty; // NOLINT: an empty string frees nothing at exit
	return info ? info->foreign_text : empty;
}

bool LogicalType::HasAlias() const {
	return info && !info->alias.empty();
}

const string &LogicalType::GetAlias() const {
	static const string empty; // NOLINT: an empty string frees nothing at exit
	return info ? info->alias : empty;
}

bool LogicalType::IsJSONType() const {
	return type_id == LogicalTypeId::VARCHAR && GetAlias() == "JSON";
}

bool LogicalType::IsIntegral() const {
	switch (type_id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
		return true;
	default:
		// UHUGEINT (49) is held foreign
		return static_cast<uint32_t>(type_id) == 49;
	}
}

bool LogicalType::IsNumeric() const {
	return IsIntegral() || type_id == LogicalTypeId::FLOAT || type_id == LogicalTypeId::DOUBLE ||
	       type_id == LogicalTypeId::DECIMAL;
}

bool LogicalType::IsNested() const {
	// LogicalType::IsNested: STRUCT, LIST, MAP, UNION and ARRAY (108, held foreign)
	return type_id == LogicalTypeId::STRUCT || type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::MAP ||
	       type_id == LogicalTypeId::UNION || static_cast<uint32_t>(type_id) == 108;
}

static bool NeedsQuotes(const string &name) {
	if (name.empty() || !(StringUtil::CharacterIsAlpha(name[0]) || name[0] == '_')) {
		return true;
	}
	for (auto c : name) {
		if (!(StringUtil::CharacterIsAlphaNumeric(c) || c == '_') || (c >= 'A' && c <= 'Z')) {
			return true;
		}
	}
	return false;
}

static string QuoteName(const string &name) {
	// KeywordHelper::WriteOptionallyQuoted, without the keyword list
	return NeedsQuotes(name) ? "\"" + StringUtil::Replace(name, "\"", "\"\"") + "\"" : name;
}

string LogicalType::ToString() const {
	if (HasAlias()) {
		return GetAlias();
	}
	if (!ForeignText().empty()) {
		return ForeignText();
	}
	switch (type_id) {
	case LogicalTypeId::SQLNULL:
		return "\"NULL\"";
	case LogicalTypeId::ANY:
		return "ANY";
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::TINYINT:
		return "TINYINT";
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
		return "BIGINT";
	case LogicalTypeId::UTINYINT:
		return "UTINYINT";
	case LogicalTypeId::USMALLINT:
		return "USMALLINT";
	case LogicalTypeId::UINTEGER:
		return "UINTEGER";
	case LogicalTypeId::UBIGINT:
		return "UBIGINT";
	case LogicalTypeId::HUGEINT:
		return "HUGEINT";
	case LogicalTypeId::FLOAT:
		return "FLOAT";
	case LogicalTypeId::DOUBLE:
		return "DOUBLE";
	case LogicalTypeId::VARCHAR:
		return "VARCHAR";
	case LogicalTypeId::BLOB:
		return "BLOB";
	case LogicalTypeId::INTERVAL:
		return "INTERVAL";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIME:
		return "TIME";
	case LogicalTypeId::TIMESTAMP:
		return "TIMESTAMP";
	case LogicalTypeId::TIMESTAMP_SEC:
		return "TIMESTAMP_S";
	case LogicalTypeId::TIMESTAMP_MS:
		return "TIMESTAMP_MS";
	case LogicalTypeId::TIMESTAMP_NS:
		return "TIMESTAMP_NS";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "TIMESTAMP WITH TIME ZONE";
	case LogicalTypeId::VARIANT:
		return "VARIANT";
	case LogicalTypeId::LIST:
		return ListType::GetChildType(*this).ToString() + "[]";
	case LogicalTypeId::MAP:
		return "MAP(" + MapType::KeyType(*this).ToString() + ", " + MapType::ValueType(*this).ToString() + ")";
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::UNION: {
		string result = type_id == LogicalTypeId::STRUCT ? "STRUCT(" : "UNION(";
		auto &children = Children();
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				result += ", ";
			}
			result += QuoteName(children[i].first.GetIdentifierName()) + " " + children[i].second.ToString();
		}
		return result + ")";
	}
	default:
		return "INVALID";
	}
}

bool LogicalType::operator==(const LogicalType &rhs) const {
	if (type_id != rhs.type_id || GetAlias() != rhs.GetAlias() || ForeignText() != rhs.ForeignText()) {
		return false;
	}
	auto &left = Children();
	auto &right = rhs.Children();
	if (left.size() != right.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.size(); i++) {
		if (left[i].first.GetIdentifierName() != right[i].first.GetIdentifierName() ||
		    left[i].second != right[i].second) {
			return false;
		}
	}
	return true;
}

static const pair<Identifier, LogicalType> &ChildAt(const LogicalType &type, LogicalTypeId expected, idx_t index) {
	auto &children = type.Children();
	if (type.id() != expected || index >= children.size()) {
		throw InternalException("shim: %s has no child %llu", type.ToString(), index);
	}
	return children[index];
}

idx_t StructType::GetChildCount(const LogicalType &type) {
	return type.Children().size();
}

const Identifier &StructType::GetChildName(const LogicalType &type, idx_t index) {
	return ChildAt(type, LogicalTypeId::STRUCT, index).first;
}

const LogicalType &StructType::GetChildType(const LogicalType &type, idx_t index) {
	return ChildAt(type, LogicalTypeId::STRUCT, index).second;
}

const LogicalType &ListType::GetChildType(const LogicalType &type) {
	return ChildAt(type, LogicalTypeId::LIST, 0).second;
}

const LogicalType &MapType::KeyType(const LogicalType &type) {
	return ChildAt(type, LogicalTypeId::MAP, 0).second;
}

const LogicalType &MapType::ValueType(const LogicalType &type) {
	return ChildAt(type, LogicalTypeId::MAP, 1).second;
}

idx_t UnionType::GetMemberCount(const LogicalType &type) {
	return type.Children().size();
}

const string &UnionType::GetMemberName(const LogicalType &type, idx_t index) {
	return ChildAt(type, LogicalTypeId::UNION, index).first.GetIdentifierName();
}

const LogicalType &UnionType::GetMemberType(const LogicalType &type, idx_t index) {
	return ChildAt(type, LogicalTypeId::UNION, index).second;
}

//===--------------------------------------------------------------------===//
// Value
//===--------------------------------------------------------------------===//
static bool IsStringFamily(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARCHAR && type.ForeignText().empty();
}

static bool IsSignedId(LogicalTypeId id) {
	return id == LogicalTypeId::TINYINT || id == LogicalTypeId::SMALLINT || id == LogicalTypeId::INTEGER ||
	       id == LogicalTypeId::BIGINT;
}

static bool IsUnsignedId(LogicalTypeId id) {
	return id == LogicalTypeId::UTINYINT || id == LogicalTypeId::USMALLINT || id == LogicalTypeId::UINTEGER ||
	       id == LogicalTypeId::UBIGINT;
}

static int IntegerWidth(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
		return 1;
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
		return 2;
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UINTEGER:
		return 4;
	default:
		return 8;
	}
}

//! Whether the value is held natively (as opposed to a foreign stable-API value).
static bool IsNative(const Value &value) {
	return !value.Foreign();
}

Value::Value(string text) : value_type(LogicalTypeId::VARCHAR), is_null(false) {
	switch (AnalyzeUtf8(text.c_str(), text.size())) {
	case Utf8Problem::BYTE_MISMATCH:
		throw InvalidInputException("Invalid unicode (byte sequence mismatch) detected in value construction");
	case Utf8Problem::INVALID_UNICODE:
		throw InvalidInputException("Invalid unicode detected in value construction");
	default:
		break;
	}
	string_value = std::make_shared<const string>(std::move(text));
}

const string &Value::StringPayload() const {
	if (is_null || !string_value) {
		throw InternalException("shim: %s value has no string payload", is_null ? "a NULL" : value_type.ToString());
	}
	return *string_value;
}

const vector<Value> &Value::ChildValues() const {
	if (is_null || !children) {
		throw InternalException("shim: %s value has no children", is_null ? "a NULL" : value_type.ToString());
	}
	return *children;
}

#define DUCKDB_AWS_SHIM_SIGNED(NAME, CTYPE)                                                                            \
	Value Value::NAME(CTYPE value) {                                                                                   \
		Value result(LogicalTypeId::NAME);                                                                             \
		result.is_null = false;                                                                                        \
		result.signed_value = value;                                                                                   \
		return result;                                                                                                 \
	}
#define DUCKDB_AWS_SHIM_UNSIGNED(NAME, CTYPE)                                                                          \
	Value Value::NAME(CTYPE value) {                                                                                   \
		Value result(LogicalTypeId::NAME);                                                                             \
		result.is_null = false;                                                                                        \
		result.unsigned_value = value;                                                                                 \
		return result;                                                                                                 \
	}
DUCKDB_AWS_SHIM_SIGNED(TINYINT, int8_t)
DUCKDB_AWS_SHIM_SIGNED(SMALLINT, int16_t)
DUCKDB_AWS_SHIM_SIGNED(INTEGER, int32_t)
DUCKDB_AWS_SHIM_SIGNED(BIGINT, int64_t)
DUCKDB_AWS_SHIM_UNSIGNED(UTINYINT, uint8_t)
DUCKDB_AWS_SHIM_UNSIGNED(USMALLINT, uint16_t)
DUCKDB_AWS_SHIM_UNSIGNED(UINTEGER, uint32_t)
DUCKDB_AWS_SHIM_UNSIGNED(UBIGINT, uint64_t)
#undef DUCKDB_AWS_SHIM_SIGNED
#undef DUCKDB_AWS_SHIM_UNSIGNED

Value Value::BOOLEAN(bool value) {
	Value result(LogicalTypeId::BOOLEAN);
	result.is_null = false;
	result.unsigned_value = value ? 1 : 0;
	return result;
}

Value Value::FLOAT(float value) {
	Value result(LogicalTypeId::FLOAT);
	result.is_null = false;
	result.floating_value = value;
	return result;
}

Value Value::DOUBLE(double value) {
	Value result(LogicalTypeId::DOUBLE);
	result.is_null = false;
	result.floating_value = value;
	return result;
}

Value Value::BLOB(const_data_ptr_t data, idx_t len) {
	return BLOB_RAW(string(const_char_ptr_cast(data), len));
}

Value Value::BLOB_RAW(const string &data) {
	Value result(LogicalTypeId::BLOB);
	result.is_null = false;
	result.string_value = std::make_shared<const string>(data);
	return result;
}

Value Value::INTERVAL(int32_t months, int32_t days, int64_t micros) {
	Value result(LogicalTypeId::INTERVAL);
	result.is_null = false;
	result.interval_value.months = months;
	result.interval_value.days = days;
	result.interval_value.micros = micros;
	return result;
}

Value Value::TIMESTAMPTZ(timestamp_tz_t value) {
	Value result(LogicalTypeId::TIMESTAMP_TZ);
	result.is_null = false;
	result.signed_value = value.value;
	return result;
}

Value Value::STRUCT(child_list_t<Value> values) {
	child_list_t<LogicalType> types;
	vector<Value> struct_values;
	for (auto &entry : values) {
		types.emplace_back(entry.first, entry.second.type());
		struct_values.push_back(std::move(entry.second));
	}
	return STRUCT(LogicalType::STRUCT(std::move(types)), std::move(struct_values));
}

static vector<Value> CastAll(vector<Value> values, const std::function<const LogicalType &(idx_t)> &type_of) {
	for (idx_t i = 0; i < values.size(); i++) {
		auto &target = type_of(i);
		if (values[i].type() != target) {
			values[i] = values[i].DefaultCastAs(target);
		}
	}
	return values;
}

Value Value::STRUCT(const LogicalType &type, vector<Value> struct_values) {
	if (type.id() != LogicalTypeId::STRUCT || StructType::GetChildCount(type) != struct_values.size()) {
		throw InternalException("shim: Value::STRUCT of %llu values for %s", struct_values.size(), type.ToString());
	}
	Value result(type);
	result.is_null = false;
	result.children = std::make_shared<const vector<Value>>(CastAll(
	    std::move(struct_values), [&](idx_t i) -> const LogicalType & { return StructType::GetChildType(type, i); }));
	return result;
}

Value Value::LIST(const LogicalType &child_type, vector<Value> values) {
	Value result(LogicalType::LIST(child_type));
	result.is_null = false;
	result.children = std::make_shared<const vector<Value>>(
	    CastAll(std::move(values), [&](idx_t) -> const LogicalType & { return child_type; }));
	return result;
}

Value Value::MAP(const LogicalType &key_type, const LogicalType &value_type, vector<Value> keys, vector<Value> values) {
	if (keys.size() != values.size()) {
		throw InternalException("shim: Value::MAP of %llu keys and %llu values", keys.size(), values.size());
	}
	auto entry_type = LogicalType::STRUCT({{"key", key_type}, {"value", value_type}});
	vector<Value> entries;
	for (idx_t i = 0; i < keys.size(); i++) {
		if (keys[i].IsNull()) {
			throw InvalidInputException("Map keys can not be NULL");
		}
		entries.push_back(STRUCT(entry_type, {std::move(keys[i]), std::move(values[i])}));
	}
	Value result(LogicalType::MAP(key_type, value_type));
	result.is_null = false;
	result.children = std::make_shared<const vector<Value>>(std::move(entries));
	return result;
}

Value Value::UNION(child_list_t<LogicalType> members, uint8_t tag, Value value) {
	if (tag >= members.size()) {
		throw InternalException("shim: Value::UNION tag %d of %llu members", tag, members.size());
	}
	auto member_type = members[tag].second;
	Value result(LogicalType::UNION(std::move(members)));
	result.is_null = false;
	result.unsigned_value = tag;
	if (value.type() != member_type) {
		value = value.DefaultCastAs(member_type);
	}
	result.children = std::make_shared<const vector<Value>>(vector<Value> {std::move(value)});
	return result;
}

Value Value::FromForeign(LogicalType type, bool is_null, shared_ptr<const ShimForeignValue> foreign) {
	Value result(std::move(type));
	result.is_null = is_null;
	if (!is_null) {
		result.foreign = std::move(foreign);
	}
	return result;
}

Value Value::WithType(Value value, LogicalType type) {
	value.value_type = std::move(type);
	return value;
}

Value Value::VariantOf(Value inner) {
	Value result(LogicalType::VARIANT());
	result.is_null = false;
	result.children = std::make_shared<const vector<Value>>(vector<Value> {std::move(inner)});
	return result;
}

string Value::ToString() const {
	// Value::ToString: the engine's cast to VARCHAR
	if (is_null) {
		return "NULL";
	}
	if (foreign) {
		return internal::ForeignText(*foreign);
	}
	auto id = value_type.id();
	if (IsSignedId(id) || id == LogicalTypeId::TIMESTAMP_TZ) {
		return id == LogicalTypeId::TIMESTAMP_TZ ? internal::RenderTimestampTZ(signed_value)
		                                         : std::to_string(signed_value);
	}
	if (IsUnsignedId(id)) {
		return std::to_string(unsigned_value);
	}
	switch (id) {
	case LogicalTypeId::BOOLEAN:
		return unsigned_value ? "true" : "false";
	case LogicalTypeId::FLOAT:
		return internal::RenderFloat(static_cast<float>(floating_value));
	case LogicalTypeId::DOUBLE:
		return internal::RenderDouble(floating_value);
	case LogicalTypeId::VARCHAR:
		return *string_value;
	case LogicalTypeId::BLOB:
		return Blob::ToString(string_t(*string_value));
	default:
		// intervals, nested values and variants render as the engine renders them
		return internal::ForeignToString(*this);
	}
}

static bool PayloadEquals(const Value &a, const Value &b) {
	if (a.Foreign() || b.Foreign()) {
		return a.Foreign() && b.Foreign() && a.ToString() == b.ToString();
	}
	auto id = a.type().id();
	if (IsSignedId(id) || id == LogicalTypeId::TIMESTAMP_TZ) {
		return a.SignedPayload() == b.SignedPayload();
	}
	switch (id) {
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return a.FloatingPayload() == b.FloatingPayload();
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
		return a.StringPayload() == b.StringPayload();
	case LogicalTypeId::INTERVAL:
		return a.IntervalPayload().months == b.IntervalPayload().months &&
		       a.IntervalPayload().days == b.IntervalPayload().days &&
		       a.IntervalPayload().micros == b.IntervalPayload().micros;
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::LIST:
	case LogicalTypeId::MAP:
	case LogicalTypeId::UNION:
	case LogicalTypeId::VARIANT: {
		if (a.UnsignedPayload() != b.UnsignedPayload()) {
			return false;
		}
		auto &left = a.ChildValues();
		auto &right = b.ChildValues();
		if (left.size() != right.size()) {
			return false;
		}
		for (idx_t i = 0; i < left.size(); i++) {
			if (left[i] != right[i]) {
				return false;
			}
		}
		return true;
	}
	default:
		return a.UnsignedPayload() == b.UnsignedPayload();
	}
}

bool Value::operator==(const Value &rhs) const {
	if (value_type != rhs.value_type || is_null != rhs.is_null) {
		return false;
	}
	return is_null || PayloadEquals(*this, rhs);
}

static bool FitsSigned(int64_t value, LogicalTypeId id) {
	switch (IntegerWidth(id)) {
	case 1:
		return value >= NumericLimits<int8_t>::Minimum() && value <= NumericLimits<int8_t>::Maximum();
	case 2:
		return value >= NumericLimits<int16_t>::Minimum() && value <= NumericLimits<int16_t>::Maximum();
	case 4:
		return value >= NumericLimits<int32_t>::Minimum() && value <= NumericLimits<int32_t>::Maximum();
	default:
		return true;
	}
}

static bool FitsUnsigned(uint64_t value, LogicalTypeId id) {
	switch (IntegerWidth(id)) {
	case 1:
		return value <= NumericLimits<uint8_t>::Maximum();
	case 2:
		return value <= NumericLimits<uint16_t>::Maximum();
	case 4:
		return value <= NumericLimits<uint32_t>::Maximum();
	default:
		return true;
	}
}

static Value MakeSigned(LogicalTypeId id, int64_t value) {
	switch (id) {
	case LogicalTypeId::TINYINT:
		return Value::TINYINT(static_cast<int8_t>(value));
	case LogicalTypeId::SMALLINT:
		return Value::SMALLINT(static_cast<int16_t>(value));
	case LogicalTypeId::INTEGER:
		return Value::INTEGER(static_cast<int32_t>(value));
	default:
		return Value::BIGINT(value);
	}
}

static Value MakeUnsigned(LogicalTypeId id, uint64_t value) {
	switch (id) {
	case LogicalTypeId::UTINYINT:
		return Value::UTINYINT(static_cast<uint8_t>(value));
	case LogicalTypeId::USMALLINT:
		return Value::USMALLINT(static_cast<uint16_t>(value));
	case LogicalTypeId::UINTEGER:
		return Value::UINTEGER(static_cast<uint32_t>(value));
	default:
		return Value::UBIGINT(value);
	}
}

//! The casts done natively; false hands the cast to the stable API. Everything done here gives
//! what the engine's DefaultCastAs gives; the only native cast that can fail, the TIMESTAMPTZ
//! parse, throws the engine's ConversionException text, which DefaultCastAs wraps as CastAs does.
static bool TryNativeCast(const Value &value, const LogicalType &target, Value &result) {
	auto &source = value.type();
	if (source == target) {
		result = value;
		return true;
	}
	if (value.IsNull()) {
		result = Value(target);
		return true;
	}
	if (target.id() == LogicalTypeId::VARIANT && target.ForeignText().empty()) {
		result = Value::VariantOf(value);
		return true;
	}
	if (IsStringFamily(target)) {
		// VARCHAR <-> JSON is a relabel (the payload is shared); everything else renders as its text
		result = Value::WithType(IsStringFamily(source) ? value : Value(value.ToString()), target);
		return true;
	}
	if (target.id() == LogicalTypeId::TIMESTAMP_TZ && target.ForeignText().empty()) {
		if (IsStringFamily(source)) {
			int64_t micros;
			string error;
			if (!internal::ParseTimestampTZ(value.StringPayload(), micros, error)) {
				throw ConversionException(error);
			}
			result = Value::TIMESTAMPTZ(timestamp_tz_t(micros));
			return true;
		}
		int64_t micros;
		if (internal::ForeignTimestampMicros(value, micros)) {
			result = Value::TIMESTAMPTZ(timestamp_tz_t(micros));
			return true;
		}
		return false;
	}
	if (!IsNative(value)) {
		return false;
	}
	auto from = source.id();
	auto to = target.id();
	if (!target.ForeignText().empty()) {
		return false;
	}
	if (IsSignedId(from)) {
		auto v = value.SignedPayload();
		if (IsSignedId(to) && FitsSigned(v, to)) {
			result = MakeSigned(to, v);
			return true;
		}
		if (IsUnsignedId(to) && v >= 0 && FitsUnsigned(static_cast<uint64_t>(v), to)) {
			result = MakeUnsigned(to, static_cast<uint64_t>(v));
			return true;
		}
		if (to == LogicalTypeId::DOUBLE) {
			result = Value::DOUBLE(static_cast<double>(v));
			return true;
		}
		if (to == LogicalTypeId::FLOAT) {
			result = Value::FLOAT(static_cast<float>(v));
			return true;
		}
		return false;
	}
	if (IsUnsignedId(from)) {
		auto v = value.UnsignedPayload();
		if (IsUnsignedId(to) && FitsUnsigned(v, to)) {
			result = MakeUnsigned(to, v);
			return true;
		}
		if (IsSignedId(to) && v <= static_cast<uint64_t>(NumericLimits<int64_t>::Maximum()) &&
		    FitsSigned(static_cast<int64_t>(v), to)) {
			result = MakeSigned(to, static_cast<int64_t>(v));
			return true;
		}
		if (to == LogicalTypeId::DOUBLE) {
			result = Value::DOUBLE(static_cast<double>(v));
			return true;
		}
		if (to == LogicalTypeId::FLOAT) {
			result = Value::FLOAT(static_cast<float>(v));
			return true;
		}
		return false;
	}
	if (from == LogicalTypeId::FLOAT && to == LogicalTypeId::DOUBLE) {
		result = Value::DOUBLE(value.FloatingPayload());
		return true;
	}
	return false;
}

Value Value::DefaultCastAs(const LogicalType &target_type, bool strict) const {
	(void)strict;
	Value result;
	bool done;
	try {
		done = TryNativeCast(*this, target_type, result);
	} catch (const ConversionException &ex) {
		// the engine's Value::CastAs reports every failed cast this way
		throw InvalidInputException("Failed to cast value: %s", ex.RawMessage());
	}
	if (done) {
		return result;
	}
	// the engine's own cast, which reports its failures the same way
	return internal::ForeignCast(*this, target_type);
}

std::optional<Value> Value::DefaultTryCastAs(const LogicalType &target_type, string *error_message, bool strict) const {
	try {
		return DefaultCastAs(target_type, strict);
	} catch (std::exception &ex) {
		if (error_message) {
			*error_message = ErrorData(ex).RawMessage();
		}
		return std::nullopt;
	}
}

//! The value cast to `target` for a GetValue<T>, as the engine's GetValueInternal does.
static Value ForGetValue(const Value &value, LogicalTypeId target) {
	if (value.IsNull()) {
		throw InternalException("Calling GetValueInternal on a value that is NULL");
	}
	if (value.type().id() == target && !value.Foreign()) {
		return value;
	}
	return value.DefaultCastAs(LogicalType(target));
}

template <>
bool Value::GetValue() const {
	return ForGetValue(*this, LogicalTypeId::BOOLEAN).unsigned_value != 0;
}

#define DUCKDB_AWS_SHIM_GET_SIGNED(CTYPE, ID)                                                                          \
	template <>                                                                                                        \
	CTYPE Value::GetValue() const {                                                                                    \
		return static_cast<CTYPE>(ForGetValue(*this, LogicalTypeId::ID).signed_value);                                 \
	}
#define DUCKDB_AWS_SHIM_GET_UNSIGNED(CTYPE, ID)                                                                        \
	template <>                                                                                                        \
	CTYPE Value::GetValue() const {                                                                                    \
		return static_cast<CTYPE>(ForGetValue(*this, LogicalTypeId::ID).unsigned_value);                               \
	}
DUCKDB_AWS_SHIM_GET_SIGNED(int8_t, TINYINT)
DUCKDB_AWS_SHIM_GET_SIGNED(int16_t, SMALLINT)
DUCKDB_AWS_SHIM_GET_SIGNED(int32_t, INTEGER)
DUCKDB_AWS_SHIM_GET_SIGNED(int64_t, BIGINT)
DUCKDB_AWS_SHIM_GET_UNSIGNED(uint8_t, UTINYINT)
DUCKDB_AWS_SHIM_GET_UNSIGNED(uint16_t, USMALLINT)
DUCKDB_AWS_SHIM_GET_UNSIGNED(uint32_t, UINTEGER)
DUCKDB_AWS_SHIM_GET_UNSIGNED(uint64_t, UBIGINT)
#undef DUCKDB_AWS_SHIM_GET_SIGNED
#undef DUCKDB_AWS_SHIM_GET_UNSIGNED

template <>
float Value::GetValue() const {
	return static_cast<float>(ForGetValue(*this, LogicalTypeId::FLOAT).floating_value);
}

template <>
double Value::GetValue() const {
	return ForGetValue(*this, LogicalTypeId::DOUBLE).floating_value;
}

template <>
string Value::GetValue() const {
	return ToString();
}

template <>
timestamp_tz_t Value::GetValue() const {
	return timestamp_tz_t(ForGetValue(*this, LogicalTypeId::TIMESTAMP_TZ).signed_value);
}

template <>
interval_t Value::GetValue() const {
	return ForGetValue(*this, LogicalTypeId::INTERVAL).interval_value;
}

const string &StringValue::Get(const Value &value) {
	return value.StringPayload();
}

bool BooleanValue::Get(const Value &value) {
	if (value.IsNull() || value.type().id() != LogicalTypeId::BOOLEAN) {
		throw InternalException("BooleanValue::Get on a %s value", value.IsNull() ? "NULL" : value.type().ToString());
	}
	return value.UnsignedPayload() != 0;
}

static const vector<Value> &NestedChildren(const Value &value, LogicalTypeId expected) {
	if (value.type().id() != expected) {
		throw InternalException("shim: expected a %s value, got %s", LogicalType(expected).ToString(),
		                        value.type().ToString());
	}
	return value.ChildValues();
}

const vector<Value> &StructValue::GetChildren(const Value &value) {
	return NestedChildren(value, LogicalTypeId::STRUCT);
}

const vector<Value> &ListValue::GetChildren(const Value &value) {
	return NestedChildren(value, LogicalTypeId::LIST);
}

const vector<Value> &MapValue::GetChildren(const Value &value) {
	return NestedChildren(value, LogicalTypeId::MAP);
}

//===--------------------------------------------------------------------===//
// ErrorData
//===--------------------------------------------------------------------===//
static ExceptionType ExceptionTypeFromName(const string &name) {
	for (uint8_t i = 0; i <= static_cast<uint8_t>(ExceptionType::OUT_OF_MEMORY); i++) {
		auto type = static_cast<ExceptionType>(i);
		if (name == ExceptionTypeName(type)) {
			return type;
		}
	}
	return ExceptionType::INVALID;
}

//! Reads a JSON string at `pos` (just past its opening quote); false when malformed.
static bool ReadJSONString(const string &text, idx_t &pos, string &result) {
	result.clear();
	while (pos < text.size()) {
		char c = text[pos++];
		if (c == '"') {
			return true;
		}
		if (c != '\\') {
			result += c;
			continue;
		}
		if (pos >= text.size()) {
			return false;
		}
		char escaped = text[pos++];
		switch (escaped) {
		case 'n':
			result += '\n';
			break;
		case 't':
			result += '\t';
			break;
		case 'r':
			result += '\r';
			break;
		case 'b':
			result += '\b';
			break;
		case 'f':
			result += '\f';
			break;
		case 'u': {
			if (pos + 4 > text.size()) {
				return false;
			}
			auto code = std::strtoul(text.substr(pos, 4).c_str(), nullptr, 16);
			pos += 4;
			if (code < 0x80) {
				result += static_cast<char>(code);
			} else if (code < 0x800) {
				result += static_cast<char>(0xC0 | (code >> 6));
				result += static_cast<char>(0x80 | (code & 0x3F));
			} else {
				result += static_cast<char>(0xE0 | (code >> 12));
				result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
				result += static_cast<char>(0x80 | (code & 0x3F));
			}
			break;
		}
		default:
			result += escaped;
		}
	}
	return false;
}

void ErrorData::Parse(const string &text) {
	// ErrorData(const string &): JSON from an engine-style what(), else the text itself
	if (text.empty() || text[0] != '{') {
		if (text == std::bad_alloc().what()) {
			type = ExceptionType::OUT_OF_MEMORY;
			raw_message = "Allocation failure";
		} else {
			raw_message = text;
		}
	} else {
		idx_t pos = 1;
		while (pos < text.size()) {
			while (pos < text.size() && text[pos] != '"' && text[pos] != '}') {
				pos++;
			}
			if (pos >= text.size() || text[pos] == '}') {
				break;
			}
			pos++;
			string key, value;
			if (!ReadJSONString(text, pos, key)) {
				break;
			}
			while (pos < text.size() && text[pos] != '"') {
				pos++;
			}
			pos++;
			if (!ReadJSONString(text, pos, value)) {
				break;
			}
			if (key == "exception_type") {
				type = ExceptionTypeFromName(value);
			} else if (key == "exception_message") {
				raw_message = value;
			}
		}
	}
	raw_message = StringUtil::Replace(raw_message, string("\0", 1), "\\0");
	message = string(ExceptionTypeName(type)) + " Error: " + raw_message;
}

ErrorData::ErrorData(const std::exception &ex) {
	if (auto shim = dynamic_cast<const Exception *>(&ex)) {
		type = shim->GetType();
		raw_message = StringUtil::Replace(shim->RawMessage(), string("\0", 1), "\\0");
		message = string(ExceptionTypeName(type)) + " Error: " + raw_message;
		return;
	}
	Parse(ex.what());
}

ErrorData::ErrorData(const string &text) {
	Parse(text);
}

void ErrorData::Throw() const {
	throw Exception(type, raw_message);
}

//===--------------------------------------------------------------------===//
// HTTP
//===--------------------------------------------------------------------===//
HTTPUtil &HTTPUtil::Get(DatabaseInstance &) {
	static HTTPUtil util; // trivially destructible
	return util;
}

namespace {
struct HTTPStatusEntry {
	int32_t code;
	const char *message;
};

// The engine's HTTP status table (http_util.cpp), in its order.
constexpr HTTPStatusEntry HTTP_STATUS_TABLE[] = {
    {100, "Continue"},
    {101, "Switching Protocol"},
    {102, "Processing"},
    {103, "Early Hints"},
    {200, "OK"},
    {201, "Created"},
    {202, "Accepted"},
    {203, "Non-Authoritative Information"},
    {204, "No Content"},
    {205, "Reset Content"},
    {206, "Partial Content"},
    {207, "Multi-Status"},
    {208, "Already Reported"},
    {226, "IM Used"},
    {300, "Multiple Choices"},
    {301, "Moved Permanently"},
    {302, "Found"},
    {303, "See Other"},
    {304, "Not Modified"},
    {305, "Use Proxy"},
    {306, "unused"},
    {307, "Temporary Redirect"},
    {308, "Permanent Redirect"},
    {400, "Bad Request"},
    {401, "Unauthorized"},
    {402, "Payment Required"},
    {403, "Forbidden"},
    {404, "Not Found"},
    {405, "Method Not Allowed"},
    {406, "Not Acceptable"},
    {407, "Proxy Authentication Required"},
    {408, "Request Timeout"},
    {409, "Conflict"},
    {410, "Gone"},
    {411, "Length Required"},
    {412, "Precondition Failed"},
    {413, "Payload Too Large"},
    {414, "URI Too Long"},
    {415, "Unsupported Media Type"},
    {416, "Range Not Satisfiable"},
    {417, "Expectation Failed"},
    {418, "I'm a teapot"},
    {421, "Misdirected Request"},
    {422, "Unprocessable Content"},
    {423, "Locked"},
    {424, "Failed Dependency"},
    {425, "Too Early"},
    {426, "Upgrade Required"},
    {428, "Precondition Required"},
    {429, "Too Many Requests"},
    {431, "Request Header Fields Too Large"},
    {451, "Unavailable For Legal Reasons"},
    {501, "Not Implemented"},
    {502, "Bad Gateway"},
    {503, "Service Unavailable"},
    {504, "Gateway Timeout"},
    {505, "HTTP Version Not Supported"},
    {506, "Variant Also Negotiates"},
    {507, "Insufficient Storage"},
    {508, "Loop Detected"},
    {510, "Not Extended"},
    {511, "Network Authentication Required"},
    {500, "Internal Server Error"},
};
} // namespace

HTTPStatusCode HTTPUtil::ToStatusCode(int32_t status_code) {
	if (status_code < 100 || status_code > 599) {
		return HTTPStatusCode::INVALID;
	}
	return static_cast<HTTPStatusCode>(status_code);
}

string HTTPUtil::GetStatusMessage(HTTPStatusCode status) {
	for (auto &entry : HTTP_STATUS_TABLE) {
		if (entry.code == static_cast<int32_t>(status)) {
			return entry.message;
		}
	}
	return "Unknown";
}

HTTPRetryDecision HTTPRetryDecision::Finish() {
	return HTTPRetryDecision(Type::FINISH);
}

HTTPRetryDecision HTTPRetryDecision::Success() {
	return HTTPRetryDecision(Type::SUCCESS);
}

HTTPRetryDecision HTTPRetryDecision::Failure() {
	return HTTPRetryDecision(Type::FAILURE);
}

HTTPRetryDecision HTTPRetryDecision::Correction() {
	return HTTPRetryDecision(Type::CORRECTION);
}

HTTPRetryDecision HTTPRetryDecision::Retry() {
	return HTTPRetryDecision(Type::RETRY);
}

HTTPRetryDecision HTTPRetryDecision::Transient() {
	return HTTPRetryDecision(Type::TRANSIENT);
}

HTTPRetryDecision HTTPRetryDecision::Throttled(const string &retry_after) {
	return HTTPRetryDecision(Type::THROTTLED, retry_after);
}

HTTPRetryBudget::HTTPRetryBudget(const HTTPParams &params, HTTPRetryOutcomeOwner owner_p)
    : retries(params.retries), retry_wait_ms(params.retry_wait_ms), retry_backoff(params.retry_backoff),
      retry_throttled_wait_ms(params.retry_throttled_wait_ms), owner(owner_p) {
}

uint64_t HTTPRetryBudget::ThrottleExtraRetries() const {
	return retries > 0 ? THROTTLE_EXTRA_RETRIES : 0;
}

uint64_t HTTPRetryBudget::Corrections() const {
	const auto accounted = 1 + retries_used;
	return attempts > accounted ? attempts - accounted : 0;
}

uint64_t HTTPRetryBudget::MaxAttempts() const {
	return 1 + retries + ThrottleExtraRetries() + Corrections();
}

void HTTPRetryBudget::RequireCoordinator(const char *what) const {
	if (owner != HTTPRetryOutcomeOwner::COORDINATOR) {
		throw InternalException("HTTP retry budget: %s is the coordinator's decision, but this operation's outcome is "
		                        "owned by the HTTP status; construct the budget with "
		                        "HTTPRetryOutcomeOwner::COORDINATOR",
		                        what);
	}
}

uint64_t HTTPRetryBudget::BackoffMs(uint64_t retry_wait_ms, float retry_backoff, uint64_t retry, uint64_t floor_ms,
                                    uint64_t random_value, bool throttled) {
	D_ASSERT(retry > 0);
	const auto exponent = static_cast<double>(retry - 1);
	const auto base_ms =
	    MinValue<double>(static_cast<double>(retry_wait_ms) * std::pow(static_cast<double>(retry_backoff), exponent),
	                     static_cast<double>(MAX_BACKOFF_MS));
	const auto base = static_cast<uint64_t>(base_ms);
	const auto lower = throttled ? base / 2 : 0;
	const auto jittered = lower + random_value % (base - lower + 1);
	return MaxValue<uint64_t>(jittered, MinValue<uint64_t>(floor_ms, MAX_BACKOFF_MS));
}

static bool ParseFixedDigits(const string &text, idx_t &pos, idx_t count, int64_t &result) {
	result = 0;
	for (idx_t i = 0; i < count; i++, pos++) {
		if (pos >= text.size() || !StringUtil::CharacterIsDigit(text[pos])) {
			return false;
		}
		result = result * 10 + (text[pos] - '0');
	}
	return true;
}

static bool ParseLiteral(const string &text, idx_t &pos, const char *literal) {
	auto len = std::strlen(literal);
	if (text.compare(pos, len, literal) != 0) {
		return false;
	}
	pos += len;
	return true;
}

//! An RFC 7231 IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT") as epoch milliseconds.
static bool TryParseIMFDate(const string &text, int64_t &epoch_ms) {
	static constexpr const char *DAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
	static constexpr const char *MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
	                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	idx_t pos = 0;
	bool day_name = false;
	for (auto day : DAYS) {
		if (text.size() >= 3 && StringUtil::CIEquals(text.substr(0, 3), day)) {
			day_name = true;
		}
	}
	if (!day_name) {
		return false;
	}
	pos = 3;
	int64_t day, year, hour, minute, second;
	if (!ParseLiteral(text, pos, ", ") || !ParseFixedDigits(text, pos, 2, day) || !ParseLiteral(text, pos, " ")) {
		return false;
	}
	int64_t month = 0;
	for (int64_t m = 0; m < 12; m++) {
		if (text.size() >= pos + 3 && StringUtil::CIEquals(text.substr(pos, 3), MONTHS[m])) {
			month = m + 1;
		}
	}
	if (month == 0) {
		return false;
	}
	pos += 3;
	if (!ParseLiteral(text, pos, " ") || !ParseFixedDigits(text, pos, 4, year) || !ParseLiteral(text, pos, " ") ||
	    !ParseFixedDigits(text, pos, 2, hour) || !ParseLiteral(text, pos, ":") ||
	    !ParseFixedDigits(text, pos, 2, minute) || !ParseLiteral(text, pos, ":") ||
	    !ParseFixedDigits(text, pos, 2, second) || !ParseLiteral(text, pos, " GMT") || pos != text.size()) {
		return false;
	}
	static constexpr int64_t NORMAL_DAYS[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	auto max_day = NORMAL_DAYS[month] + (month == 2 && IsLeapYear(year) ? 1 : 0);
	if (day < 1 || day > max_day || hour > 23 || minute > 59 || second > 60) {
		return false;
	}
	auto days = DaysFromCivil(year, month, day);
	epoch_ms = ((days * 24 + hour) * 60 + minute) * 60000 + second * 1000;
	return true;
}

bool HTTPRetryBudget::TryParseRetryAfterMs(const string &retry_after, uint64_t &delay_ms) {
	string value = retry_after;
	StringUtil::Trim(value);
	if (value.empty()) {
		return false;
	}
	// delay-seconds
	idx_t start = value[0] == '+' ? 1 : 0;
	if (start < value.size() &&
	    std::all_of(value.begin() + static_cast<std::ptrdiff_t>(start), value.end(), StringUtil::CharacterIsDigit)) {
		errno = 0;
		auto seconds = std::strtoull(value.c_str() + start, nullptr, 10);
		if (errno == 0) {
			delay_ms = seconds > MAX_BACKOFF_MS / 1000 ? MAX_BACKOFF_MS : seconds * 1000;
			return true;
		}
		return false;
	}
	int64_t target_ms;
	if (!TryParseIMFDate(value, target_ms)) {
		return false;
	}
	const auto now_ms = Timestamp::GetCurrentTimestamp().value / Interval::MICROS_PER_MSEC;
	delay_ms = target_ms > now_ms ? static_cast<uint64_t>(target_ms - now_ms) : 0;
	return true;
}

HTTPRetryStopReason HTTPRetryBudget::Run(const std::function<HTTPRetryDecision()> &attempt) {
	if (!attempt) {
		throw InternalException("HTTP retry loop requires an attempt callback");
	}
	struct RunDepthGuard {
		explicit RunDepthGuard(uint64_t &depth_p) : depth(depth_p) {
			depth++;
		}
		~RunDepthGuard() {
			depth--;
		}
		uint64_t &depth;
	} depth_guard(run_depth);
	for (;;) {
		auto decision = attempt();
		switch (decision.type) {
		case HTTPRetryDecision::Type::SUCCESS:
			RequireCoordinator("a Success decision");
			return HTTPRetryStopReason::NONE;
		case HTTPRetryDecision::Type::FAILURE:
			RequireCoordinator("a Failure decision");
			return HTTPRetryStopReason::NONE;
		case HTTPRetryDecision::Type::FINISH:
			return HTTPRetryStopReason::NONE;
		case HTTPRetryDecision::Type::CORRECTION:
			if (!AdmitCorrection()) {
				return HTTPRetryStopReason::CORRECTION_LIMIT;
			}
			continue;
		default: {
			auto stop_reason = ConsumeAndWait(decision);
			if (stop_reason != HTTPRetryStopReason::NONE) {
				return stop_reason;
			}
		}
		}
	}
}

bool HTTPRetryBudget::AdmitCorrection() {
	if (corrections_admitted >= MAX_CORRECTIONS) {
		return false;
	}
	corrections_admitted++;
	return true;
}

HTTPRetryStopReason HTTPRetryBudget::ConsumeAndWait(const HTTPRetryDecision &decision) {
	const bool throttled = decision.type == HTTPRetryDecision::Type::THROTTLED;
	const auto extra_retries = throttled ? ThrottleExtraRetries() : 0;
	if (retries_used >= retries && retries_used - retries >= extra_retries) {
		return HTTPRetryStopReason::RETRY_LIMIT;
	}
	retries_used++;
	if (throttled) {
		throttled_retries++;
	}
	uint64_t floor_ms = 0;
	if (throttled && !decision.retry_after.empty()) {
		TryParseRetryAfterMs(decision.retry_after, floor_ms);
	}
	const auto wait_ms = throttled ? MaxValue<uint64_t>(retry_wait_ms, retry_throttled_wait_ms) : retry_wait_ms;
	static thread_local std::mt19937_64 engine {std::random_device {}()};
	const auto sleep_ms = BackoffMs(wait_ms, retry_backoff, retries_used, floor_ms, engine(), throttled);
	if (sleep_ms > 0) {
		std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
	}
	return HTTPRetryStopReason::NONE;
}

//===--------------------------------------------------------------------===//
// Function facade
//===--------------------------------------------------------------------===//
VectorStringSlot &VectorStringSlot::operator=(const string_t &value) {
	auto text = value.GetString();
	if (vector.GetType().id() == LogicalTypeId::BLOB) {
		vector.SetValue(index, Value::BLOB_RAW(text));
	} else {
		vector.SetValue(index, Value::WithType(Value(std::move(text)), vector.GetType()));
	}
	return *this;
}

void Vector::SetValue(idx_t index, const Value &value) {
	while (values.size() <= index) {
		values.emplace_back(vector_type);
	}
	// Vector::SetValue casts a value of another type to the vector's
	values[index] = value.type() == vector_type ? value : value.DefaultCastAs(vector_type);
}

Value Vector::GetValue(idx_t index) const {
	if (index >= values.size()) {
		throw InternalException("shim: row %llu of a %llu-row vector", index, values.size());
	}
	return values[index];
}

void Vector::Reference(const Value &value, count_t count) {
	auto cell = value.type() == vector_type ? value : value.DefaultCastAs(vector_type);
	values.assign(count.count, cell);
}

void DataChunk::CheckCardinality(idx_t count_p) {
	for (auto &column : data) {
		if (column.size() != count_p) {
			throw InternalException("shim: a chunk of %llu rows has a column of %llu", count_p, column.size());
		}
	}
	count = count_p;
}

void VectorOperations::DefaultCast(Vector &source, Vector &result, idx_t count) {
	for (idx_t i = 0; i < count; i++) {
		result.SetValue(i, source.GetValue(i).DefaultCastAs(result.GetType()));
	}
}

ClientContext &ExpressionState::GetContext() {
	if (!context) {
		throw InternalException("shim: a scalar function ran without a client context");
	}
	return *context;
}

FunctionSignature &FunctionSignature::AddPositionalOnly(const string &name, const LogicalType &type) {
	Parameter parameter;
	parameter.name = name;
	parameter.type = type;
	parameters.push_back(std::move(parameter));
	return *this;
}

FunctionSignature &FunctionSignature::AddKeywordOnly(const string &name, const LogicalType &type,
                                                     const Value &default_value) {
	Parameter parameter;
	parameter.name = name;
	parameter.type = type;
	parameter.positional = false;
	parameter.has_default = true;
	parameter.default_value = default_value;
	parameters.push_back(std::move(parameter));
	return *this;
}

FunctionSignature &FunctionSignature::WithTypedKwargs(const string &name,
                                                      const std::function<void(TypedKwargs &)> &configure) {
	TypedKwargs kwargs_p;
	configure(kwargs_p);
	kwargs.push_back(KwargsGroup {name, std::move(kwargs_p.entries)});
	return *this;
}

ScalarFunction::ScalarFunction(string name_p, vector<LogicalType> arguments, LogicalType return_type,
                               scalar_function_t function_p)
    : name(std::move(name_p)), function(function_p) {
	for (idx_t i = 0; i < arguments.size(); i++) {
		signature.AddPositionalOnly("col" + std::to_string(i), arguments[i]);
	}
	signature.SetReturnType(std::move(return_type));
}

} // namespace duckdb_aws_shim
