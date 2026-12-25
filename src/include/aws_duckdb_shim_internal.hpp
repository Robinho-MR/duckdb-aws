#pragma once

// Shim internals shared by the two shim translation units: aws_duckdb_shim.cpp (the
// vocabulary itself, no stable-API dependency) and aws_duckdb_shim_cxx.cpp (the parts built on
// duckdb_cpp.hpp: casts through a Factory, the connection facades). Not for the library files.

#include "aws_duckdb_shim.hpp"

namespace duckdb_aws_shim {
namespace internal {

//! A cast the shim does not perform natively, through the stable API's cast of the bound
//! connection. Throws when no connection is bound to the calling thread.
Value ForeignCast(const Value &value, const LogicalType &target);
//! The engine's text of a value outside the native renderings (nested values, intervals).
string ForeignToString(const Value &value);
//! The engine's SQL spelling of a composite or foreign type.
string ForeignTypeToString(const LogicalType &type);
//! The microseconds of a DATE or TIMESTAMP-family value held foreign, as the engine's default
//! cast to TIMESTAMP WITH TIME ZONE gives them (no time zone applied). False for other types.
bool ForeignTimestampMicros(const Value &value, int64_t &micros);
//! The text a foreign value renders as.
const string &ForeignText(const ShimForeignValue &value);

//! The engine's default (non-ICU) VARCHAR -> TIMESTAMP WITH TIME ZONE parse. Returns false
//! and sets `error` (the engine's message) when the text does not parse.
bool ParseTimestampTZ(const string &text, int64_t &micros, string &error);
//! The engine's default TIMESTAMP WITH TIME ZONE -> VARCHAR rendering (UTC, "+00").
string RenderTimestampTZ(int64_t micros);
//! The engine's rendering of a DOUBLE / FLOAT (shortest round-trip text).
string RenderDouble(double value);
string RenderFloat(float value);
//! The engine's JSON rendering of an exception: {"exception_type":...,"exception_message":...}.
string ExceptionJSON(ExceptionType type, const string &message);

} // namespace internal
} // namespace duckdb_aws_shim
