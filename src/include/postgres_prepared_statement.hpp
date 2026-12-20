//===----------------------------------------------------------------------===//
//                         DuckDB
//
// postgres_prepared_statement.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "postgres_result.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/shared_ptr.hpp"

namespace duckdb {
class PostgresConnection;

//! The names of the statements of a connection that were destroyed without a Close on the server. A reset of the
//! connection drops its statements on the server, so the name of a statement from before a reset is not kept
class PostgresAbandonedStatements {
public:
	idx_t GetResets();
	void Reset();
	void Add(idx_t statement_resets, string name);
	bool Take(string &name);

private:
	mutex lock;
	idx_t resets = 0;
	vector<string> names;
};

//! Owns a prepared statement created with PQprepare: holds the statement name, the query text, the ID of the
//! pooled connection the statement was prepared on and the PQprepare result. The constructor throws if the
//! preparation failed.
//! A statement that is destroyed without Destroy() leaves its name with its connection, which another thread may
//! be using by then. The next bind of a postgres_query or postgres_execute on the connection closes it.
class PostgresPreparedStatement {
public:
	PostgresPreparedStatement(PostgresConnection &con, uint64_t pool_connection_id_p, string name_p, string query_p,
	                          PGresult *prepare_result_p);
	~PostgresPreparedStatement();

	PostgresPreparedStatement(const PostgresPreparedStatement &) = delete;
	PostgresPreparedStatement &operator=(const PostgresPreparedStatement &) = delete;

public:
	//! Generates a prepared statement name that is unique within the process
	static string GenerateName();

	uint64_t GetPoolConnectionId() const;
	const string &GetName() const;
	const string &GetQuery() const;
	PGresult *GetPrepareResult() const;

	//! Closes the statement on the server, con must be the connection the statement was prepared on
	void Destroy(PostgresConnection &con);
	//! Closes the statements of the connection that were destroyed without Destroy()
	static void CloseAbandoned(ClientContext &context, PostgresConnection &con);
	bool IsDestroyed() const;
	//! Whether this is the unnamed statement. It is only used to describe the result, never executed: the next
	//! Parse or simple query on the connection replaces it, so it needs no Close
	bool IsUnnamed() const;

private:
	uint64_t pool_connection_id;
	string name;
	string query;
	PostgresResult prepare_result;
	bool destroyed = false;
	weak_ptr<PostgresAbandonedStatements> abandoned_statements;
	//! The resets of the connection when the statement was prepared
	idx_t resets;
};

} // namespace duckdb
