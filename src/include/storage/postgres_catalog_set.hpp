//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_catalog_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/transaction/transaction.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/unordered_set.hpp"

namespace duckdb {
struct DropInfo;
class PostgresResult;
class PostgresSchemaEntry;
class PostgresTransaction;

//! How the cached entries of a catalog set are checked for changes that were made in Postgres by someone else
enum class PostgresStalenessMode : uint8_t {
	//! The entries are never checked once they are loaded
	NONE,
	//! Every entry has its own revision marker: a lookup checks (and reloads) only the entry it returns
	PER_ENTRY,
	//! The entries have one revision marker (custom staleness query): all of them are reloaded when it changes
	WHOLE_SET
};

//! The revision markers that a staleness query has read from Postgres
struct PostgresStalenessCheck {
	//! The number of the next DuckDB query at the time the check has started. The statements with a lower query
	//! number have started before the check, so it has seen everything that was committed before they started
	idx_t checked_at = 0;
	//! Snapshot of the server (pg_current_snapshot) taken right before the markers were read. It only changes when
	//! a transaction that has written something completes, empty if not available
	string snapshot;
	//! PER_ENTRY: entry name -> identity and revision marker
	unordered_map<string, string> signatures;
	//! WHOLE_SET: the result of the staleness query
	string set_signature;
};

//! The dropped names of a catalog set, kept across clears and shared with the set that takes its place
class PostgresDroppedNames {
public:
	bool Contains(const string &name);
	void Insert(const string &name);

private:
	mutex lock;
	unordered_set<string> names;
};

//! The names that a transaction has changed in a set, with the cached entries from before the change (if any)
typedef unordered_map<string, shared_ptr<CatalogEntry>> changed_entries_t;

class PostgresCatalogSet {
public:
	PostgresCatalogSet(Catalog &catalog, bool is_loaded);
	virtual ~PostgresCatalogSet() = default;

