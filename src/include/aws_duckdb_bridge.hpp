#pragma once

// The meeting point of the aws_sdk_models library's vocabulary (aws_duckdb_shim.hpp) and the
// stable C++ API (duckdb_cpp.hpp), for the translation units on the edge between them:
// aws_duckdb_shim_cxx.cpp and aws_sdk_bridge.cpp. Never include it from a library file, and
// never together with an engine header.

#include "aws_duckdb_shim.hpp"
#include "duckdb_cpp.hpp"

namespace duckdb_aws_shim {

//! A value outside the shim's modelled subset, held as the stable API's own value.
class ShimForeignValue {
public:
	ShimForeignValue(duckdb::cxx::Value value_p, string text_p) : value(std::move(value_p)), text(std::move(text_p)) {
	}

	duckdb::cxx::Value value;
	//! The value's text, as the engine renders it.
	string text;
};

//! The database a connection belongs to.
struct ShimInstance {
	explicit ShimInstance(duckdb::cxx::InstanceRef instance_p) : instance(std::move(instance_p)) {
	}
	duckdb::cxx::InstanceRef instance;
};

//! Binds the calling thread to a connection for the duration of one SQL entry point (a bind,
//! init or exec callback): the library's ClientContext, casts and facades reach the stable API
//! through it. Scopes nest (a callback that runs SQL re-entering the extension); each restores
//! the previous binding.
class ShimCallScope {
public:
	explicit ShimCallScope(duckdb::cxx::Context &context);
	~ShimCallScope();
	ShimCallScope(const ShimCallScope &) = delete;
	ShimCallScope &operator=(const ShimCallScope &) = delete;

	//! The connection's ClientContext, alive as long as the connection.
	ClientContext &Facade() {
		return *facade;
	}

private:
	shared_ptr<ClientContext> facade;
	const void *previous;
};

//! The stable-API context of the innermost binding of `facade` on this thread; throws when it is not bound.
duckdb::cxx::Context &BoundContext(ClientContext &facade);

//! Conversions between the two value models.
Value FromCxx(const duckdb::cxx::Value &value, duckdb::cxx::Factory &factory);
duckdb::cxx::Value ToCxx(const Value &value, duckdb::cxx::Factory &factory);
LogicalType FromCxxType(const duckdb::cxx::LogicalType &type);
duckdb::cxx::LogicalType ToCxxType(const LogicalType &type, duckdb::cxx::Factory &factory);

//! Call inside a catch handler: rethrows the exception in flight as the stable API's exception of
//! the same type and message (a shim Exception), or as it is (anything else).
[[noreturn]] void RethrowAsCxx();
//! Call inside a catch handler: rethrows a stable-API exception as the shim's Exception of the
//! same type and message, anything else as it is.
[[noreturn]] void RethrowAsShim();

} // namespace duckdb_aws_shim
