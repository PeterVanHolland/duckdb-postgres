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
	void ReloadAtNextUse();
	//! The number of loads that have ended
	idx_t LoadCount() const {
		return loads_ended;
	}
	//! Whether a load has ended since the count was read, or is running
	bool LoadedSince(idx_t count) const {
		idx_t started = loads_started;
		idx_t ended = loads_ended;
		return ended != count || started != ended;
	}

protected:
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;
	void EntriesCleared() override;

private:
	//! retained: the cached indexes that stay. renamed: the definitions of cached indexes whose table was renamed
	void CreateEntries(PostgresTransaction &transaction, PostgresResult &result, idx_t start, idx_t end,
	                   const unordered_set<string> &retained, unordered_map<string, unique_ptr<CreateInfo>> &renamed);

protected:
	unique_ptr<PostgresResultSlice> index_result;
	//! Whether the result of the schema load is older than a change of the tables
	atomic<bool> reload {false};
	atomic<idx_t> loads_started {0};
	atomic<idx_t> loads_ended {0};
};

} // namespace duckdb
