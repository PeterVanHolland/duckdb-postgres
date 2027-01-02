//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_schema_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>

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
	optional_ptr<CatalogEntry> CreateSchema(ClientContext &context, PostgresTransaction &transaction,
	                                        CreateSchemaInfo &info);
	bool GetOnlyCase(ClientContext &context, PostgresTransaction &transaction, const string &schema_name,
	                 string &only_name) override;
	//! A schema entry shares the dropped names of the entry it takes the place of
	optional_ptr<CatalogEntry> CreateEntry(PostgresTransaction &transaction, shared_ptr<CatalogEntry> entry) override;

	//! Whether the database is attached with all of its schemas, or with a list of schemas that has this one
	bool IncludesSchema(const string &name) const {
		return schemas_to_load.empty() ||
		       std::find(schemas_to_load.begin(), schemas_to_load.end(), name) != schemas_to_load.end();
	}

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
