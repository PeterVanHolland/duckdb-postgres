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
struct PostgresIndexedColumns;
struct PostgresIndexRows;
struct PostgresChangedIndex;

enum class PostgresIndexChange : uint8_t { NONE, CHANGED, DROPPED };

class PostgresIndexSet : public PostgresInSchemaSet {
public:
	PostgresIndexSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> index_result = nullptr);

public:
	//! row_condition is a condition on the rows that the query joins
	static string GetInitializeQuery(const vector<string> &schemas, const string &row_condition = string());

	optional_ptr<CatalogEntry> CreateIndex(ClientContext &context, PostgresTransaction &transaction,
	                                       CreateIndexInfo &info, TableCatalogEntry &table);
	bool GetOnlyCase(ClientContext &context, PostgresTransaction &transaction, const string &index_name,
	                 string &only_name) override;
	//! Updates the cached indexes after a statement that changed a table
	void TableChanged(ClientContext &context, const string &table_name, const string &new_name = string());
	void GetIndexedTables(ClientContext &context, vector<PostgresIndexedColumns> &result);
	//! Updates the cached indexes of a table that had these columns before the statement
	void ColumnsChanged(ClientContext &context, const string &table_name, const vector<string> &columns_before,
	                    const vector<string> &columns_after, bool renamed);
	//! Reads the indexes again at the next use, false when the connection does not read them
	bool ReloadFromPostgres(ClientContext &context);
	//! A connection with the information schema reads the indexes too once they were read from this server
	bool ReadsFromPostgres(ClientContext &context) override;

protected:
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;
	void LoadEntry(ClientContext &context, PostgresTransaction &transaction, const string &name) override;
	void EntriesCleared() override;
	optional_ptr<CatalogEntry> CreateIndexEntry(PostgresTransaction &transaction, CreateIndexInfo &info,
	                                            const string &table_name,
	                                            const vector<PostgresIndexColumn> &columns = {},
	                                            const vector<PostgresIndexKey> &keys = vector<PostgresIndexKey>(),
	                                            const string &predicate = string(), bool covers_table = false);
	//! Replaces the changed indexes of a table, a rollback brings the old ones back
	void
	ChangeIndexes(ClientContext &context, const string &table_name, const string &new_table_name,
	              const std::function<PostgresIndexChange(CreateIndexInfo &, vector<PostgresIndexColumn> &)> &change);

private:
	//! Whether the name of a definition stands for the row of the table
	bool ReadsTableRow(ClientContext &context, const string &table_name, const string &server_name);
	//! The retained indexes stay as they are cached, the ones of a renamed table keep their definitions
	void CreateEntries(PostgresTransaction &transaction, const vector<PostgresIndexRows> &indexes,
	                   const unordered_set<string> &retained, unordered_map<string, PostgresChangedIndex> &renamed);

protected:
	unique_ptr<PostgresResultSlice> index_result;
	//! Whether indexes of the schema were read from Postgres, the result of the information schema has no rows
	atomic<bool> read_from_postgres;
};

} // namespace duckdb
