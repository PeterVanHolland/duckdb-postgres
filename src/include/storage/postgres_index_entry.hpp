//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_index_entry.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"

namespace duckdb {

//! A key of an index in Postgres, the name of a column or the text of an expression
struct PostgresIndexKey {
	string text;
	bool is_column = false;

	bool operator==(const PostgresIndexKey &other) const {
		return text == other.text && is_column == other.is_column;
	}
};

class PostgresIndexEntry : public IndexCatalogEntry {
public:
	PostgresIndexEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateIndexInfo &info, string table_name);

	string table_name;
	//! The columns in Postgres that an index of the session uses
	vector<string> column_names;
	//! The keys of an index in Postgres, none for an index of the session
	vector<PostgresIndexKey> keys;
	//! The text of the predicate of a partial index that was read from Postgres
	string predicate;

public:
	Identifier GetSchemaName() const override;
	Identifier GetTableName() const override;
	unique_ptr<CreateInfo> GetInfo() const override;
	string ToSQL() const override;
};

} // namespace duckdb
