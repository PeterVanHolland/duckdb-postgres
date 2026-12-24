#pragma once

#include "duckdb.hpp"

namespace duckdb {
class PostgresCatalog;

//! Postgres and DuckDB read the rules of a time zone from two databases, which can differ for the same name
class PostgresTimeZone {
public:
	//! The name that a statement that is pushed down sets for a time zone of DuckDB, a time zone of the server that
	//! has its rules. The name of DuckDB itself if no such zone is known
	static string GetRemoteTimeZone(ClientContext &context, PostgresCatalog &catalog, const string &time_zone);
	//! Forgets the time zones that were found for the attached databases
	static void ClearCache(ClientContext &context);
};

} // namespace duckdb
