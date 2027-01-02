#include "storage/postgres_catalog_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"

#include "storage/postgres_catalog.hpp"
#include "storage/postgres_transaction.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "storage/postgres_schema_entry.hpp"
#include "duckdb/main/database_manager.hpp"

namespace duckdb {

static thread_local idx_t held_load_locks = 0;

struct PostgresLoadLock {
	explicit PostgresLoadLock(mutex &load_lock) : guard(load_lock) {
		held_load_locks++;
	}
	~PostgresLoadLock() {
		Unlock();
	}
	void Unlock() {
		if (guard.owns_lock()) {
			guard.unlock();
			held_load_locks--;
		}
	}

	unique_lock<mutex> guard;
};

//! Waits for a lock in Postgres without a load lock, which the holder of that lock can need, and loads again
template <class LOAD>
static auto RetryAfterLockWait(ClientContext &context, PostgresTransaction &transaction, LOAD &&load)
    -> decltype(load()) {
	while (true) {
		try {
			return load();
		} catch (PostgresCatalogLockWait &wait) {
			if (held_load_locks > 0) {
				throw;
			}
			transaction.WaitForCatalogLock(context, wait);
		}
	}
}

//! When more entries than this have changed in Postgres, all the entries of the set are loaded again with one
//! query instead of one query per entry
static constexpr idx_t MAX_ENTRY_RELOADS = 8;

bool PostgresDroppedNames::Contains(const string &name) {
	lock_guard<mutex> l(lock);
	return names.find(name) != names.end();
}

void PostgresDroppedNames::Insert(const string &name) {
	lock_guard<mutex> l(lock);
	names.insert(name);
}

PostgresCatalogSet::PostgresCatalogSet(Catalog &catalog, bool is_loaded_p)
    : catalog(catalog), is_loaded(is_loaded_p), loading_thread(thread_id()),
      dropped_entries(make_shared_ptr<PostgresDroppedNames>()) {
}

void PostgresCatalogSet::ShareDroppedNames(shared_ptr<PostgresDroppedNames> names) {
	dropped_entries = std::move(names);
}

optional_ptr<shared_ptr<CatalogEntry>> PostgresCatalogSet::FindEntryLocked(const string &name, string &entry_name) {
	entry_name = name;
	auto entry = entries.find(name);
	if (entry != entries.end()) {
		return &entry->second;
	}
	// check the case insensitive map
	auto name_entry = entry_map.find(name);
	if (name_entry == entry_map.end()) {
		return nullptr;
	}
	entry_name = name_entry->second;
	entry = entries.find(entry_name);
	if (entry == entries.end()) {
		return nullptr;
	}
	return &entry->second;
}

idx_t PostgresCatalogSet::FindOtherCaseLocked(const string &name, string &other_name) {
	idx_t count = 0;
	for (auto &cached : entries) {
		if (cached.first != name && StringUtil::CIEquals(cached.first, name)) {
			other_name = cached.first;
			count++;
		}
	}
	return count;
}

optional_ptr<CatalogEntry> PostgresCatalogSet::GetOtherCaseOfDropped(ClientContext &context,
                                                                     PostgresTransaction &transaction,
                                                                     const string &name, const string &dropped_name) {
	// a name that was dropped itself keeps its meaning
	if (dropped_entries->Contains(name) || !dropped_entries->Contains(dropped_name)) {
		return nullptr;
	}
	// the cache does not tell which entries Postgres has (it can be stale, a table without columns is not loaded)
	string other_name;
	if (!GetOnlyCase(context, transaction, name, other_name)) {
		return nullptr;
	}
	{
		lock_guard<mutex> l(entry_lock);
		auto entry = entries.find(other_name);
		if (entry != entries.end()) {
			auto result = transaction.ReferenceEntry(entry->second);
			if (SupportReload()) {
				transaction.RecordLookup(context, *this, other_name);
			}
			return result;
		}
	}
	if (!SupportReload()) {
		return nullptr;
	}
	return RetryAfterLockWait(context, transaction, [&]() {
		PostgresLoadLock lock(load_lock);
		return ReloadMissingEntry(context, transaction, other_name);
	});
}

optional_ptr<CatalogEntry>
PostgresCatalogSet::ReloadMissingEntry(ClientContext &context, PostgresTransaction &transaction, const string &name) {
	auto entry = ReloadEntry(context, transaction, name);
	{
		lock_guard<mutex> l(entry_lock);
		invalidated_entries.erase(name);
	}
	if (entry) {
		transaction.RecordLookup(context, *this, name);
	}
	return entry;
}

bool PostgresCatalogSet::LoadsLostEntry(ClientContext &context, PostgresTransaction &transaction, string &name) {
	return transaction.LostCatalogChanges(context);
}

optional_ptr<CatalogEntry> PostgresCatalogSet::LoadLostEntry(ClientContext &context, PostgresTransaction &transaction,
                                                             const string &name) {
	return RetryAfterLockWait(context, transaction, [&]() -> optional_ptr<CatalogEntry> {
		PostgresLoadLock lock(load_lock);
		LoadEntry(context, transaction, name);
		lock_guard<mutex> l(entry_lock);
		auto entry = entries.find(name);
		return entry == entries.end() ? nullptr : transaction.ReferenceEntry(entry->second);
	});
}

optional_ptr<CatalogEntry> PostgresCatalogSet::GetEntry(ClientContext &context, PostgresTransaction &transaction,
                                                        const string &name) {
	// remove the entry from the cache if it was changed in Postgres
	VerifyEntry(context, transaction, name);
	string entry_name;
	{
		auto l = LoadEntriesForRead(context, transaction);
		auto entry = FindEntryLocked(name, entry_name);
		if (entry) {
			auto result = transaction.ReferenceEntry(*entry);
			if (SupportReload()) {
				transaction.RecordLookup(context, *this, entry_name);
			}
			return result;
		}
	}
	// entry not found
	if (!SupportReload()) {
		auto entry = GetOtherCaseOfDropped(context, transaction, name, entry_name);
		// a set with internal dependencies does not load one entry alone
		string lost_name = name;
		if (entry || HasInternalDependencies() || !LoadsLostEntry(context, transaction, lost_name)) {
			return entry;
		}
		if (lost_name != name && dropped_entries->Contains(name)) {
			// a name that was dropped itself keeps its meaning
			return nullptr;
		}
		return LoadLostEntry(context, transaction, lost_name);
	}
	auto mode = StalenessMode(context);
	if (mode != PostgresStalenessMode::PER_ENTRY) {
		auto entry = GetOtherCaseOfDropped(context, transaction, name, entry_name);
		if (entry) {
			return entry;
		}
	}
	// try loading the entry again, maybe there has been a change remotely
	auto reloaded = RetryAfterLockWait(context, transaction, [&]() {
		PostgresLoadLock lock(load_lock);
		auto entry = ReloadMissingEntry(context, transaction, entry_name);
		if (!entry && entry_name != name && mode != PostgresStalenessMode::PER_ENTRY) {
			entry = ReloadMissingEntry(context, transaction, name);
		}
		return entry;
	});
	if (reloaded) {
		return reloaded;
	}
	if (mode != PostgresStalenessMode::PER_ENTRY) {
		return nullptr;
	}
	// Postgres does not have an entry with this name. An entry that was created there since the entries were loaded
	// can have a name that only differs in case: load the new entries, they are compared case insensitively
	VerifyEntries(context, transaction);
	ReloadInvalidatedEntries(context, transaction);
	auto l = LoadEntriesForRead(context, transaction);
	auto entry = FindEntryLocked(name, entry_name);
	// without a marker Postgres has neither a table with the name nor the one that the name is mapped to
	if (!entry && entry_staleness.find(name) == entry_staleness.end() &&
	    entry_staleness.find(entry_name) == entry_staleness.end() && FindOtherCaseLocked(name, entry_name) == 1) {
		entry = &entries.find(entry_name)->second;
	}
	if (!entry) {
		return nullptr;
	}
	auto result = transaction.ReferenceEntry(*entry);
	transaction.RecordLookup(context, *this, entry_name);
	return result;
}

string PostgresCatalogSet::GetStalenessQuery(ClientContext &context, const string &entry_name) const {
	throw InternalException("PostgresCatalogSet does not support GetStalenessQuery");
}

static string TerminateQuery(string query) {
	while (!query.empty() && (StringUtil::CharacterIsSpace(query.back()) || query.back() == ';')) {
		query.pop_back();
	}
	return query + ";\n";
}

PostgresStalenessCheck PostgresCatalogSet::RunStalenessCheck(ClientContext &context, PostgresTransaction &transaction,
                                                             const string &entry_name, bool use_transaction_connection,
                                                             const string &extra_query,
                                                             unique_ptr<PostgresResult> *extra_result) {
	auto &pg_catalog = catalog.Cast<PostgresCatalog>();
	auto mode = StalenessMode(context);
	PostgresStalenessCheck check;
	// read before the queries are sent: the check does not cover a statement that starts while it runs
	check.checked_at = DatabaseManager::Get(context).ActiveQueryNumber();
	// the snapshot is read first: when it is the same in a later check, nothing has changed since this one
	auto snapshot_query = GetSnapshotQuery(context);
	auto query = snapshot_query + TerminateQuery(GetStalenessQuery(context, entry_name)) + extra_query;
	vector<unique_ptr<PostgresResult>> results;
	if (use_transaction_connection) {
		// what the transaction sees, including its own changes - or the catalog as it is now, when the transaction
		// has an older snapshot
		results = transaction.ExecuteCatalogQueries(context, query);
	} else {
		// a short-lived pooled connection, not the one of the transaction: it sees what a statement that starts
		// now sees, and the transaction is not started (pinning a backend with transaction pooling) for the check
		auto connection = pg_catalog.GetConnectionPool().Acquire();
		results = connection.GetConnection().ExecuteQueries(context, query);
	}
	idx_t result_idx = 0;
	idx_t expected_results = (snapshot_query.empty() ? 0 : 1) + 1 + (extra_query.empty() ? 0 : 1);
	if (results.size() != expected_results) {
		throw InvalidInputException("pg_staleness_query must be a single query that returns rows");
	}
	if (!snapshot_query.empty()) {
		auto &snapshot_result = *results[result_idx++];
		if (snapshot_result.Count() != 1 || snapshot_result.ColumnCount() != 1) {
			throw InternalException("Failed to read the snapshot of the Postgres server");
		}
		check.snapshot = snapshot_result.GetString(0, 0);
	}
	auto &result = *results[result_idx++];
	if (result.ColumnCount() < 3) {
		throw InvalidInputException(
		    "pg_staleness_query must return at least 3 columns (identity, name, revision marker), got %llu",
		    result.ColumnCount());
	}
	auto rows = result.Count();
	// never empty, an empty signature is one that is not known
	check.set_signature = "\x02";
	for (idx_t row = 0; row < rows; row++) {
		if (mode == PostgresStalenessMode::PER_ENTRY) {
			string signature = result.GetString(row, 0);
			signature += '\0';
			signature += result.GetString(row, 2);
			check.signatures[result.GetString(row, 1)] = std::move(signature);
			continue;
		}
		check.set_signature += result.GetString(row, 0);
		check.set_signature += '\0';
		check.set_signature += result.GetString(row, 1);
		check.set_signature += '\0';
		check.set_signature += result.GetString(row, 2);
		check.set_signature += '\x01';
	}
	if (extra_result) {
		*extra_result = std::move(results[result_idx]);
	}
	if (!use_transaction_connection && !check.snapshot.empty()) {
		// the snapshot of a transaction can be older than the statements that run in it
		pg_catalog.SetStalenessSnapshot(check.checked_at, check.snapshot);
	}
	return check;
}

void PostgresCatalogSet::LoadEntriesLocked(ClientContext &context, PostgresTransaction &transaction) {
	loading_thread = ThreadUtil::GetThreadId();
	try {
		auto mode = StalenessMode(context);
		PostgresStalenessCheck check;
		if (mode != PostgresStalenessMode::NONE) {
			// the markers are read before the entries and on the same connection: a change that is made in between
			// is found by the next check (the marker is then older than the entry, never the other way around)
			check = RunStalenessCheck(context, transaction, string(), /*use_transaction_connection=*/true);
			VerifyPreloadedEntries(check);
		}
		LoadEntries(context, transaction);
		if (mode != PostgresStalenessMode::NONE) {
			lock_guard<mutex> l(entry_lock);
			entry_staleness.clear();
			for (auto &signature : check.signatures) {
				auto &staleness = entry_staleness[signature.first];
				staleness.signature = signature.second;
				staleness.snapshot = check.snapshot;
				staleness.checked_at = check.checked_at;
			}
			set_signature = mode == PostgresStalenessMode::WHOLE_SET ? check.set_signature : string();
			set_snapshot = check.snapshot;
			set_checked_at = check.checked_at;
		}
	} catch (...) {
		loading_thread = thread_id();
		throw;
	}
	is_loaded = true;
	loading_thread = thread_id();
}

unique_lock<mutex> PostgresCatalogSet::LoadEntriesForRead(ClientContext &context, PostgresTransaction &transaction) {
	while (true) {
		TryLoadEntries(context, transaction);
		unique_lock<mutex> l(entry_lock);
		// the loading thread may read partially loaded entries
		if (is_loaded || loading_thread == ThreadUtil::GetThreadId()) {
			return l;
		}
	}
}

void PostgresCatalogSet::TryLoadEntries(ClientContext &context, PostgresTransaction &transaction) {
	if (is_loaded) {
		return;
	}
	if (HasInternalDependencies() && loading_thread == ThreadUtil::GetThreadId()) {
		return;
	}
	RetryAfterLockWait(context, transaction, [&]() {
		PostgresLoadLock lock(load_lock);
		if (is_loaded) {
			// someone else already loaded while we were waiting for the lock.
			return;
		}
		LoadEntriesLocked(context, transaction);
	});
}

bool PostgresCatalogSet::SnapshotUnchanged(ClientContext &context, idx_t query_number) {
	auto &pg_catalog = catalog.Cast<PostgresCatalog>();
	string snapshot;
	idx_t checked_at;
	if (!pg_catalog.GetStalenessSnapshot(query_number, snapshot, checked_at)) {
		// no check has read the snapshot since the statement has started
		auto snapshot_query = GetSnapshotQuery(context);
		if (snapshot_query.empty()) {
			return false;
		}
		{
			lock_guard<mutex> l(entry_lock);
			if (set_snapshot.empty()) {
				return false;
			}
		}
		checked_at = DatabaseManager::Get(context).ActiveQueryNumber();
		auto connection = pg_catalog.GetConnectionPool().Acquire();
		auto result = connection.GetConnection().Query(context, snapshot_query);
		if (result->Count() != 1 || result->ColumnCount() != 1) {
			throw InternalException("Failed to read the snapshot of the Postgres server");
		}
		snapshot = result->GetString(0, 0);
		pg_catalog.SetStalenessSnapshot(checked_at, snapshot);
	}
	lock_guard<mutex> l(entry_lock);
	if (!is_loaded || set_snapshot != snapshot) {
		return false;
	}
	// no transaction that has written something has completed since the last check of the set
	set_checked_at = MaxValue<idx_t>(set_checked_at, checked_at);
	return true;
}

void PostgresCatalogSet::VerifyEntry(ClientContext &context, PostgresTransaction &transaction, const string &name) {
	auto mode = StalenessMode(context);
	if (mode == PostgresStalenessMode::NONE) {
		return;
	}
	if (mode == PostgresStalenessMode::WHOLE_SET) {
		VerifyEntries(context, transaction);
		return;
	}
	auto &pg_catalog = catalog.Cast<PostgresCatalog>();
	// the entry is checked once per statement: a check that has started after the statement covers everything that
	// was committed before the statement
	idx_t query_number = PostgresTransaction::GetActiveQuery(context);
	string entry_name;
	string entry_snapshot;
	{
		auto l = LoadEntriesForRead(context, transaction);
		if (set_checked_at > query_number) {
			return;
		}
		if (!FindEntryLocked(name, entry_name)) {
			// not cached: the entry is looked up in Postgres
			return;
		}
		auto staleness = entry_staleness.find(entry_name);
		if (staleness != entry_staleness.end()) {
			if (staleness->second.checked_at > query_number) {
				return;
			}
			entry_snapshot = staleness->second.snapshot;
		}
	}
	if (transaction.ReconciledAt(*this, entry_name) > query_number) {
		return;
	}
	string snapshot;
	idx_t snapshot_checked_at;
	if (!entry_snapshot.empty() && pg_catalog.GetStalenessSnapshot(query_number, snapshot, snapshot_checked_at) &&
	    snapshot == entry_snapshot) {
		// another check of this statement has read the snapshot of the server, and it is the one of the last check
		// of this entry: no transaction that has written something has completed in between
		lock_guard<mutex> l(entry_lock);
		auto staleness = entry_staleness.find(entry_name);
		if (staleness != entry_staleness.end() && staleness->second.snapshot == snapshot) {
			staleness->second.checked_at = MaxValue<idx_t>(staleness->second.checked_at, snapshot_checked_at);
			return;
		}
	}
	auto check = RunStalenessCheck(context, transaction, entry_name, /*use_transaction_connection=*/false);

	unique_lock<mutex> l(entry_lock);
	if (!is_loaded) {
		return;
	}
	auto staleness = entry_staleness.find(entry_name);
	if (staleness != entry_staleness.end() && staleness->second.checked_at >= check.checked_at) {
		// checked (or loaded again) in the meantime
		return;
	}
	auto current = check.signatures.find(entry_name);
	string current_signature = current == check.signatures.end() ? string() : current->second;
	if (staleness != entry_staleness.end() && !current_signature.empty() &&
	    staleness->second.signature == current_signature) {
		staleness->second.checked_at = check.checked_at;
		staleness->second.snapshot = check.snapshot;
		return;
	}
	if (transaction.IsReconciled(*this, entry_name, current_signature, check.checked_at)) {
		// the transaction has already loaded the entry for this state of Postgres
		return;
	}
	// changed or dropped in Postgres (or loaded without a marker): the entry is loaded again when it is used
	InvalidateEntryLocked(entry_name);
	transaction.SetReconciled(*this, entry_name, current_signature, check.checked_at);
	l.unlock();
	EntryChangedInPostgres(context);
}

void PostgresCatalogSet::VerifyEntries(ClientContext &context, PostgresTransaction &transaction) {
	auto mode = StalenessMode(context);
	if (mode == PostgresStalenessMode::NONE) {
		return;
	}
	idx_t query_number = PostgresTransaction::GetActiveQuery(context);
	{
		lock_guard<mutex> l(entry_lock);
		if (!is_loaded || set_checked_at > query_number) {
			// when not loaded: the entries are read from Postgres by the caller
			return;
		}
	}
	if (transaction.ReconciledAt(*this, string()) > query_number) {
		return;
	}
	if (SnapshotUnchanged(context, query_number)) {
		return;
	}
	auto check = RunStalenessCheck(context, transaction, string(), /*use_transaction_connection=*/false);

	PostgresLoadLock load_guard(load_lock);
	bool reload = false;
	// the entries that are not the same in Postgres, with their markers there (empty if they do not exist)
	vector<pair<string, string>> changed;
	{
		lock_guard<mutex> l(entry_lock);
		if (!is_loaded || set_checked_at >= check.checked_at) {
			return;
		}
		if (mode == PostgresStalenessMode::WHOLE_SET) {
			if (set_signature == check.set_signature) {
				set_checked_at = check.checked_at;
				return;
			}
			if (transaction.IsReconciled(*this, string(), check.set_signature, check.checked_at)) {
				return;
			}
			reload = true;
		} else {
			for (auto &entry : entries) {
				auto &entry_name = entry.first;
				auto staleness = entry_staleness.find(entry_name);
				if (staleness != entry_staleness.end() && staleness->second.checked_at >= check.checked_at) {
					continue;
				}
				auto current = check.signatures.find(entry_name);
				if (current == check.signatures.end()) {
					// dropped
					changed.emplace_back(entry_name, string());
				} else if (staleness == entry_staleness.end() || staleness->second.signature != current->second) {
					changed.emplace_back(entry_name, current->second);
				} else {
					staleness->second.checked_at = check.checked_at;
					staleness->second.snapshot = check.snapshot;
				}
			}
			for (auto &current : check.signatures) {
				if (entries.find(current.first) != entries.end()) {
					continue;
				}
				auto staleness = entry_staleness.find(current.first);
				if (staleness != entry_staleness.end() && staleness->second.signature == current.second) {
					// could not be loaded before and has not changed since (e.g. a table without columns)
					staleness->second.checked_at = MaxValue<idx_t>(staleness->second.checked_at, check.checked_at);
					continue;
				}
				// created, or removed from the cache before
				changed.emplace_back(current.first, current.second);
			}
			// without the entries that the transaction has already loaded for this state of Postgres
			changed.erase(std::remove_if(changed.begin(), changed.end(),
			                             [&](const pair<string, string> &entry) {
				                             return transaction.IsReconciled(*this, entry.first, entry.second,
				                                                             check.checked_at);
			                             }),
			              changed.end());
			if (changed.size() > MAX_ENTRY_RELOADS) {
				reload = true;
			} else {
				// loaded again by ReloadInvalidatedEntries, or when they are looked up
				for (auto &entry : changed) {
					InvalidateEntryLocked(entry.first);
				}
				set_checked_at = check.checked_at;
				set_snapshot = check.snapshot;
			}
		}
	}
	if (reload) {
		ClearEntriesLocked();
		try {
			LoadEntriesLocked(context, transaction);
		} catch (PostgresCatalogLockWait &) {
			// the next use loads the entries and waits for the lock in Postgres without this lock
			load_guard.Unlock();
			EntryChangedInPostgres(context);
			return;
		}
	}
	if (mode == PostgresStalenessMode::WHOLE_SET) {
		transaction.SetReconciled(*this, string(), check.set_signature, check.checked_at);
	}
	for (auto &entry : changed) {
		transaction.SetReconciled(*this, entry.first, entry.second, check.checked_at);
	}
	load_guard.Unlock();
	if (reload || !changed.empty()) {
		EntryChangedInPostgres(context);
	}
}

void PostgresCatalogSet::ReloadInvalidatedEntries(ClientContext &context, PostgresTransaction &transaction) {
	if (!SupportReload()) {
		return;
	}
	{
		lock_guard<mutex> l(entry_lock);
		if (!is_loaded || invalidated_entries.empty()) {
			return;
		}
	}
	RetryAfterLockWait(context, transaction, [&]() {
		PostgresLoadLock load_guard(load_lock);
		vector<string> names;
		{
			lock_guard<mutex> l(entry_lock);
			if (!is_loaded) {
				return;
			}
			for (auto &name : invalidated_entries) {
				if (entries.find(name) == entries.end()) {
					names.push_back(name);
				}
			}
			invalidated_entries.clear();
		}
		for (idx_t i = 0; i < names.size(); i++) {
			try {
				ReloadEntry(context, transaction, names[i]);
			} catch (...) {
				// keep the entries that were not loaded
				lock_guard<mutex> l(entry_lock);
				invalidated_entries.insert(names.begin() + i, names.end());
				throw;
			}
		}
	});
}

optional_ptr<CatalogEntry> PostgresCatalogSet::ReloadEntry(ClientContext &context, PostgresTransaction &transaction,
                                                           const string &name) {
	throw InternalException("PostgresCatalogSet does not support ReloadEntry");
}

bool PostgresCatalogSet::GetOnlyCase(ClientContext &context, PostgresTransaction &transaction, const string &name,
                                     string &only_name) {
	return false;
}

string PostgresCatalogSet::GetEntryName(ClientContext &context, PostgresTransaction &transaction, const string &name) {
	auto entry = GetEntry(context, transaction, name);
	if (!entry || entry->name.GetIdentifierName() == name) {
		return name;
	}
	// a name that was dropped itself keeps its meaning
	if (dropped_entries->Contains(name)) {
		return name;
	}
	// several entries can have the name in another case, and one with the exact name can be missing in the cache
	string only_name;
	return GetOnlyCase(context, transaction, name, only_name) ? only_name : name;
}

bool PostgresCatalogSet::GetOnlyCaseInResult(PostgresResult &result, idx_t name_column, const string &name,
                                             string &only_name) {
	idx_t count = 0;
	for (idx_t row = 0; row < result.Count(); row++) {
		auto result_name = result.GetString(row, name_column);
		if (StringUtil::CIEquals(result_name, name)) {
			only_name = std::move(result_name);
			count++;
		}
	}
	return count == 1;
}

void PostgresCatalogSet::EraseEntry(const string &name) {
	lock_guard<mutex> l(entry_lock);
	entries.erase(name);
	entry_staleness.erase(name);
}

bool PostgresCatalogSet::IsDropped(const string &name) {
	lock_guard<mutex> l(entry_lock);
	return dropped_since_clear.find(name) != dropped_since_clear.end();
}

void PostgresCatalogSet::SetNotLoaded() {
	PostgresLoadLock load_guard(load_lock);
	is_loaded = false;
}

void PostgresCatalogSet::LoadEntriesAgain(ClientContext &context, PostgresTransaction &transaction,
                                          const std::function<bool()> &needed) {
	RetryAfterLockWait(context, transaction, [&]() {
		PostgresLoadLock load_guard(load_lock);
		if (!needed()) {
			return;
		}
		// a load that fails leaves the entries to the next use
		is_loaded = false;
		LoadEntriesLocked(context, transaction);
	});
}

vector<shared_ptr<CatalogEntry>> PostgresCatalogSet::RetainEntries(const std::function<bool(CatalogEntry &)> &keep) {
	vector<shared_ptr<CatalogEntry>> removed;
	lock_guard<mutex> l(entry_lock);
	for (auto entry = entries.begin(); entry != entries.end();) {
		if (keep(*entry->second)) {
			entry++;
			continue;
		}
		auto name_entry = entry_map.find(entry->first);
		if (name_entry != entry_map.end() && name_entry->second == entry->first) {
			entry_map.erase(name_entry);
		}
		entry_staleness.erase(entry->first);
		removed.push_back(std::move(entry->second));
		entry = entries.erase(entry);
	}
	// a name that was freed can mean one of the entries that stay
	for (auto &entry : entries) {
		entry_map.insert(make_pair(entry.first, entry.first));
	}
	return removed;
}

void PostgresCatalogSet::SetEntryLoaded(ClientContext &context, const string &name,
                                        const PostgresStalenessCheck &check) {
	lock_guard<mutex> l(entry_lock);
	invalidated_entries.erase(name);
	if (StalenessMode(context) != PostgresStalenessMode::PER_ENTRY) {
		return;
	}
	auto &staleness = entry_staleness[name];
	auto signature = check.signatures.find(name);
	// without a marker the entry is loaded again by the next check
	staleness.signature = signature == check.signatures.end() ? string() : signature->second;
	staleness.snapshot = check.snapshot;
	staleness.checked_at = check.checked_at;
}

void PostgresCatalogSet::SetEntryModified(ClientContext &context, PostgresTransaction &transaction, const string &name,
                                          bool dropped) {
	auto mode = StalenessMode(context);
	if (mode == PostgresStalenessMode::WHOLE_SET) {
		// the marker is read on the connection of the transaction, which sees the change
		auto check = RunStalenessCheck(context, transaction, string(), /*use_transaction_connection=*/true);
		lock_guard<mutex> l(entry_lock);
		set_signature = check.set_signature;
		set_checked_at = check.checked_at;
	}
	if (mode != PostgresStalenessMode::NONE) {
		// the change is not committed yet: a check, which runs on another connection, does not see it. The
		// transaction uses what it has cached, everyone else loads the entry again
		transaction.SetOwnChange(*this, mode == PostgresStalenessMode::WHOLE_SET ? string() : name);
	}
	lock_guard<mutex> l(entry_lock);
	entry_staleness.erase(name);
	if (dropped) {
		invalidated_entries.erase(name);
	}
}

shared_ptr<CatalogEntry> PostgresCatalogSet::DropEntry(ClientContext &context, PostgresTransaction &transaction,
                                                       DropInfo &info) {
	string drop_query = "DROP ";
	drop_query += CatalogTypeToString(info.type) + " ";
	if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
		drop_query += " IF EXISTS ";
	}
	if (!info.GetQualifiedName().Schema().empty() && info.type != CatalogType::SCHEMA_ENTRY) {
		drop_query += PostgresUtils::WriteIdentifier(info.GetQualifiedName().Schema().GetIdentifierName()) + ".";
	}
	drop_query += PostgresUtils::WriteIdentifier(info.GetQualifiedName().Name().GetIdentifierName());
	if (info.cascade) {
		drop_query += " CASCADE";
	}
	transaction.Query(context, drop_query);