	optional_ptr<CatalogEntry> GetEntry(ClientContext &context, PostgresTransaction &transaction, const string &name);
	//! Drops the entry in Postgres and returns the one that the cache had for it
	shared_ptr<CatalogEntry> DropEntry(ClientContext &context, PostgresTransaction &transaction, DropInfo &info);
	void Scan(ClientContext &context, PostgresTransaction &transaction,
	          const std::function<void(CatalogEntry &)> &callback);
	virtual optional_ptr<CatalogEntry> CreateEntry(PostgresTransaction &transaction, shared_ptr<CatalogEntry> entry);
	//! keep_names preserves the names in other cases
	void ClearEntries(bool keep_names = false);
	//! The cached entries, nothing is loaded
	vector<shared_ptr<CatalogEntry>> GetCachedEntries();
	bool HasCachedEntries();
	//! The number of times that the cache of the set was cleared
	idx_t Clears() const {
		return clears;
	}
	//! Whether the cache has no entry of the set, neither loaded nor read with the schemas
	bool IsEmpty();
	//! Uses the dropped names of the set that this one takes the place of
	void ShareDroppedNames(shared_ptr<PostgresDroppedNames> names);
	//! The entry if it is cached: nothing is loaded from Postgres and the entry is not checked for changes
	shared_ptr<CatalogEntry> GetCachedEntry(const string &name);
	//! Remove an entry from the cache (without dropping it) - it is reloaded when it is looked up the next time.
	//! Returns whether the entry was cached. dropped is set for a statement that drops the entry in Postgres
	bool InvalidateEntry(const string &name, bool dropped = false);
	//! Called without a lock of the set after an entry left the cache that Postgres has changed or dropped
	virtual void EntryChangedInPostgres(ClientContext &context) {
	}
	virtual bool SupportReload() const {
		return false;
	}
	//! Loads one entry from Postgres, replacing the cached one. Must be called with load_lock held
	virtual optional_ptr<CatalogEntry> ReloadEntry(ClientContext &context, PostgresTransaction &transaction,
	                                               const string &name);
	//! The name of the one entry that Postgres has for the name in any case, also when it cannot be loaded. False
	//! when there is none or more than one, or when the set cannot tell
	virtual bool GetOnlyCase(ClientContext &context, PostgresTransaction &transaction, const string &name,
	                         string &only_name);
	//! The name in Postgres of the entry that a DROP statement means by a name. A name that is found in another
	//! case only is the one entry that Postgres has for it in any case
	string GetEntryName(ClientContext &context, PostgresTransaction &transaction, const string &name);
	//! Whether a statement has dropped the entry of this name since the cache was cleared
	bool IsDropped(const string &name);

protected:
	//! Whether the set holds a result that was read with the schemas and has no rows, called with load_lock held
	virtual bool PreloadedEntriesEmpty() const {
		return false;
	}
	virtual void LoadEntries(ClientContext &context, PostgresTransaction &transaction) = 0;
	//! Loads the entry of this name that the transaction has written, with load_lock held
	virtual void LoadEntry(ClientContext &context, PostgresTransaction &transaction, const string &name) {
	}
	//! Whether a lookup that finds no entry tries LoadEntry, name becomes the name that the transaction has written
	virtual bool LoadsLostEntry(ClientContext &context, PostgresTransaction &transaction, string &name);
	//! The one name in a column of names that is equal to the name when case is ignored
	static bool GetOnlyCaseInResult(PostgresResult &result, idx_t name_column, const string &name, string &only_name);
	//! Whether or not the catalog set contains dependencies to itself that have
	//! to be resolved WHILE loading
	virtual bool HasInternalDependencies() const {
		return false;
	}
	virtual PostgresStalenessMode StalenessMode(ClientContext &context) const {
		return PostgresStalenessMode::NONE;
	}
	//! Query that returns (identity, name, revision marker) of the entries. With PER_ENTRY and a non-empty
	//! entry_name it only returns that entry
	virtual string GetStalenessQuery(ClientContext &context, const string &entry_name) const;
	//! Query that returns the snapshot of the server, empty if it cannot be used with the staleness query
	virtual string GetSnapshotQuery(ClientContext &context) const {
		return string();
	}
	//! Called before LoadEntries with the markers that were just read: entries that were read from Postgres in
	//! advance must not be used when something could have changed since then
	virtual void VerifyPreloadedEntries(const PostgresStalenessCheck &check) {
	}
	//! Called with load_lock held when the entries are removed from the cache, entries that were read from
	//! Postgres in advance are older than what has made the cache invalid
	virtual void EntriesCleared() {
	}
	//! Called after EntriesCleared for an entry that the clear has left in the cache
	virtual void EntryStays(const shared_ptr<CatalogEntry> &entry) {
	}
	void ClearEntriesExcept(const reference_set_t<CatalogEntry> &stay);
	void TryLoadEntries(ClientContext &context, PostgresTransaction &transaction);

	//! Reads the revision markers of the set (or of one entry), on the connection of the transaction or on a
	//! short-lived pooled connection. extra_query is run in the same round trip, after the staleness query
	PostgresStalenessCheck RunStalenessCheck(ClientContext &context, PostgresTransaction &transaction,
	                                         const string &entry_name, bool use_transaction_connection,
	                                         const string &extra_query = string(),
	                                         unique_ptr<PostgresResult> *extra_result = nullptr);
	//! Remove an entry from the cache before it is loaded again
	void EraseEntry(const string &name);
	//! Runs LoadEntries again at the next use, the cached entries stay
	void SetNotLoaded();
	//! Takes load_lock, calls needed and runs LoadEntries when that returns true. The cached entries stay
	void LoadEntriesAgain(ClientContext &context, PostgresTransaction &transaction,
	                      const std::function<bool()> &needed);
	//! Runs LoadEntries again at the next use, noted is called with the load lock held
	void SetNotLoaded(const std::function<void()> &noted);
	//! Removes the cached entries that are not kept and returns them, their names can then mean entries in
	//! another case
	vector<shared_ptr<CatalogEntry>> RetainEntries(const std::function<bool(CatalogEntry &)> &keep);
	//! Takes the created entries of a transaction out and puts the removed ones back, under a lock of the caller
	void UndoEntries(PostgresTransaction &transaction, const changed_entries_t &removed,
	                 const vector<shared_ptr<CatalogEntry>> &created);
	//! Stores the markers of an entry that was loaded right after `check` has read them
	void SetEntryLoaded(ClientContext &context, const string &name, const PostgresStalenessCheck &check);
	//! An entry was created or dropped in Postgres by this transaction: the markers that are stored for it (or for
	//! the set) do not describe it any more
	void SetEntryModified(ClientContext &context, PostgresTransaction &transaction, const string &name, bool dropped);

private:
	//! The staleness state of a cached entry (PER_ENTRY)
	struct EntryStaleness {
		//! Identity and revision marker of the entry when it was loaded, empty if not known
		string signature;
		//! Server snapshot taken before the marker was read (or confirmed) the last time
		string snapshot;
		//! PostgresStalenessCheck::checked_at of the last check that has confirmed the entry
		idx_t checked_at = 0;
	};

