//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_index_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "storage/postgres_catalog_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "storage/postgres_index_entry.hpp"

namespace duckdb {
class PostgresSchemaEntry;
class TableCatalogEntry;

class PostgresIndexSet : public PostgresInSchemaSet {
public:
	PostgresIndexSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> index_result = nullptr);

public:
	static string GetInitializeQuery(const vector<string> &schemas);

	optional_ptr<CatalogEntry> CreateIndex(PostgresTransaction &transaction, CreateIndexInfo &info,
	                                       TableCatalogEntry &table);
	bool GetOnlyCase(PostgresTransaction &transaction, const string &index_name, string &only_name) override;
	//! Loads the indexes again at the next use and after the transaction, a statement has changed the tables
	void ReloadAtNextUse(ClientContext &context);
	using PostgresInSchemaSet::ReloadAtNextUse;

protected:
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;

protected:
	unique_ptr<PostgresResultSlice> index_result;
};

} // namespace duckdb
