//===----------------------------------------------------------------------===//
//                         DuckDB
//
// postgres_cte_columns.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/query_node.hpp"

namespace duckdb {

//! Postgres computes every column of a CTE that it materializes, DuckDB leaves out the columns that nothing reads.
//! A value that only Postgres computes can raise an error that DuckDB does not raise
struct PostgresCTEColumns {
	//! Whether Postgres computes such a value for the statement, sql is the text that Postgres gets for it
	static bool HasUnreadComputation(ClientContext &context, QueryNode &node, const string &sql);
};

} // namespace duckdb