	// erase the entry from the catalog set
	auto name = info.GetQualifiedName().Name().GetIdentifierName();
	shared_ptr<CatalogEntry> dropped;
	{
		lock_guard<mutex> l(entry_lock);
		auto entry = entries.find(name);
		if (entry != entries.end()) {
			dropped = std::move(entry->second);
			entries.erase(entry);
		}
		dropped_entries->Insert(name);
		dropped_since_clear.insert(name);
	}
	SetEntryModified(context, transaction, name, /*dropped=*/true);
	return dropped;
}

void PostgresCatalogSet::Scan(ClientContext &context, PostgresTransaction &transaction,
                              const std::function<void(CatalogEntry &)> &callback) {
	// remove the entries that were changed in Postgres from the cache, and load them again
	VerifyEntries(context, transaction);
	ReloadInvalidatedEntries(context, transaction);
	auto l = LoadEntriesForRead(context, transaction);
	for (auto &entry : entries) {
		transaction.ReferenceEntry(entry.second);
		callback(*entry.second);
	}
}

optional_ptr<CatalogEntry> PostgresCatalogSet::CreateEntry(PostgresTransaction &transaction,
                                                           shared_ptr<CatalogEntry> entry) {
	lock_guard<mutex> l(entry_lock);
	auto result = transaction.ReferenceEntry(entry);
	if (result->name.empty()) {
		throw InternalException("PostgresCatalogSet::CreateEntry called with empty name");
	}
	entry_map.insert(make_pair(result->name, result->name));
	entries.insert(make_pair(result->name, std::move(entry)));
	return result;
}

