//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_transaction.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/transaction/transaction.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/map.hpp"
#include "postgres_connection.hpp"
#include "storage/postgres_connection_pool.hpp"

namespace duckdb {
class PostgresCatalog;
class PostgresCatalogSet;
class PostgresColumnCheck;
class PostgresInSchemaSet;
class PostgresSchemaEntry;
class PostgresTableEntry;

enum class PostgresTransactionState { TRANSACTION_NOT_YET_STARTED, TRANSACTION_STARTED, TRANSACTION_FINISHED };

//! A catalog query that gave up a wait for a lock in Postgres
struct PostgresCatalogLockWait : public std::exception {
	PostgresCatalogLockWait(string queries_p, bool use_pool_p) : queries(std::move(queries_p)), use_pool(use_pool_p) {
	}

	const char *what() const noexcept override {
		return "The catalog of Postgres cannot be read while another transaction holds a lock on a table";
	}

	string queries;
	bool use_pool;
};

class PostgresTransaction : public Transaction {
public:
	PostgresTransaction(PostgresCatalog &postgres_catalog, TransactionManager &manager, Context &context);
	~PostgresTransaction() override;

	void Start();
	void Commit(ClientContext &context);
	void Rollback(ClientContext &context);

	PostgresConnection &GetConnectionWithoutTransaction();
	PostgresConnection &GetConnection(ClientContext &context);
	//! ID of the pooled connection used by this transaction
	uint64_t GetPoolConnectionId();

	string GetDSN();
	unique_ptr<PostgresResult> Query(ClientContext &context, const string &query);
	unique_ptr<PostgresResult> QueryWithoutTransaction(ClientContext &context, const string &query);
	vector<unique_ptr<PostgresResult>> ExecuteQueries(ClientContext &context, const string &queries);
	//! Runs queries that read the catalog of Postgres for a catalog cache that is checked for changes made in
	//! Postgres. A transaction that has taken its snapshot in an earlier statement (REPEATABLE READ) reads the
	//! catalog as it was then, while Postgres runs the statements of the transaction with the catalog as it is
	//! now. Such a transaction reads the catalog on another connection - unless it has changed something itself:
	//! only its own connection sees that
	vector<unique_ptr<PostgresResult>> ExecuteCatalogQueries(ClientContext &context, const string &queries);
	//! Reads the catalog like ExecuteCatalogQueries, but on the own connection when the pool has no free one, and
	//! with one snapshot for all queries. current is false when the results have the older snapshot of the
	//! transaction. Without use_pool the own connection reads, another one can have another role
	//! A query that can wait for a lock on a table (waits_for_locks) throws PostgresCatalogLockWait instead
	vector<unique_ptr<PostgresResult>> QueryCatalog(ClientContext &context, const string &queries, bool &current,
	                                                bool use_pool = true, bool waits_for_locks = false);
	//! Waits until the queries get their locks in Postgres
	void WaitForCatalogLock(ClientContext &context, const PostgresCatalogLockWait &wait);
	//! Notes a set that the transaction has changed or read with its own view, for the end of the transaction. A
	//! changed name comes with whether its entry is out of the cache now
	void ReloadAtEnd(ClientContext &context, PostgresInSchemaSet &set, const string &changed_name = string(),
	                 bool removed = false);
	void NoteRemoved(PostgresInSchemaSet &set, const string &name);
	void NoteCreated(PostgresInSchemaSet &set, const shared_ptr<CatalogEntry> &entry);
	//! For the sets that are not read again, also when an error has ended the transaction in Postgres
	void UndoChanges();
	void UndoChangesAfterError(ClientContext &context);
	//! Notes a set that was just loaded if the snapshot of the transaction is older than the active statement
	void ReloadAfterOlderSnapshot(ClientContext &context, PostgresInSchemaSet &set);
	//! Notes a set of which one entry was just read if the snapshot of the transaction is older than the active
	//! statement, the set is loaded again after the transaction, also after a commit. Returns whether it is older
	bool ReloadAfterOlderRead(ClientContext &context, PostgresInSchemaSet &set);
	//! Reads the list of schemas again after the transaction, which has read it with an older snapshot
	void ReloadSchemasAtEnd();
	//! Notes that the transaction creates a schema or an index
	void NoteCatalogChange();
	//! Notes a schema that a statement of the transaction has dropped or created, with what the cache had for its name
	void NoteChangedSchema(const string &name, shared_ptr<CatalogEntry> before);
	void NoteCreatedSchema(CatalogEntry &schema);
	//! Called before a statement that drops or creates a schema looks it up, see PostgresSchemaSet::ChangesStarted
	void SchemaChangeStarts();
	bool HasCreatedSchema(const string &name, bool ignore_case = false);
	//! Whether a clear can have removed a schema or index of the transaction
	bool LostCatalogChanges(ClientContext &context);
	//! The condition that the transaction has written a catalog row of Postgres
	static string OwnRowCondition(const string &row);
	//! Reads the catalog here and, with an older snapshot, on a free pool connection. False if the pool has none
	bool QueryCatalogViews(ClientContext &context, const string &query, vector<unique_ptr<PostgresResult>> &views);
	static PostgresTransaction &Get(ClientContext &context, Catalog &catalog);
	//! The query number of the query that runs in the client context
	static idx_t GetActiveQuery(ClientContext &context);
	static string GetBeginTransactionQuery(PostgresIsolationLevel isolation_level, AccessMode access_mode);