	//! Runs LoadEntries, must be called with load_lock held
	void LoadEntriesLocked(ClientContext &context, PostgresTransaction &transaction);
	//! Must be called with load_lock held
	void ClearEntriesLocked(bool keep_names = false, optional_ptr<const reference_set_t<CatalogEntry>> stay = nullptr);
	//! Returns with entry_lock held
	unique_lock<mutex> LoadEntriesForRead(ClientContext &context, PostgresTransaction &transaction);
	//! Looks up a cached entry, entry_name is set to its name in Postgres if the entry is (or was) cached. Must be
	//! called with entry_lock held
	optional_ptr<shared_ptr<CatalogEntry>> FindEntryLocked(const string &name, string &entry_name);
	//! Counts the cached entries whose names differ from the name in case only, other_name is set to one of them.
	//! Must be called with entry_lock held
	idx_t FindOtherCaseLocked(const string &name, string &other_name);
	//! The entry for a name in another case than the entry it is mapped to, after a statement has dropped that one.
	//! It is the only entry that Postgres has for the name, the mapping stays as it is
	optional_ptr<CatalogEntry> GetOtherCaseOfDropped(ClientContext &context, PostgresTransaction &transaction,
	                                                 const string &name, const string &dropped_name);
	//! Loads an entry that a lookup has not found in the cache. Must be called with load_lock held
	optional_ptr<CatalogEntry> ReloadMissingEntry(ClientContext &context, PostgresTransaction &transaction,
	                                              const string &name);
	//! Loads an entry of the transaction that a clear has removed from the cache
	optional_ptr<CatalogEntry> LoadLostEntry(ClientContext &context, PostgresTransaction &transaction,
	                                         const string &name);
	//! Must be called with entry_lock held
	bool InvalidateEntryLocked(const string &name);
	//! Makes sure that the cached entry reflects everything that was committed in Postgres before the current
	//! statement has started: the entry is removed from the cache if it has changed
	void VerifyEntry(ClientContext &context, PostgresTransaction &transaction, const string &name);
	//! The same for all the entries of the set, including the ones that were created or dropped
	void VerifyEntries(ClientContext &context, PostgresTransaction &transaction);
	//! Whether nothing was committed in Postgres since the set was checked the last time
	bool SnapshotUnchanged(ClientContext &context, idx_t query_number);
	//! Loads the entries that were removed from the cache with InvalidateEntry
	void ReloadInvalidatedEntries(ClientContext &context, PostgresTransaction &transaction);

protected:
	Catalog &catalog;

private:
	mutex entry_lock;
	mutex load_lock;
	unordered_map<string, shared_ptr<CatalogEntry>> entries;
	case_insensitive_map_t<string> entry_map;
	atomic<bool> is_loaded;
	atomic<thread_id> loading_thread;
	atomic<idx_t> clears {0};
	//! Entries that were removed from the cache and may still exist in Postgres (protected by entry_lock)
	unordered_set<string> invalidated_entries;
	//! Entries that a statement has dropped, or that a statement that was pushed down was to drop
	shared_ptr<PostgresDroppedNames> dropped_entries;
	//! The entries that were dropped since the cache was cleared (protected by entry_lock)
	unordered_set<string> dropped_since_clear;
	//! Staleness state, protected by entry_lock
	unordered_map<string, EntryStaleness> entry_staleness;
	//! The result of the custom staleness query when the entries were loaded (WHOLE_SET)
	string set_signature;
	//! Server snapshot taken before the set as a whole was checked the last time
	string set_snapshot;
	//! PostgresStalenessCheck::checked_at of the last check of the set as a whole
	idx_t set_checked_at = 0;
	//! The entries that UndoEntries took back
	vector<weak_ptr<CatalogEntry>> rolled_back;
};

class PostgresInSchemaSet : public PostgresCatalogSet {
public:
	PostgresInSchemaSet(PostgresSchemaEntry &schema, bool is_loaded);