void PostgresCatalogSet::SetNotLoaded(const std::function<void()> &noted) {
	PostgresLoadLock load_guard(load_lock);
	is_loaded = false;
	noted();
}

bool PostgresCatalogSet::InvalidateEntryLocked(const string &name) {
	entry_staleness.erase(name);
	if (SupportReload()) {
		// Scan loads the entry again
		invalidated_entries.insert(name);
	}
	return entries.erase(name) > 0;
}

bool PostgresCatalogSet::InvalidateEntry(const string &name, bool dropped) {
	lock_guard<mutex> l(entry_lock);
	string entry_name = name;
	if (dropped) {
		// the name that the DROP sends to Postgres, an entry in another case is not dropped
		dropped_entries->Insert(name);
		dropped_since_clear.insert(name);
	} else {
		FindEntryLocked(name, entry_name);
	}
	return InvalidateEntryLocked(entry_name);
}

shared_ptr<CatalogEntry> PostgresCatalogSet::GetCachedEntry(const string &name) {
	lock_guard<mutex> l(entry_lock);
	string entry_name;
	auto entry = FindEntryLocked(name, entry_name);
	return entry ? *entry : nullptr;
}

vector<shared_ptr<CatalogEntry>> PostgresCatalogSet::GetCachedEntries() {
	lock_guard<mutex> l(entry_lock);
	vector<shared_ptr<CatalogEntry>> result;
	for (auto &entry : entries) {
		result.push_back(entry.second);
	}
	return result;
}

