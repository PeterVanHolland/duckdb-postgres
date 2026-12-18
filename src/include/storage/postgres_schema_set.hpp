//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_schema_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "storage/postgres_catalog_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "storage/postgres_schema_entry.hpp"

namespace duckdb {
struct CreateSchemaInfo;

class PostgresSchemaSet : public PostgresCatalogSet {
public:
	explicit PostgresSchemaSet(Catalog &catalog, vector<string> schemas_to_load);

public:
	optional_ptr<CatalogEntry> CreateSchema(PostgresTransaction &transaction, CreateSchemaInfo &info);
	bool GetOnlyCase(PostgresTransaction &transaction, const string &schema_name, string &only_name) override;
	//! A schema entry shares the dropped names of the entry it takes the place of
	optional_ptr<CatalogEntry> CreateEntry(PostgresTransaction &transaction, shared_ptr<CatalogEntry> entry) override;
	//! Removes the schemas from the cache, and their dropped names unless keep_dropped_names is set
	void ClearSchemas(bool keep_dropped_names);

	static string GetInitializeQuery(const vector<string> &schemas);
	static string GetInitializeQueryInformationSchema(const vector<string> &schemas);

protected:
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;
	void LoadEntriesInformationSchema(ClientContext &context, PostgresTransaction &transaction);

protected:
	//! Schema to load - if empty loads all schemas (default behavior)
	vector<string> schemas_to_load;
	mutex dropped_names_lock;
	//! The dropped names of the sets of a schema, by the name of the schema
	unordered_map<string, PostgresSchemaDroppedNames> dropped_names;
};

} // namespace duckdb
