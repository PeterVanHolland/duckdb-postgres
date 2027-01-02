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

	optional_ptr<CatalogEntry> CreateIndex(ClientContext &context, PostgresTransaction &transaction,
	                                       CreateIndexInfo &info, TableCatalogEntry &table);
	bool GetOnlyCase(ClientContext &context, PostgresTransaction &transaction, const string &index_name,
	                 string &only_name) override;
	//! Loads the indexes again at the next use and after the transaction, a statement has changed the tables
	void ReloadAtNextUse(ClientContext &context);
	using PostgresInSchemaSet::ReloadAtNextUse;

protected:
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;
	void EntriesCleared() override;

private:
	//! retained: the cached indexes that stay. renamed: the definitions of cached indexes whose table was renamed
	void CreateEntries(PostgresTransaction &transaction, PostgresResult &result, idx_t start, idx_t end,
	                   const unordered_set<string> &retained, unordered_map<string, unique_ptr<CreateInfo>> &renamed);

protected:
	unique_ptr<PostgresResultSlice> index_result;
};

} // namespace duckdb
