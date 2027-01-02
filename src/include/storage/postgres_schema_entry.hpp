//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_schema_entry.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "storage/postgres_table_set.hpp"
#include "storage/postgres_index_set.hpp"
#include "storage/postgres_type_set.hpp"

namespace duckdb {
class PostgresTransaction;
struct PostgresCacheInvalidation;
struct PostgresIndexedColumns;

//! The names that statements have dropped in the sets of a schema
struct PostgresSchemaDroppedNames {
	shared_ptr<PostgresDroppedNames> tables = make_shared_ptr<PostgresDroppedNames>();
	shared_ptr<PostgresDroppedNames> indexes = make_shared_ptr<PostgresDroppedNames>();
	shared_ptr<PostgresDroppedNames> types = make_shared_ptr<PostgresDroppedNames>();
};

class PostgresSchemaEntry : public SchemaCatalogEntry {
public:
	PostgresSchemaEntry(Catalog &catalog, CreateSchemaInfo &info);
	PostgresSchemaEntry(Catalog &catalog, CreateSchemaInfo &info, unique_ptr<PostgresResultSlice> tables,
	                    unique_ptr<PostgresResultSlice> enums, unique_ptr<PostgresResultSlice> composite_types,
	                    unique_ptr<PostgresResultSlice> indexes);

public:
	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) override;
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
	                                       TableCatalogEntry &table) override;
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CreateViewInfo &info) override;
	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) override;
	optional_ptr<CatalogEntry> CreateTableFunction(CatalogTransaction transaction,
	                                               CreateTableFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreateCopyFunction(CatalogTransaction transaction,
	                                              CreateCopyFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreatePragmaFunction(CatalogTransaction transaction,
	                                                CreatePragmaFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction transaction, CreateTypeInfo &info) override;
	void Alter(CatalogTransaction transaction, AlterInfo &info) override;
	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	void DropEntry(ClientContext &context, DropInfo &info) override;
	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup_info) override;

	//! Uses the dropped names of the schema entry that this one takes the place of
	void ShareDroppedNames(const PostgresSchemaDroppedNames &names);

	static bool SchemaIsInternal(const string &name);
	//! Loads the tables, types and indexes again at the next use, also the sets without entries
	void ReloadContents(ClientContext &context);
	//! Loads the contents of a replaced schema again at the next use, also the types that the cache has
	void ReloadReplacedContents();

	//! Remove an entry from the cache - after it was modified by a statement that was executed in Postgres
	void InvalidateEntry(ClientContext &context, CatalogType type, const string &name, bool dropped);
	//! The name in Postgres of the entry that a DROP statement means by a name
	string GetEntryName(ClientContext &context, CatalogType type, const string &name);
	//! Remove all tables from the cache
	void InvalidateTables();
	//! Takes the tables that Postgres has dropped with their parent out of the cache, the indexes are read again
	void InvalidateDroppedTables(ClientContext &context, const unordered_set<string> &table_names);
	//! Whether the cached table has partitions or inheritance children
	bool TableHasChildren(const string &table_name);
	//! Whether the schema has types or indexes that the connection does not read from Postgres, in the cache or
	//! dropped by a transaction that has not ended or did not commit
	bool HasUnreadEntries(ClientContext &context);
	//! Removes the tables from the cache, the types and the indexes are read again by a connection that reads them
	void ClearReadEntries();
	//! Loads the tables, types and indexes again at the next use, after a statement with CASCADE
	void InvalidateDependents(ClientContext &context);
	//! Remove the entries that Postgres changes together with a table or an index from the cache, when a DDL
	//! statement on that entry is executed. DROP TABLE drops the indexes of the table, and the partitions (or
	//! inheritance children) of the table with their indexes. CREATE INDEX / DROP INDEX on a partitioned table
	//! create / drop the indexes of the partitions. The tables and / or the indexes of the schema are loaded again
	void InvalidateDependentEntries(ClientContext &context, CatalogType type, const string &name);
	//! Updates the indexes after a statement that can drop or rename indexes
	void ReloadIndexes(ClientContext &context, const PostgresCacheInvalidation &invalidation);
	void ReloadIndexes(ClientContext &context);
	void GetIndexedTables(ClientContext &context, vector<PostgresIndexedColumns> &result);
	//! The table of that name when it is in the cache, nothing is loaded
	shared_ptr<CatalogEntry> GetCachedTable(const string &table_name);
	void IndexedColumnsChanged(ClientContext &context, const PostgresIndexedColumns &before,
	                           const PostgresIndexedColumns &after, bool renamed);

private:
	void AlterTable(PostgresTransaction &transaction, RenameTableInfo &info);
	void AlterTable(PostgresTransaction &transaction, RenameColumnInfo &info);
	void AlterTable(PostgresTransaction &transaction, AddColumnInfo &info);
	void AlterTable(PostgresTransaction &transaction, RemoveColumnInfo &info);

	void TryDropEntry(ClientContext &context, CatalogType catalog_type, const string &entry_name);
	//! Drops the entry in Postgres, the cached indexes follow what goes with it
	void DropWithIndexes(ClientContext &context, DropInfo &info, const string &entry_name);
	//! Notes the indexes or the types for the end of the transaction, before a statement changes one of them
	void NoteChange(ClientContext &context, PostgresTransaction &transaction, CatalogType type, const string &name,
	                bool removed = false);

	PostgresCatalogSet &GetCatalogSet(CatalogType type);

private:
	PostgresTableSet tables;
	PostgresIndexSet indexes;
	PostgresTypeSet types;
};

} // namespace duckdb
