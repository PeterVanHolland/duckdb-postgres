#include "storage/postgres_transaction.hpp"
#include "postgres_column_check.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "storage/postgres_catalog.hpp"
#include "storage/postgres_catalog_set.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "postgres_oauth.hpp"
#include "postgres_result.hpp"

namespace duckdb {

PostgresTransaction::PostgresTransaction(PostgresCatalog &postgres_catalog, TransactionManager &manager,
                                         Context &context)
    : Transaction(manager, context), postgres_catalog(postgres_catalog), access_mode(postgres_catalog.access_mode),
      isolation_level(postgres_catalog.isolation_level), start_clears(postgres_catalog.CacheClears()) {
	auto oauth_token_holder = SetThreadLocalOAuthTokenFromSessionOption(context);
	connection = postgres_catalog.GetConnectionPool().Acquire();
}

PostgresTransaction::~PostgresTransaction() {
	// a commit that has failed is a rollback
	ReloadSets(false);
	for (auto &set : changing_sets) {
		set.get().ChangeEnded();
	}
	if (changes_schemas) {
		// the transaction has ended in Postgres, a load of the list of schemas can wait there for its locks
		postgres_catalog.SchemaChangesEnded();
	}
}

void PostgresTransaction::Start() {
	transaction_state = PostgresTransactionState::TRANSACTION_NOT_YET_STARTED;
}
void PostgresTransaction::Commit(ClientContext &context) {
	if (transaction_state == PostgresTransactionState::TRANSACTION_STARTED) {
		transaction_state = PostgresTransactionState::TRANSACTION_FINISHED;
		// the commit is not cancelled when the query is interrupted: its outcome would be unknown
		auto &con = GetConnectionRaw();
		auto result = con.QueryNoInterrupt(context, "COMMIT");
		// Postgres ends a failed transaction with a rollback and reports that in the command tag only. A scan that
		// was stopped before the end of its result is cancelled without an error when the query is interrupted
		// (or runs out of time) while the rest of the result is discarded, that fails the transaction of the scan
		bool stream_cancelled = con.ResetStreamCancelled();
		if (stream_cancelled && StringUtil::CIEquals(PQcmdStatus(result->res), "ROLLBACK")) {
			throw TransactionException("the transaction was rolled back by the Postgres server: one of its "
			                           "queries was cancelled when the query was interrupted");
		}
	}
	ReloadSets(true);
}
void PostgresTransaction::Rollback(ClientContext &context) {
	ReloadSets(false);
	auto &con = GetConnectionRaw();
	// nothing that still runs on the connection is needed (the query has failed or was interrupted in the middle of
	// a result or of a COPY), do not wait for it to complete
	con.CancelActiveCommand();
	con.ResetStreamCancelled();
	RollbackInPostgres(context);
}

void PostgresTransaction::RollbackInPostgres(ClientContext &context) {
	if (transaction_state != PostgresTransactionState::TRANSACTION_STARTED) {
		return;
	}
	transaction_state = PostgresTransactionState::TRANSACTION_FINISHED;
	auto &con = GetConnectionRaw();
	// the connection is closed when the command cannot be cancelled, the server rolls back the transaction then.
	// The rollback of an interrupted query runs while the client context still reports the interrupt
	if (con.IsOpen()) {
		con.QueryNoInterrupt(context, "ROLLBACK");
	}
}

string PostgresTransaction::GetBeginTransactionQuery() {
	return GetBeginTransactionQuery(isolation_level, access_mode);
}

string PostgresTransaction::GetBeginTransactionQuery(PostgresIsolationLevel isolation_level, AccessMode access_mode) {
	string result = "BEGIN TRANSACTION ISOLATION LEVEL ";
	switch (isolation_level) {
	case PostgresIsolationLevel::READ_COMMITTED:
		result += "READ COMMITTED";
		break;
	case PostgresIsolationLevel::REPEATABLE_READ:
		result += "REPEATABLE READ";
		break;
	case PostgresIsolationLevel::SERIALIZABLE:
		result += "SERIALIZABLE";
		break;
	default:
		throw InternalException("Unsupported isolation level");
	}
	if (access_mode == AccessMode::READ_ONLY) {
		result += " READ ONLY";
	}
	return result;
}

PostgresConnection &PostgresTransaction::GetConnectionWithoutTransaction() {
	if (transaction_state == PostgresTransactionState::TRANSACTION_STARTED) {
		throw std::runtime_error("Execution without a Transaction is not possible if a Transaction already started");
	}
	if (access_mode == AccessMode::READ_ONLY) {
		throw std::runtime_error("Execution without a Transaction is not possible in Read Only Mode");
	}
	return connection.GetConnection();
}

PostgresConnection &PostgresTransaction::GetConnection(ClientContext &context) {
	auto &con = GetConnectionRaw();
	lock_guard<mutex> guard(transaction_state_lock);
	if (transaction_state == PostgresTransactionState::TRANSACTION_NOT_YET_STARTED) {
		transaction_state = PostgresTransactionState::TRANSACTION_STARTED;
		started_query = GetActiveQuery(context);
		string query = GetBeginTransactionQuery();
		con.Execute(context, query);
	}
	return con;
}

uint64_t PostgresTransaction::GetPoolConnectionId() {
	return connection.Id();
}

PostgresConnection &PostgresTransaction::GetConnectionRaw() {
	return connection.GetConnection();
}

string PostgresTransaction::GetDSN() {
	return GetConnectionRaw().GetDSN();
}

unique_ptr<PostgresResult> PostgresTransaction::Query(ClientContext &context, const string &query) {
	auto &con = GetConnectionRaw();
	unique_lock<mutex> guard(transaction_state_lock);
	if (transaction_state == PostgresTransactionState::TRANSACTION_NOT_YET_STARTED) {
		transaction_state = PostgresTransactionState::TRANSACTION_STARTED;
		started_query = GetActiveQuery(context);
		string transaction_start = GetBeginTransactionQuery();
		transaction_start += ";\n";
		return con.Query(context, transaction_start + query);
	}
	guard.unlock();
	return con.Query(context, query);
}

unique_ptr<PostgresResult> PostgresTransaction::QueryWithoutTransaction(ClientContext &context, const string &query) {
	auto &con = GetConnectionRaw();
	if (transaction_state == PostgresTransactionState::TRANSACTION_STARTED) {
		throw std::runtime_error("Execution without a Transaction is not possible if a Transaction already started");
	}
	if (access_mode == AccessMode::READ_ONLY) {
		throw std::runtime_error("Execution without a Transaction is not possible in Read Only Mode");
	}
	return con.Query(context, query);
}

vector<unique_ptr<PostgresResult>> PostgresTransaction::ExecuteQueries(ClientContext &context, const string &queries) {
	auto &con = GetConnectionRaw();
	unique_lock<mutex> guard(transaction_state_lock);
	if (transaction_state == PostgresTransactionState::TRANSACTION_NOT_YET_STARTED) {
		transaction_state = PostgresTransactionState::TRANSACTION_STARTED;
		started_query = GetActiveQuery(context);
		string transaction_start = GetBeginTransactionQuery();
		transaction_start += ";\n";
		return con.ExecuteQueries(context, transaction_start + queries);
	}
	guard.unlock();
	return con.ExecuteQueries(context, queries);
}

bool PostgresTransaction::SeesCurrentCatalog(ClientContext &context) {
	lock_guard<mutex> guard(transaction_state_lock);
	if (transaction_state != PostgresTransactionState::TRANSACTION_STARTED) {
		// the first query takes the snapshot
		return true;
	}
	if (isolation_level == PostgresIsolationLevel::READ_COMMITTED) {
		// every query has its own snapshot
		return true;
	}
	// the snapshot was taken by the active statement
	return started_query == GetActiveQuery(context);
}

bool PostgresTransaction::HasWritten(ClientContext &context) {
	if (has_written) {
		return true;
	}
	if (access_mode == AccessMode::READ_ONLY) {
		return false;
	}
	// a transaction gets its id when it writes something for the first time (also to the catalog)
	auto version = postgres_catalog.GetPostgresVersion();
	if (version.type_v != PostgresInstanceType::POSTGRES && version.type_v != PostgresInstanceType::AURORA) {
		return true;
	}
	string query;
	if (version >= PostgresVersion(13, 0)) {
		query = "SELECT pg_current_xact_id_if_assigned() IS NOT NULL";
	} else if (version >= PostgresVersion(10, 0)) {
		query = "SELECT txid_current_if_assigned() IS NOT NULL";
	} else {
		return true;
	}
	auto result = GetConnectionRaw().Query(context, query);
	has_written = result->GetBool(0, 0);
	return has_written;
}

vector<unique_ptr<PostgresResult>> PostgresTransaction::ExecuteCatalogQueries(ClientContext &context,
                                                                              const string &queries) {
	if (SeesCurrentCatalog(context) || HasWritten(context)) {
		return ExecuteQueries(context, queries);
	}
	auto pool_connection = postgres_catalog.GetConnectionPool().Acquire();
	return pool_connection.GetConnection().ExecuteQueries(context, queries);
}

static bool IsLockTimeout(std::exception &ex) {
	ErrorData error(ex);
	auto sqlstate = error.ExtraInfo().find("sqlstate");
	return sqlstate != error.ExtraInfo().end() && sqlstate->second == "55P03";
}

vector<unique_ptr<PostgresResult>> PostgresTransaction::RunCatalogQueries(ClientContext &context, const string &queries,
                                                                          bool &current, bool use_pool, bool bounded) {
	current = SeesCurrentCatalog(context);
	PostgresPoolConnection pool_connection;
	bool pooled = false;
	if (!current && use_pool && !HasWritten(context)) {
		// a new connection of the pool needs the token of the session
		auto oauth_token_holder = SetThreadLocalOAuthTokenFromSessionOption(context.GetContext());
		pooled = postgres_catalog.GetConnectionPool().TryGetConnection(pool_connection);
	}
	if (!pooled && !bounded) {
		return ExecuteQueries(context, queries);
	}
	// the queries give up a wait for a lock after 100 ms, a shorter limit of the session stays
	string lock_timeout;
	if (bounded) {
		lock_timeout = "SELECT set_config('lock_timeout', '100', true) FROM pg_settings "
		               "WHERE name = 'lock_timeout' AND setting::BIGINT NOT BETWEEN 1 AND 100;\n";
	}
	vector<unique_ptr<PostgresResult>> results;
	if (pooled) {
		current = true;
		auto begin = GetBeginTransactionQuery(PostgresIsolationLevel::REPEATABLE_READ, AccessMode::READ_ONLY);
		results = pool_connection.GetConnection().ExecuteQueries(context,
		                                                         begin + ";\n" + lock_timeout + queries + "COMMIT;\n");
	} else {
		// the savepoint takes the setting back and keeps a query that gave up out of the transaction of the user
		const string end_savepoint =
		    "ROLLBACK TO SAVEPOINT duckdb_catalog_query;\nRELEASE SAVEPOINT duckdb_catalog_query;\n";
		try {
			results =
			    ExecuteQueries(context, "SAVEPOINT duckdb_catalog_query;\n" + lock_timeout + queries + end_savepoint);
		} catch (std::exception &ex) {
			if (IsLockTimeout(ex)) {
				GetConnectionRaw().Execute(context, end_savepoint);
			}
			throw;
		}
	}
	if (bounded) {
		// the first result is the one of the setting
		results.erase(results.begin());
	}
	return results;
}

vector<unique_ptr<PostgresResult>> PostgresTransaction::QueryCatalog(ClientContext &context, const string &queries,
                                                                     bool &current, bool use_pool,
                                                                     bool waits_for_locks) {
	auto version = postgres_catalog.GetPostgresVersion();
	bool is_postgres =
	    version.type_v == PostgresInstanceType::POSTGRES || version.type_v == PostgresInstanceType::AURORA;
	if (!waits_for_locks || !is_postgres || version < PostgresVersion(9, 3)) {
		return RunCatalogQueries(context, queries, current, use_pool, false);
	}
	try {
		return RunCatalogQueries(context, queries, current, use_pool, true);
	} catch (std::exception &ex) {
		if (!IsLockTimeout(ex)) {
			throw;
		}
	}
	throw PostgresCatalogLockWait(queries, use_pool);
}

void PostgresTransaction::WaitForCatalogLock(ClientContext &context, const PostgresCatalogLockWait &wait) {
	bool current;
	RunCatalogQueries(context, wait.queries, current, wait.use_pool, false);
}

void PostgresTransaction::ReloadAtEnd(ClientContext &context, PostgresInSchemaSet &set, const string &changed_name,
                                      bool removed) {
	shared_ptr<CatalogEntry> before;
	if (!changed_name.empty()) {
		before = set.GetEntryFromBefore(changed_name);
	}
	lock_guard<mutex> l(referenced_entries_lock);
	auto &noted = reload_sets.emplace(set, NotedSet {set.LoadCount(), {}}).first->second;
	// another connection can have read the set since the transaction noted it first
	noted.reload_after_undo = noted.reload_after_undo || set.ReadsFromPostgres(context);
	if (!changed_name.empty()) {
		// the entry from before the first change of the transaction
		noted.changed.emplace(changed_name, std::move(before));
		// the information schema has no types and no indexes
		noted.undo_at_once = PostgresUtils::UseInformationSchemaIntrospection(context);
		if (removed) {
			noted.removed.insert(changed_name);
		}
		if (changing_sets.insert(set).second) {
			set.ChangeStarted();
		}
	}
}

void PostgresTransaction::NoteRemoved(PostgresInSchemaSet &set, const string &name) {
	lock_guard<mutex> l(referenced_entries_lock);
	auto noted = reload_sets.find(set);
	if (noted != reload_sets.end() && noted->second.changed.count(name) > 0) {
		noted->second.removed.insert(name);
	}
}

void PostgresTransaction::NoteCreated(PostgresInSchemaSet &set, const shared_ptr<CatalogEntry> &entry) {
	auto name = entry->name.GetIdentifierName();
	lock_guard<mutex> l(referenced_entries_lock);
	auto noted = reload_sets.find(set);
	if (noted != reload_sets.end() && noted->second.changed.count(name) > 0) {
		noted->second.removed.insert(name);
		noted->second.created.push_back(entry);
	}
}

void PostgresTransaction::UndoChanges() {
	for (auto &entry : reload_sets) {
		auto &noted = entry.second;
		if (!noted.undo_at_once) {
			continue;
		}
		// only the entries that the transaction has taken out come back
		changed_entries_t removed;
		for (auto &name : noted.removed) {
			removed.emplace(name, noted.changed.at(name));
		}
		entry.first.get().UndoChanges(*this, removed, noted.created);
		noted.changed.clear();
		noted.removed.clear();
		noted.created.clear();
	}
	if (!changed_schemas.empty()) {
		postgres_catalog.UndoSchemaChanges(*this, changed_schemas, created_schemas, schema_clears);
		changed_schemas.clear();
		created_schemas.clear();
	}
}

void PostgresTransaction::UndoChangesAfterError(ClientContext &context) {
	if (transaction_state != PostgresTransactionState::TRANSACTION_STARTED ||
	    !GetConnectionRaw().InFailedTransaction()) {
		return;
	}
	// Postgres has taken the changes of the transaction back and other transactions can change the entries
	UndoChanges();
	// a query that failed inside a savepoint has left the locks of the transaction, its end gives them back
	RollbackInPostgres(context);
}

void PostgresTransaction::ReloadAfterOlderSnapshot(ClientContext &context, PostgresInSchemaSet &set) {
	if (!SeesCurrentCatalog(context)) {
		// an older snapshot still has what was dropped since
		ReloadAtEnd(context, set);
	}
}

bool PostgresTransaction::ReloadAfterOlderRead(ClientContext &context, PostgresInSchemaSet &set) {
	if (SeesCurrentCatalog(context)) {
		return false;
	}
	ReloadAtEnd(context, set);
	lock_guard<mutex> l(referenced_entries_lock);
	reload_sets.at(set).older_read = true;
	return true;
}

void PostgresTransaction::ReloadSchemasAtEnd() {
	lock_guard<mutex> l(referenced_entries_lock);
	if (!reload_schemas) {
		reload_schemas = true;
		postgres_catalog.OlderSchemaReadStarted();
	}
}

void PostgresTransaction::NoteCatalogChange() {
	catalog_changed = true;
}

void PostgresTransaction::NoteChangedSchema(const string &name, shared_ptr<CatalogEntry> before) {
	lock_guard<mutex> l(referenced_entries_lock);
	if (schema_clears != postgres_catalog.CacheClears()) {
		// the entries from before are older than the clear, their names stay changed
		for (auto &entry : changed_schemas) {
			entry.second = nullptr;
		}
		schema_clears = postgres_catalog.CacheClears();
	}
	// the entry from before the first change of the transaction
	changed_schemas.emplace(name, std::move(before));
}

void PostgresTransaction::SchemaChangeStarts() {
	lock_guard<mutex> l(referenced_entries_lock);
	if (!changes_schemas) {
		changes_schemas = true;
		postgres_catalog.SchemaChangesStarted();
	}
}

bool PostgresTransaction::HasCreatedSchema(const string &name, bool ignore_case) {
	lock_guard<mutex> l(referenced_entries_lock);
	for (auto &schema : created_schemas) {
		auto &created_name = schema->name.GetIdentifierName();
		if (ignore_case ? StringUtil::CIEquals(created_name, name) : created_name == name) {
			return true;
		}
	}
	return false;
}

void PostgresTransaction::NoteCreatedSchema(CatalogEntry &schema) {
	NoteChangedSchema(schema.name.GetIdentifierName(), nullptr);
	lock_guard<mutex> l(referenced_entries_lock);
	created_schemas.push_back(referenced_entries.at(schema));
}

bool PostgresTransaction::LostCatalogChanges(ClientContext &context) {
	if (!catalog_changed || start_clears == postgres_catalog.CacheClears()) {
		return false;
	}
	// the own rows need Postgres 13 and the catalog tables
	auto version = postgres_catalog.GetPostgresVersion();
	bool is_postgres =
	    version.type_v == PostgresInstanceType::POSTGRES || version.type_v == PostgresInstanceType::AURORA;
	return is_postgres && version >= PostgresVersion(13, 0) &&
	       !PostgresUtils::UseInformationSchemaIntrospection(context);
}

string PostgresTransaction::OwnRowCondition(const string &row) {
	return row + ".xmin = pg_current_xact_id()::xid";
}

void PostgresTransaction::ReloadSets(bool committed) {
	if (!committed) {
		UndoChanges();
	} else if (!changed_schemas.empty()) {
		postgres_catalog.SchemaChangesCommitted(changed_schemas);
	}
	for (auto &entry : reload_sets) {
		auto &set = entry.first.get();
		if (!committed && entry.second.undo_at_once && !entry.second.reload_after_undo && !entry.second.older_read) {
			continue;
		}
		if (!committed) {
			set.ReloadAtNextUse(std::move(entry.second.changed));
		} else if (entry.second.older_read || set.LoadedSince(entry.second.load_count)) {
			// what was committed is what the cache has, unless the set or an entry of it was read with another view
			set.ReloadAtNextUse();
		}
	}
	reload_sets.clear();
	if (reload_schemas) {
		reload_schemas = false;
		postgres_catalog.OlderSchemaReadEnded();
	}
	changed_schemas.clear();
	created_schemas.clear();
}

bool PostgresTransaction::QueryCatalogViews(ClientContext &context, const string &query,
                                            vector<unique_ptr<PostgresResult>> &views) {
	bool sees_current_catalog = SeesCurrentCatalog(context);
	views.push_back(Query(context, query));
	if (sees_current_catalog) {
		return true;
	}
	// others can have committed since the snapshot was taken, the pool is not waited for
	PostgresPoolConnection pool_connection;
	{
		// a new connection of the pool needs the token of the session
		auto oauth_token_holder = SetThreadLocalOAuthTokenFromSessionOption(context);
		if (!postgres_catalog.GetConnectionPool().TryGetConnection(pool_connection)) {
			return false;
		}
	}
	for (auto &view : pool_connection.GetConnection().ExecuteQueries(context, query)) {
		views.push_back(std::move(view));
	}
	return true;
}

optional_ptr<CatalogEntry> PostgresTransaction::ReferenceEntry(shared_ptr<CatalogEntry> &entry) {
	auto &ref = *entry;
	lock_guard<mutex> l(referenced_entries_lock);
	referenced_entries.emplace(ref, entry);
	return ref;
}

void PostgresTransaction::SetReconciled(PostgresCatalogSet &catalog_set, const string &name, const string &signature,
                                        idx_t checked_at) {
	lock_guard<mutex> l(staleness_lock);
	auto &entry = reconciled[make_pair(&catalog_set, name)];
	if (entry.checked_at == MAXIMUM_QUERY_ID) {
		// changed by this transaction
		return;
	}
	entry.signature = signature;
	entry.checked_at = checked_at;
}

bool PostgresTransaction::IsReconciled(PostgresCatalogSet &catalog_set, const string &name, const string &signature,
                                       idx_t checked_at) {
	lock_guard<mutex> l(staleness_lock);
	auto entry = reconciled.find(make_pair(&catalog_set, name));
	if (entry == reconciled.end()) {
		return false;
	}
	if (entry->second.checked_at == MAXIMUM_QUERY_ID) {
		return true;
	}
	if (entry->second.signature != signature) {
		return false;
	}
	entry->second.checked_at = MaxValue<idx_t>(entry->second.checked_at, checked_at);
	return true;
}

idx_t PostgresTransaction::ReconciledAt(PostgresCatalogSet &catalog_set, const string &name) {
	lock_guard<mutex> l(staleness_lock);
	auto entry = reconciled.find(make_pair(&catalog_set, name));
	return entry == reconciled.end() ? 0 : entry->second.checked_at;
}

void PostgresTransaction::SetOwnChange(PostgresCatalogSet &catalog_set, const string &name) {
	lock_guard<mutex> l(staleness_lock);
	auto &entry = reconciled[make_pair(&catalog_set, name)];
	entry.signature.clear();
	entry.checked_at = MAXIMUM_QUERY_ID;
}

void PostgresTransaction::RecordLookup(ClientContext &context, PostgresCatalogSet &catalog_set, const string &name) {
	idx_t query_number = GetActiveQuery(context);
	lock_guard<mutex> l(staleness_lock);
	if (statement_lookups_query != query_number) {
		statement_lookups.clear();
		statement_lookups_query = query_number;
	}
	for (auto &lookup : statement_lookups) {
		if (&lookup.first.get() == &catalog_set && lookup.second == name) {
			return;
		}
	}
	statement_lookups.emplace_back(catalog_set, name);
}

idx_t PostgresTransaction::InvalidateStatementLookups(ClientContext &context) {
	idx_t query_number = GetActiveQuery(context);
	if (dropped_parent_query == query_number) {
		// Postgres can no longer name the partitions and children that it has dropped with the table
		postgres_catalog.InvalidateCachedDependents(context);
	}
	vector<pair<reference<PostgresCatalogSet>, string>> lookups;
	{
		lock_guard<mutex> l(staleness_lock);
		if (statement_lookups_query != query_number) {
			return 0;
		}
		lookups = std::move(statement_lookups);
		statement_lookups.clear();
	}
	idx_t invalidated = 0;
	for (auto &lookup : lookups) {
		if (lookup.first.get().InvalidateEntry(lookup.second)) {
			invalidated++;
			lookup.first.get().EntryChangedInPostgres(context);
		}
	}
	return invalidated;
}

void PostgresTransaction::SetColumnCheck(const string &sql, unique_ptr<PostgresColumnCheck> check) {
	lock_guard<mutex> l(column_checks_lock);
	if (!check || check->Empty()) {
		column_checks.erase(sql);
		return;
	}
	column_checks[sql] = std::move(check);
}

unique_ptr<PostgresColumnCheck> PostgresTransaction::TakeColumnCheck(const string &sql) {
	lock_guard<mutex> l(column_checks_lock);
	auto entry = column_checks.find(sql);
	if (entry == column_checks.end()) {
		return nullptr;
	}
	auto check = std::move(entry->second);
	column_checks.erase(entry);
	return check;
}

string PostgresTransaction::GetTemporarySchema(ClientContext &context) {
	if (temporary_schema.empty()) {
		auto result = Query(context, "SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema();");
		if (result->Count() < 1) {
			// no temporary tables exist yet in this connection
			// create a random temporary table and return
			Query(context, "CREATE TEMPORARY TABLE __internal_temporary_table(i INTEGER)");
			result = Query(context, "SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema();");
			if (result->Count() < 1) {
				throw BinderException("Could not find temporary schema pg_temp_NNN for this connection");
			}
		}
		temporary_schema = result->GetString(0, 0);
	}
	return temporary_schema;
}

idx_t PostgresTransaction::GetActiveQuery(ClientContext &context) {
	return context.transaction.GetActiveQuery();
}

PostgresTransaction &PostgresTransaction::Get(ClientContext &context, Catalog &catalog) {
	return Transaction::Get(context, catalog).Cast<PostgresTransaction>();
}

} // namespace duckdb