bool PostgresCatalogSet::HasCachedEntries() {
	lock_guard<mutex> l(entry_lock);
	return !entries.empty();
}

void PostgresCatalogSet::ClearEntries(bool keep_names) {
	PostgresLoadLock load_guard(load_lock);
	ClearEntriesLocked(keep_names);
}

void PostgresCatalogSet::ClearEntriesExcept(const reference_set_t<CatalogEntry> &stay) {
	PostgresLoadLock load_guard(load_lock);
	ClearEntriesLocked(false, stay);
}

bool PostgresCatalogSet::IsEmpty() {
	PostgresLoadLock load_guard(load_lock);
	lock_guard<mutex> entry_guard(entry_lock);
	return entries.empty() && (is_loaded || PreloadedEntriesEmpty());
}

void PostgresCatalogSet::ClearEntriesLocked(bool keep_names, optional_ptr<const reference_set_t<CatalogEntry>> stay) {
	lock_guard<mutex> entry_guard(entry_lock);
	if (!keep_names) {
		entry_map.clear();
		dropped_since_clear.clear();
	}
	for (auto entry = entries.begin(); entry != entries.end();) {
		bool stays = stay && stay->find(*entry->second) != stay->end();
		entry = stays ? std::next(entry) : entries.erase(entry);
	}
	invalidated_entries.clear();
	entry_staleness.clear();
	set_signature.clear();
	set_snapshot.clear();
	set_checked_at = 0;
	is_loaded = false;
	clears++;
	EntriesCleared();
	for (auto &entry : entries) {
		entry_map.insert(make_pair(entry.first, entry.first));
		EntryStays(entry.second);
	}
}