	optional_ptr<CatalogEntry> ReferenceEntry(shared_ptr<CatalogEntry> &entry);

	string GetTemporarySchema(ClientContext &context);

	PostgresTransactionState GetTransactionState() const {
		return transaction_state;
	}

	//! Staleness checks compare the cached entries with what a new connection sees in Postgres. A transaction can see
	//! something else: an older snapshot, or its own changes. It loads an entry (name) or all the entries (empty
	//! name) of a catalog set only once for a revision marker (signature) that a check has found in Postgres
	void SetReconciled(PostgresCatalogSet &catalog_set, const string &name, const string &signature, idx_t checked_at);
	//! Whether the transaction has already loaded the entry for this revision marker
	bool IsReconciled(PostgresCatalogSet &catalog_set, const string &name, const string &signature, idx_t checked_at);
	//! PostgresStalenessCheck::checked_at of the last check for which IsReconciled has returned true
	idx_t ReconciledAt(PostgresCatalogSet &catalog_set, const string &name);
	//! The entry was created, changed or dropped by this transaction: it is not checked until the transaction ends
	void SetOwnChange(PostgresCatalogSet &catalog_set, const string &name);

	//! Remembers an entry that the active statement has looked up by name
	void RecordLookup(ClientContext &context, PostgresCatalogSet &catalog_set, const string &name);
	//! Removes the entries that the active statement has looked up from the cache - it has failed with an error
	//! that an entry that is not the same in Postgres any more can cause. Returns the number of removed entries
	idx_t InvalidateStatementLookups(ClientContext &context);
	//! Notes that the active statement drops a cached table that has partitions or children
	void NoteDroppedParent(ClientContext &context) {
		dropped_parent_query = GetActiveQuery(context);
	}

	//! Passes the check of the columns of a query that is pushed down to the bind of its postgres_query: they are
	//! described in the same round trip as the query
	void SetColumnCheck(const string &sql, unique_ptr<PostgresColumnCheck> check);
	//! Returns NULL when there is nothing to check
	unique_ptr<PostgresColumnCheck> TakeColumnCheck(const string &sql);