	optional_ptr<CatalogEntry> CreateEntry(PostgresTransaction &transaction, shared_ptr<CatalogEntry> entry) override;
	//! Reads the entries from Postgres again at the next use, for the sets that can do that. The changes of a
	//! transaction that did not commit are undone then
	virtual void ReloadAtNextUse(changed_entries_t changed = changed_entries_t());
	//! Whether the connection reads the entries from Postgres, the information schema has no types and no indexes
	virtual bool ReadsFromPostgres(ClientContext &context);
	//! Reads the entries again at the next use and at the first use after the transaction
	void ReloadAtNextUse(ClientContext &context);
	//! Reads the entries again at the next use as after a clear of the cache
	void ReloadAsCleared();
	//! Returns and removes the entry that is kept for the name and sets was_kept, or returns the cached entry
	shared_ptr<CatalogEntry> GetEntryFromBefore(const string &name, bool &was_kept);
	//! Whether a rollback has put the entry back into the cache
	bool WasPutBack(const shared_ptr<CatalogEntry> &entry);
	//! Whether entries of transactions that did not commit are kept for the next load
	bool HasKeptEntries();
	vector<shared_ptr<CatalogEntry>> GetKeptEntries();
	//! A transaction that changes an entry of the set tells its start and its end
	void ChangeStarted() {
		changers++;
	}
	void ChangeEnded() {
		changers--;
	}
	bool HasChangers() const {
		return changers > 0;
	}
	//! Takes the entries that a transaction created out and puts the entries that it removed back, for a set that
	//! is not read again
	void UndoChanges(PostgresTransaction &transaction, const changed_entries_t &removed,
	                 const vector<shared_ptr<CatalogEntry>> &created);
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
	//! The only entry of a query on names and oids that still exists and has the name in any case
	bool GetOnlyCaseOfNames(ClientContext &context, PostgresTransaction &transaction, const string &names_query,
	                        const string &lookup_function, const string &name, string &only_name);
	//! Removes the cached entries that do not stay and undoes the changes of transactions that did not commit. A
	//! reload with an older snapshot (not current) keeps these changes and what it removes for the next reload
	void ReconcileEntries(PostgresTransaction &transaction, bool current,
	                      const std::function<bool(CatalogEntry &)> &stays);
	//! Keeps the cached entries that stay at a reload by a connection that does not read the set, false when it is
	//! no such reload. What a reload that is not current takes out is kept for the next one
	bool RestoreWithInformationSchema(
	    ClientContext &context, PostgresTransaction &transaction,
	    const std::function<bool(CatalogEntry &)> &stays = [](CatalogEntry &) { return true; }, bool current = true);

protected:
	PostgresSchemaEntry &schema;
	//! Whether the result of the schema load is older than what the entries have to show
	atomic<bool> reload {false};
	atomic<idx_t> loads_started {0};
	atomic<idx_t> loads_ended {0};
	//! The clears of the cache that the last load has seen, with the load lock held
	idx_t cache_clears;
	//! The transactions that have changed an entry and have not ended
	atomic<idx_t> changers {0};

private:
	mutex changed_lock;
	changed_entries_t changed_entries;
	//! The names in changed_entries that a reload with an older snapshot has put there
	unordered_set<string> removed_names;
	//! The entry that UndoChanges has put back under a name last
	unordered_map<string, weak_ptr<CatalogEntry>> put_back;
};

struct PostgresResultSlice {
	PostgresResultSlice(shared_ptr<PostgresResult> result_p, idx_t start, idx_t end)
	    : result(std::move(result_p)), start(start), end(end) {
	}

	PostgresResult &GetResult() {
		return *result;
	}

	shared_ptr<PostgresResult> result;
	idx_t start;
	idx_t end;
	//! Server snapshot at which the result was read, empty if not known
	string snapshot;
};

} // namespace duckdb