PostgresInSchemaSet::PostgresInSchemaSet(PostgresSchemaEntry &schema, bool is_loaded)
    : PostgresCatalogSet(schema.ParentCatalog(), is_loaded), schema(schema),
      cache_clears(catalog.Cast<PostgresCatalog>().CacheClears()) {
}

void PostgresInSchemaSet::ReloadAtNextUse(ClientContext &context) {
	PostgresTransaction::Get(context, catalog).ReloadAtEnd(context, *this);
	ReloadAtNextUse();
}

void PostgresInSchemaSet::ReloadAtNextUse(changed_entries_t changed) {
	{
		lock_guard<mutex> l(changed_lock);
		for (auto &entry : changed) {
			// the entry from before a transaction comes before what a reload has removed since
			if (removed_names.erase(entry.first) > 0) {
				changed_entries.erase(entry.first);
			}
			changed_entries.insert(entry);
		}
	}
	SetNotLoaded([&]() { reload = true; });
}

void PostgresInSchemaSet::ReloadAsCleared() {
	SetNotLoaded([&]() {
		reload = true;
		// a count that the cache does not have
		cache_clears = DConstants::INVALID_INDEX;
	});
}

shared_ptr<CatalogEntry> PostgresInSchemaSet::GetEntryFromBefore(const string &name) {
	{
		lock_guard<mutex> l(changed_lock);
		auto kept = changed_entries.find(name);
		if (kept != changed_entries.end()) {
			// the change of the transaction comes after what was kept for the name
			auto entry = std::move(kept->second);
			changed_entries.erase(kept);
			removed_names.erase(name);
			return entry;
		}
	}
	// the entry of exactly this name
	auto entry = GetCachedEntry(name);
	return entry && entry->name.GetIdentifierName() == name ? entry : nullptr;
}