	//! Locks the connection of the transaction for a use that spans more than one request - e.g. a COPY, which
	//! another scan of the same statement must not interleave with
	unique_lock<mutex> LockConnection() {
		return unique_lock<mutex>(connection_lock);
	}

private:
	PostgresCatalog &postgres_catalog;
	PostgresPoolConnection connection;
	//! Held while a scan uses the connection, see LockConnection
	mutex connection_lock;
	//! Makes starting the transaction on first use atomic
	mutex transaction_state_lock;
	PostgresTransactionState transaction_state;
	//! The number of the query that has started the Postgres transaction, see ExecuteCatalogQueries
	idx_t started_query = MAXIMUM_QUERY_ID;
	//! Whether the transaction has written something in Postgres (it has a transaction id)
	bool has_written = false;
	AccessMode access_mode;
	PostgresIsolationLevel isolation_level;
	string temporary_schema;
	mutex referenced_entries_lock;
	reference_map_t<CatalogEntry, shared_ptr<CatalogEntry>> referenced_entries;
	struct NotedSet {
		idx_t load_count;
		unordered_map<string, shared_ptr<CatalogEntry>> changed;
		//! The changed names whose entry the transaction has taken out of the cache or replaced
		unordered_set<string> removed;
		//! The entries that the transaction has created under these names
		vector<shared_ptr<CatalogEntry>> created;
		//! Whether a rollback undoes the changes at once, for a connection with the information schema
		bool undo_at_once = false;
		//! Whether a rollback reads the set again after the undo, the connection can have read its own changes
		bool reload_after_undo = false;
		//! Whether an entry of the set was read alone with an older snapshot
		bool older_read = false;
	};
	//! Protected by referenced_entries_lock
	reference_map_t<PostgresInSchemaSet, NotedSet> reload_sets;
	//! The sets that know of a change by the transaction until it ends, protected by referenced_entries_lock
	reference_set_t<PostgresInSchemaSet> changing_sets;
	//! Protected by referenced_entries_lock
	bool reload_schemas = false;
	//! The clears of the cache at the start of the transaction
	idx_t start_clears;
	//! Whether the transaction has created a schema or an index
	atomic<bool> catalog_changed {false};
	//! The schemas changed since the last clear with their entries from before the transaction, and the created entries
	unordered_map<string, shared_ptr<CatalogEntry>> changed_schemas;
	vector<shared_ptr<CatalogEntry>> created_schemas;
	//! The clears of the cache when the transaction has changed a schema the last time
	idx_t schema_clears = 0;
	//! Whether the transaction has told the list of schemas that it changes a schema, see SchemaChangeStarts
	bool changes_schemas = false;
	struct ReconciledEntry {
		string signature;
		idx_t checked_at = 0;
	};
	//! Protects reconciled and statement_lookups
	mutex staleness_lock;
	map<pair<const PostgresCatalogSet *, string>, ReconciledEntry> reconciled;
	//! The entries that the statement with the query number statement_lookups_query has looked up
	vector<pair<reference<PostgresCatalogSet>, string>> statement_lookups;
	idx_t statement_lookups_query = 0;
	//! The query number of the statement that NoteDroppedParent has noted
	atomic<idx_t> dropped_parent_query {0};
	mutex column_checks_lock;
	unordered_map<string, unique_ptr<PostgresColumnCheck>> column_checks;

private:
	//! Retrieves the connection **without** starting a transaction if none is active
	PostgresConnection &GetConnectionRaw();
	//! Whether the catalog queries of the transaction see everything that was committed before the active statement
	bool SeesCurrentCatalog(ClientContext &context);
	//! Whether the transaction has written something in Postgres, or that is not known
	bool HasWritten(ClientContext &context);
	//! Ends a started transaction in Postgres with a ROLLBACK
	void RollbackInPostgres(ClientContext &context);
	//! The queries of QueryCatalog, bounded queries give up a wait for a lock in Postgres
	vector<unique_ptr<PostgresResult>> RunCatalogQueries(ClientContext &context, const string &queries, bool &current,
	                                                     bool use_pool, bool bounded);

	string GetBeginTransactionQuery();
	//! Marks the noted sets for a reload, after a commit only the ones that were loaded in between or have
	//! older_read
	void ReloadSets(bool committed);
};

} // namespace duckdb
