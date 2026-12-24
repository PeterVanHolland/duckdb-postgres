#include "storage/postgres_time_zone.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "postgres_connection.hpp"
#include "postgres_utils.hpp"
#include "storage/postgres_catalog.hpp"
#include "storage/postgres_transaction.hpp"

namespace duckdb {

//! The rules are compared from 1800 to 2100, in seconds since 1970. The zones have no change before that
static constexpr int64_t RULES_START = -5364662400;
static constexpr int64_t RULES_END = 4102444800;
static constexpr int64_t SECONDS_PER_DAY = 86400;
//! The zones of the server that are tried when the zone of the same name has other rules
static constexpr idx_t MAX_CANDIDATES = 8;
//! The changes of the zone that the candidates have to match
static constexpr idx_t MAX_SAMPLED_CHANGES = 32;

//! An instant and the offset from UTC that a zone has from that instant on, both in seconds
struct PostgresZoneChange {
	int64_t instant;
	int64_t offset;
};

//! The offset from UTC that DuckDB gives the zone at the instant e of a query. Every function of the queries on
//! DuckDB's side is named in system.main, a macro of the user with the same name is not called
static string LocalOffset(const string &time_zone) {
	return "system.main.subtract(CAST(system.main.epoch(system.main.timezone(" +
	       KeywordHelper::WriteQuoted(time_zone, '\'') + ", system.main.to_timestamp(e))) AS BIGINT), e)";
}

static vector<PostgresZoneChange> LocalChanges(Connection &connection, const string &query) {
	auto result = connection.Query(query);
	if (result->HasError()) {
		result->ThrowError();
	}
	vector<PostgresZoneChange> changes;
	while (true) {
		auto chunk = result->FetchRaw();
		if (result->HasError()) {
			result->ThrowError();
		}
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			changes.push_back(
			    {chunk->GetValue(0, row).GetValue<int64_t>(), chunk->GetValue(1, row).GetValue<int64_t>()});
		}
	}
	return changes;
}

//! The instants at which the offset differs from the offset one step before, looked for in the windows of the given
//! width that end at the changes
static vector<PostgresZoneChange> RefineLocalChanges(Connection &connection, const string &time_zone,
                                                     const vector<PostgresZoneChange> &changes, int64_t width,
                                                     int64_t step) {
	if (changes.empty()) {
		return changes;
	}
	string windows;
	for (auto &change : changes) {
		windows += (windows.empty() ? "(" : ", (") + to_string(change.instant - width) + ")";
	}
	auto query = StringUtil::Format(
	    "SELECT e, off FROM (SELECT e, off, system.main.lag(off) OVER (PARTITION BY w ORDER BY e ASC) AS prev "
	    "FROM (SELECT w, e, %s AS off FROM (SELECT w, system.main.add(w, system.main.multiply(k, %lld)) AS e FROM "
	    "(VALUES %s) v(w), system.main.range(0, %lld) r(k)))) WHERE prev <> off ORDER BY e ASC",
	    LocalOffset(time_zone), step, windows, width / step + 1);
	return LocalChanges(connection, query);
}

//! The changes of the zone in DuckDB, as the offsets at midnight UTC of every day and as every change to the second
static void GetLocalChanges(ClientContext &context, const string &time_zone, vector<PostgresZoneChange> &daily,
                            vector<PostgresZoneChange> &exact) {
	// the statement that needs the zone is being planned, the offsets are computed on a connection of their own
	// that follows the interrupts of the statement. It inherits the global settings, the queries name every sort
	// direction
	auto connection = Connection::CreateInternal(context);
	auto query = StringUtil::Format(
	    "SELECT e, off FROM (SELECT e, off, system.main.lag(off) OVER (ORDER BY e ASC) AS prev FROM (SELECT e, %s AS "
	    "off FROM system.main.range(%lld, %lld, %lld) r(e))) WHERE prev IS NULL OR prev <> off ORDER BY e ASC",
	    LocalOffset(time_zone), RULES_START, RULES_END + 1, SECONDS_PER_DAY);
	daily = LocalChanges(connection, query);
	if (daily.empty()) {
		throw InternalException("No offset of the time zone \"%s\"", time_zone);
	}
	vector<PostgresZoneChange> changes(daily.begin() + 1, daily.end());
	changes = RefineLocalChanges(connection, time_zone, changes, SECONDS_PER_DAY, 3600);
	changes = RefineLocalChanges(connection, time_zone, changes, 3600, 60);
	changes = RefineLocalChanges(connection, time_zone, changes, 60, 1);
	exact.clear();
	exact.push_back(daily[0]);
	exact.insert(exact.end(), changes.begin(), changes.end());
}

//! A query for the offsets from UTC that the time zone of the session has at the instants e
static string RemoteOffsets(const string &instants) {
	return "SELECT e, pg_catalog.date_part('epoch', CAST(pg_catalog.to_timestamp(e) AS timestamp))::bigint - e AS off "
	       "FROM " +
	       instants + " AS g(e)";
}