bool PostgresInSchemaSet::HasKeptEntries() {
	lock_guard<mutex> l(changed_lock);
	return !changed_entries.empty();
}

vector<shared_ptr<CatalogEntry>> PostgresInSchemaSet::GetKeptEntries() {
	lock_guard<mutex> l(changed_lock);
	vector<shared_ptr<CatalogEntry>> result;
	for (auto &entry : changed_entries) {
		if (entry.second) {
			result.push_back(entry.second);
		}
	}
	return result;
}

void PostgresInSchemaSet::ReconcileEntries(PostgresTransaction &transaction, bool current,
                                           const std::function<bool(CatalogEntry &)> &stays) {
	// held to the end, a change of a name by another connection comes before or after all of this
	lock_guard<mutex> l(changed_lock);
	auto changed = changed_entries;
	if (current) {
		changed_entries.clear();
		removed_names.clear();
	}
	auto removed = RetainEntries([&](CatalogEntry &entry) {
		return changed.find(entry.name.GetIdentifierName()) == changed.end() && stays(entry);
	});
	if (!current) {
		for (auto &entry : removed) {
			if (changed_entries.emplace(entry->name.GetIdentifierName(), entry).second) {
				removed_names.insert(entry->name.GetIdentifierName());
			}
		}
	}
	// the entries from before a transaction that did not commit
	for (auto &entry : changed) {
		if (entry.second && stays(*entry.second)) {
			PostgresCatalogSet::CreateEntry(transaction, entry.second);
		}
	}
}

