#include "postgres_prepared_statement.hpp"
#include "postgres_connection.hpp"

#include <atomic>

namespace duckdb {

idx_t PostgresAbandonedStatements::GetResets() {
	lock_guard<mutex> guard(lock);
	return resets;
}

void PostgresAbandonedStatements::Reset() {
	lock_guard<mutex> guard(lock);
	resets++;
	names.clear();
}

void PostgresAbandonedStatements::Add(idx_t statement_resets, string name) {
	lock_guard<mutex> guard(lock);
	if (statement_resets == resets) {
		names.push_back(std::move(name));
	}
}

bool PostgresAbandonedStatements::Take(string &name) {
	lock_guard<mutex> guard(lock);
	if (names.empty()) {
		return false;
	}
	name = std::move(names.back());
	names.pop_back();
	return true;
}

PostgresPreparedStatement::PostgresPreparedStatement(PostgresConnection &con, uint64_t pool_connection_id_p,
                                                     string name_p, string query_p, PGresult *prepare_result_p)
    : pool_connection_id(pool_connection_id_p), name(std::move(name_p)), query(std::move(query_p)),
      prepare_result(prepare_result_p), abandoned_statements(con.GetAbandonedStatements()),
      resets(con.GetAbandonedStatements()->GetResets()) {
	if (!prepare_result.res) {
		// the query is not part of the message - it can contain the values of filters and parameters,
		// pg_debug_show_queries shows it
		throw BinderException("Failed to prepare query (no result returned): %s", PQerrorMessage(con.GetConn()));
	}
	if (PQresultStatus(prepare_result.res) != PGRES_COMMAND_OK) {
		throw BinderException(PostgresUtils::GetErrorInfo(prepare_result.res),
		                      "Failed to prepare query: " +
		                          PostgresUtils::GetErrorMessage(prepare_result.res, con.GetConn()));
	}
}

PostgresPreparedStatement::~PostgresPreparedStatement() {
	if (destroyed || IsUnnamed()) {
		return;
	}
	try {
		auto statements = abandoned_statements.lock();
		if (statements) {
			statements->Add(resets, std::move(name));
		}
	} catch (...) {
		// suppress
	}
}

string PostgresPreparedStatement::GenerateName() {
	// statement names only need to be unique within a Postgres session, a process-wide counter guarantees this
	static std::atomic<uint64_t> counter {0};
	return "duckdb_stmt_" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

uint64_t PostgresPreparedStatement::GetPoolConnectionId() const {
	return pool_connection_id;
}

const string &PostgresPreparedStatement::GetName() const {
	return name;
}

const string &PostgresPreparedStatement::GetQuery() const {
	return query;
}

PGresult *PostgresPreparedStatement::GetPrepareResult() const {
	return prepare_result.res;
}

static void CheckClosed(PostgresConnection &con, PGresult *result, const string &name) {
	PostgresResult close_result(result);
	if (!close_result.res || PQresultStatus(close_result.res) != PGRES_COMMAND_OK) {
		auto error = PostgresUtils::GetErrorMessage(close_result.res, con.GetConn());
		throw Exception(PostgresUtils::GetErrorInfo(close_result.res), ExceptionType::INVALID,
		                StringUtil::Format("Failed to close prepared statement \"%s\": %s", name, string(error)));
	}
}

void PostgresPreparedStatement::Destroy(PostgresConnection &con) {
	if (destroyed) {
		return;
	}
	// mark the statement as destroyed even if closing fails, so it is never executed again
	destroyed = true;
	if (IsUnnamed()) {
		// the server drops the unnamed statement at the next Parse or simple query, closing it costs a round trip
		return;
	}

	con.DiscardActiveCommand();
	auto conn_lock = con.Lock();
	CheckClosed(con, PQclosePrepared(con.GetConn(), name.c_str()), name);
}

void PostgresPreparedStatement::CloseAbandoned(ClientContext &context, PostgresConnection &con) {
	auto &statements = *con.GetAbandonedStatements();
	string name;
	while (statements.Take(name)) {
		try {
			// closing a statement that the server no longer has is not an error
			CheckClosed(con, con.ClosePrepared(context, name), name);
		} catch (InterruptException &) {
			// the interrupt can come before the close is sent
			statements.Add(statements.GetResets(), name);
			throw;
		}
	}
}

bool PostgresPreparedStatement::IsDestroyed() const {
	return destroyed;
}

bool PostgresPreparedStatement::IsUnnamed() const {
	return name.empty();
}

} // namespace duckdb