//! Runs a query on the zones of the server on the connection of the transaction, like the statement that needs the
//! zone. A zone that is given is the time zone of the session for the query, as SET LOCAL TimeZone makes it for a
//! statement that is pushed down. The query and the zone are rolled back, also when the query fails
static unique_ptr<PostgresResult> QueryRemoteZones(ClientContext &context, PostgresCatalog &catalog,
                                                   const string &query, const string &time_zone = string()) {
	auto &transaction = PostgresTransaction::Get(context, catalog);
	// a savepoint with a name that the transaction cannot have yet
	auto savepoint = "duckdb_time_zone_" + StringUtil::Replace(UUID::ToString(UUID::GenerateRandomUUID()), "-", "_");
	auto rollback = "ROLLBACK TO SAVEPOINT " + savepoint + ";\nRELEASE SAVEPOINT " + savepoint + ";\n";
	string set_zone;
	if (!time_zone.empty()) {
		set_zone = "SET LOCAL TimeZone = " + PostgresUtils::WriteLiteral(time_zone) + ";\n";
	}
	vector<unique_ptr<PostgresResult>> results;
	try {
		results =
		    transaction.ExecuteQueries(context, "SAVEPOINT " + savepoint + ";\n" + set_zone + query + ";\n" + rollback);
	} catch (...) {
		try {
			transaction.ExecuteQueries(context, rollback);
		} catch (...) {
			// the statement that needs the zone reports the state of the transaction
		}
		throw;
	}
	if (results.size() != 1) {
		throw IOException("Failed to read the time zones of the Postgres server");
	}
	return std::move(results[0]);
}

//! Whether the server takes the name as the time zone of a session
static bool TakesTimeZone(ClientContext &context, PostgresCatalog &catalog, const string &time_zone) {
	try {
		QueryRemoteZones(context, catalog, "SELECT 1", time_zone);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		auto sqlstate = error.ExtraInfo().find("sqlstate");
		if (sqlstate != error.ExtraInfo().end() && sqlstate->second == "22023") {
			// only the name can be an invalid value here
			return false;
		}
		throw;
	}
	return true;
}

//! Whether the server computes with the changes of DuckDB's zone when the given name is the time zone of the session
static bool HasSameRules(ClientContext &context, PostgresCatalog &catalog, const string &remote_zone,
                         const vector<PostgresZoneChange> &daily, const vector<PostgresZoneChange> &exact) {
	if (exact.size() > 1) {
		// one second before and at every change
		vector<PostgresZoneChange> expected;
		string instants;
		for (idx_t i = 1; i < exact.size(); i++) {
			expected.push_back({exact[i].instant - 1, exact[i - 1].offset});
			expected.push_back({exact[i].instant, exact[i].offset});
			instants +=
			    (instants.empty() ? "" : ", ") + to_string(exact[i].instant - 1) + ", " + to_string(exact[i].instant);
		}
		auto query = RemoteOffsets("pg_catalog.unnest(ARRAY[" + instants + "]::bigint[])") + " ORDER BY e";
		auto remote_exact_result = QueryRemoteZones(context, catalog, query, remote_zone);
		auto &remote_exact = *remote_exact_result;
		if (remote_exact.Count() != expected.size()) {
			return false;
		}
		for (idx_t row = 0; row < expected.size(); row++) {
			if (remote_exact.GetInt64(row, 0) != expected[row].instant ||
			    remote_exact.GetInt64(row, 1) != expected[row].offset) {
				return false;
			}
		}
	}
	// the offsets of every day show a change of the server that DuckDB's zone does not have
	auto days = StringUtil::Format("pg_catalog.generate_series(%lld::bigint, %lld::bigint, %lld)", RULES_START,
	                               RULES_END, SECONDS_PER_DAY);
	auto query =
	    StringUtil::Format("SELECT e, off FROM (SELECT e, off, pg_catalog.lag(off) OVER (ORDER BY e) AS prev FROM "
	                       "(%s) AS s) AS t WHERE prev IS DISTINCT FROM off ORDER BY e",
	                       RemoteOffsets(days));
	auto remote_daily_result = QueryRemoteZones(context, catalog, query, remote_zone);
	auto &remote_daily = *remote_daily_result;
	if (remote_daily.Count() != daily.size()) {
		return false;
	}
	for (idx_t row = 0; row < daily.size(); row++) {
		if (remote_daily.GetInt64(row, 0) != daily[row].instant || remote_daily.GetInt64(row, 1) != daily[row].offset) {
			return false;
		}
	}
	return true;
}