bool PostgresInSchemaSet::ReadsFromPostgres(ClientContext &context) {
	return !PostgresUtils::UseInformationSchemaIntrospection(context);
}

bool PostgresInSchemaSet::RestoreWithInformationSchema(ClientContext &context, PostgresTransaction &transaction,
                                                       const std::function<bool(CatalogEntry &)> &stays, bool current) {
	if (!reload || ReadsFromPostgres(context)) {
		return false;
	}
	ReconcileEntries(transaction, current, stays);
	reload = false;
	loads_ended = loads_started.load();
	return true;
}

void PostgresInSchemaSet::UndoChanges(PostgresTransaction &transaction, const changed_entries_t &removed,
                                      const vector<shared_ptr<CatalogEntry>> &created) {
	// held to the end, another rollback comes before or after all of this
	lock_guard<mutex> l(changed_lock);
	for (auto &entry : created) {
		// also out of what a reload has kept for the next one
		auto kept = changed_entries.find(entry->name.GetIdentifierName());
		if (kept != changed_entries.end() && kept->second == entry) {
			removed_names.erase(kept->first);
			changed_entries.erase(kept);
		}
	}
	UndoEntries(transaction, removed, created);
}

void PostgresCatalogSet::UndoEntries(PostgresTransaction &transaction, const changed_entries_t &removed,
                                     const vector<shared_ptr<CatalogEntry>> &created) {
	reference_set_t<CatalogEntry> own;
	for (auto &entry : created) {
		own.insert(*entry);
	}
	// the entries of other transactions stay
	RetainEntries([&](CatalogEntry &entry) { return own.find(entry) == own.end(); });
	// another transaction can have an entry of this one as its entry from before
	auto expired = [](const weak_ptr<CatalogEntry> &entry) {
		return entry.expired();
	};
	rolled_back.erase(std::remove_if(rolled_back.begin(), rolled_back.end(), expired), rolled_back.end());
	rolled_back.insert(rolled_back.end(), created.begin(), created.end());
	for (auto &entry : removed) {
		auto &before = entry.second;
		auto is_before = [&](const weak_ptr<CatalogEntry> &rolled) {
			return rolled.lock() == before;
		};
		if (before && std::none_of(rolled_back.begin(), rolled_back.end(), is_before)) {
			// not in place of an entry that another transaction has created since
			PostgresCatalogSet::CreateEntry(transaction, before);
		}
	}
}

