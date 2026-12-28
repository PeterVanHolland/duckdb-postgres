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

//! A column that the definition of an index of the session names
struct PostgresIndexColumn {
	//! The name in Postgres, as the session has it
	string name;
	//! The name in the definition of the index
	string definition_name;
};

class PostgresIndexEntry : public IndexCatalogEntry {
public:
	PostgresIndexEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateIndexInfo &info, string table_name);

	string table_name;
	vector<PostgresIndexColumn> columns;
	//! The keys of an index in Postgres, none for an index of the session
	vector<PostgresIndexKey> keys;
	//! The text of the predicate of a partial index that was read from Postgres
	string predicate;
	//! Whether an index that was read from Postgres is valid and spans the children of its table
	bool covers_table = false;

public:
	Identifier GetSchemaName() const override;
	Identifier GetTableName() const override;
	unique_ptr<CreateInfo> GetInfo() const override;
	string ToSQL() const override;

private:
	//! Describes an index that was read from Postgres as DuckDB builds it, when its table is in the cache
	void SetDuckDBIndex(CreateIndexInfo &info) const;
};

} // namespace duckdb