//! The zones of the server whose offsets match a sample of the changes of DuckDB's zone
static vector<string> FindCandidates(ClientContext &context, PostgresCatalog &catalog,
                                     const vector<PostgresZoneChange> &exact) {
	string instants = to_string(exact[0].instant);
	string offsets = to_string(exact[0].offset);
	idx_t step = MaxValue<idx_t>(1, (exact.size() - 1) / MAX_SAMPLED_CHANGES);
	for (idx_t i = 1; i < exact.size(); i += step) {
		instants += ", " + to_string(exact[i].instant - 1) + ", " + to_string(exact[i].instant);
		offsets += ", " + to_string(exact[i - 1].offset) + ", " + to_string(exact[i].offset);
	}
	auto query = StringUtil::Format(
	    "SELECT name FROM pg_catalog.pg_timezone_names WHERE (SELECT pg_catalog.bool_and(pg_catalog.date_part('epoch', "
	    "pg_catalog.timezone(name, pg_catalog.to_timestamp(e)))::bigint - e = off) FROM ROWS FROM "
	    "(pg_catalog.unnest(ARRAY[%s]::bigint[]), pg_catalog.unnest(ARRAY[%s]::bigint[])) AS u(e, off)) ORDER BY name "
	    "LIMIT %llu",
	    instants, offsets, MAX_CANDIDATES);
	auto result = QueryRemoteZones(context, catalog, query);
	vector<string> candidates;
	for (idx_t row = 0; row < result->Count(); row++) {
		candidates.push_back(result->GetString(row, 0));
	}
	return candidates;
}

//! The name of a time zone of the server that has the rules of the time zone of DuckDB, empty if the server has none
static string ResolveTimeZone(ClientContext &context, PostgresCatalog &catalog, const string &time_zone) {
	vector<PostgresZoneChange> daily;
	vector<PostgresZoneChange> exact;
	GetLocalChanges(context, time_zone, daily, exact);
	if (TakesTimeZone(context, catalog, time_zone) && HasSameRules(context, catalog, time_zone, daily, exact)) {
		return time_zone;
	}
	if (exact.size() == 1 && exact[0].offset == 0) {
		// no rules, every server has them as UTC
		return "UTC";
	}
	// the server reads this name with other rules or not at all, another name can have the rules
	for (auto &candidate : FindCandidates(context, catalog, exact)) {
		if (HasSameRules(context, catalog, candidate, daily, exact)) {
			return candidate;
		}
	}
	return string();
}

//! Whether an error is an answer of the server on its time zones, so that the server is not asked again
static bool IsFinalError(const ErrorData &error) {
	auto sqlstate = error.ExtraInfo().find("sqlstate");
	if (sqlstate == error.ExtraInfo().end()) {
		return false;
	}
	// a feature that is not supported, a value that is not valid, a name that is missing or not allowed
	for (auto error_class : {"0A", "22", "42"}) {
		if (StringUtil::StartsWith(sqlstate->second, error_class)) {
			return true;
		}
	}
	return false;
}

//! The time zones of the servers that were found for the time zones of DuckDB, by attached database and name of
//! DuckDB. Empty for a zone without one
class PostgresTimeZoneCache : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "postgres_time_zones";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		// not evicted
		return optional_idx();
	}

	mutex lock;
	unordered_map<string, string> zones;
	//! The times the zones were cleared, an answer that was asked for before a clear is not kept
	idx_t clear_count = 0;
};

static shared_ptr<PostgresTimeZoneCache> GetCache(ClientContext &context) {
	return ObjectCache::GetObjectCache(context).GetOrCreate<PostgresTimeZoneCache>(PostgresTimeZoneCache::ObjectType());
}

string PostgresTimeZone::GetRemoteTimeZone(ClientContext &context, PostgresCatalog &catalog, const string &local_zone) {
	if (local_zone.empty() || StringUtil::CIEquals(local_zone, "UTC") || StringUtil::CIEquals(local_zone, "Etc/UTC")) {
		// no rules to compare
		return local_zone;
	}
	Value calendar;
	if (context.db->TryGetCurrentSetting("Calendar", calendar) && !calendar.IsNull() &&
	    !StringUtil::CIEquals(calendar.ToString(), "gregorian") &&
	    !StringUtil::CIEquals(calendar.ToString(), "iso8601")) {
		// the offsets on DuckDB's side are computed with the global calendar and are right for a Gregorian one, with
		// another calendar the rules are not compared
		return local_zone;
	}
	auto cache = GetCache(context);
	auto key = to_string(catalog.GetOid()) + " " + local_zone;
	string remote_zone;
	bool is_known = false;
	idx_t clear_count;
	{
		lock_guard<mutex> guard(cache->lock);
		auto entry = cache->zones.find(key);
		if (entry != cache->zones.end()) {
			remote_zone = entry->second;
			is_known = true;
		}
		clear_count = cache->clear_count;
	}
	if (!is_known) {
		bool is_final = true;
		try {
			remote_zone = ResolveTimeZone(context, catalog, local_zone);
		} catch (std::exception &ex) {
			// the rules could not be compared
			remote_zone.clear();
			is_final = IsFinalError(ErrorData(ex));
		}
		lock_guard<mutex> guard(cache->lock);
		if (is_final && cache->clear_count == clear_count) {
			cache->zones[key] = remote_zone;
		}
	}
	return remote_zone.empty() ? local_zone : remote_zone;
}

void PostgresTimeZone::ClearCache(ClientContext &context) {
	auto cache = GetCache(context);
	lock_guard<mutex> guard(cache->lock);
	cache->zones.clear();
	cache->clear_count++;
}

} // namespace duckdb