bool PostgresInSchemaSet::GetOnlyCaseOfNames(ClientContext &context, PostgresTransaction &transaction,
                                             const string &names_query, const string &lookup_function,
                                             const string &name, string &only_name) {
	vector<unique_ptr<PostgresResult>> views;
	if (!transaction.QueryCatalogViews(context, names_query, views)) {
		return false;
	}
	if (views.size() == 1) {
		return GetOnlyCaseInResult(*views[0], 0, name, only_name);
	}
	auto version = catalog.Cast<PostgresCatalog>().GetPostgresVersion();
	if (version.type_v != PostgresInstanceType::POSTGRES && version.type_v != PostgresInstanceType::AURORA) {
		return false;
	}
	string candidates;
	for (auto &view : views) {
		for (idx_t row = 0; row < view->Count(); row++) {
			auto candidate = view->GetString(row, 0);
			if (StringUtil::CIEquals(candidate, name)) {
				candidates += (candidates.empty() ? "(" : ", (") + PostgresUtils::WriteLiteral(candidate) + ", " +
				              to_string(view->GetInt64(row, 1)) + "::oid)";
			}
		}
	}
	if (candidates.empty()) {
		return false;
	}
	// a statement of the transaction finds an entry of either view when the lookup function finds it
	auto result = transaction.Query(
	    context, "SELECT DISTINCT candidate FROM (VALUES " + candidates + ") AS candidates (candidate, id) WHERE " +
	                 lookup_function + "(quote_ident(" + PostgresUtils::WriteLiteral(schema.name.GetIdentifierName()) +
	                 ") || '.' || quote_ident(candidate))::oid = id");
	return GetOnlyCaseInResult(*result, 0, name, only_name);
}

optional_ptr<CatalogEntry> PostgresInSchemaSet::CreateEntry(PostgresTransaction &transaction,
                                                            shared_ptr<CatalogEntry> entry) {
	entry->internal = schema.internal;
	transaction.NoteCreated(*this, entry);
	return PostgresCatalogSet::CreateEntry(transaction, std::move(entry));
}

} // namespace duckdb
