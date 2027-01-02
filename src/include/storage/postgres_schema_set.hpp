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
	//! A transaction has read the list of schemas with an older snapshot
	void OlderReadStarted();
	//! That transaction has ended, the list is read again at the next use
	void OlderReadEnded();
	//! The start and the end of a transaction that changes a schema. The schemas that are loaded in between are
	//! checked again when the list is read after the end
	void ChangesStarted();
	void ChangesEnded();
	//! Whether Postgres has a schema of this name for the transaction
	bool Exists(ClientContext &context, PostgresTransaction &transaction, const string &schema_name);
	//! Notes a schema that a CREATE SCHEMA IF NOT EXISTS has found for the check at a later read of the list
	void NoteFoundSchema(CatalogEntry &schema);
	//! Reads the list of schemas again, once per statement unless always is set
	void ReloadList(ClientContext &context, PostgresTransaction &transaction, bool always = false);
	//! Whether the attachment loads a schema of this name
	bool Loads(const string &schema_name) const;
	//! With the staleness check, reads the list of schemas again, once per statement. Returns whether the check is on
	bool ReloadStaleList(ClientContext &context, PostgresTransaction &transaction);
	//! Clears the cache, the schemas with types or indexes that the connection does not read from Postgres stay
	void ClearSchemas(ClientContext &context);
	//! Reads the tables, types and indexes of the schemas again that were loaded beside a transaction under the
	//! names that it has changed and committed
	void ChangesCommitted(const changed_entries_t &changed);
	//! Undoes the schema changes of a transaction that did not commit, clears are the clears of the cache before them
	void UndoChanges(PostgresTransaction &transaction, const changed_entries_t &changed,
	                 const vector<shared_ptr<CatalogEntry>> &created, idx_t clears);

protected:
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;
	void LoadEntry(ClientContext &context, PostgresTransaction &transaction, const string &name) override;
	bool LoadsLostEntry(ClientContext &context, PostgresTransaction &transaction, string &name) override;
	//! Caches a schema that the information schema lists
	void AddListedSchema(ClientContext &context, PostgresTransaction &transaction, const string &name, bool older);
	//! Caches a schema, older marks it for the check at a later read of the list. The rollback of the transaction
	//! undoes a schema that it has created instead
	void NoteListedSchema(PostgresTransaction &transaction, shared_ptr<CatalogEntry> schema, bool older);
	//! Loads these schemas with their tables, types and indexes, all schemas for an empty list. Returns whether the
	//! snapshot of the read is a current one
	bool LoadSchemas(ClientContext &context, PostgresTransaction &transaction, const vector<string> &schemas);
	//! Returns whether the snapshot of the read is a current one
	bool LoadEntriesInformationSchema(ClientContext &context, PostgresTransaction &transaction);
	//! Drops the schemas of an older snapshot that Postgres no longer has and loads the ones that are missing.
	//! Returns whether the snapshots of its reads are current ones
	bool ReloadEntries(ClientContext &context, PostgresTransaction &transaction);
	//! Whether no transaction has changed a schema since the statement of the context has started
	bool ChangesEndedBefore(ClientContext &context);
	//! Notes the start or the end of a transaction that changes a schema
	void NoteChange();
	//! Drops the schemas that are noted as older and that the list does not have
	void RetainOlderEntries(const unordered_set<string> &names, bool information_schema, bool changing);
	void EntriesCleared() override;
	void EntryStays(const shared_ptr<CatalogEntry> &entry) override;

protected:
	//! Schema to load - if empty loads all schemas (default behavior)
	vector<string> schemas_to_load;
	mutex dropped_names_lock;
	//! The dropped names of the sets of a schema, by the name of the schema
	unordered_map<string, PostgresSchemaDroppedNames> dropped_names;
	//! Orders the rollbacks of transactions that have changed schemas
	mutex undo_lock;
	//! The transactions that have read the list with an older snapshot and have not ended
	atomic<idx_t> older_readers {0};
	//! The transactions that change a schema and have not ended
	atomic<idx_t> changers {0};
	//! The number of the next query when a transaction that changes a schema last started or ended
	atomic<idx_t> changed_at {0};
	//! The statements below this number have the list of a current snapshot, with the load lock held
	idx_t list_read_before = 0;
	//! Whether the cache has the list of schemas, a cleared cache is loaded as a whole. Used with the load lock held
	bool list_loaded = false;
	//! The schemas that were read with an older snapshot or beside such a change and not looked at again since,
	//! with the load lock held
	unordered_map<string, weak_ptr<CatalogEntry>> older_entries;
	//! The schemas that a clear has left in the cache until the list is loaded, with the load lock held
	unordered_map<string, weak_ptr<CatalogEntry>> kept_entries;
};

} // namespace duckdb
