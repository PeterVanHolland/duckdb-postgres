//===----------------------------------------------------------------------===//
//                         DuckDB
//
// postgres_storage.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/storage/storage_extension.hpp"

namespace duckdb {

class PostgresStorageExtension : public StorageExtension {
public:
	PostgresStorageExtension();

	//! The schemas that a value of the SCHEMA option names
	static vector<string> ExtractSchemas(const Value &value);
};

} // namespace duckdb
