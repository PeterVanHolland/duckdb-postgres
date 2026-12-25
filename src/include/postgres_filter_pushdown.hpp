//===----------------------------------------------------------------------===//
//                         DuckDB
//
// postgres_filter_pushdown.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "postgres_version.hpp"

namespace duckdb {

struct PostgresBindData;

class PostgresFilterPushdown {
public:
	static bool CanPushExpressionDown(ClientContext &, const LogicalGet &, Expression &expr);

	static string TransformFilters(const vector<column_t> &column_ids, optional_ptr<TableFilterSet> filters,
	                               const PostgresBindData &bind_data);
	//! Whether the filters compare every column of a key of the table with constants by = or IN
	static bool SelectsByKey(const vector<column_t> &column_ids, optional_ptr<TableFilterSet> filters,
	                         const PostgresBindData &bind_data);

private:
	// TODO
	// static string TransformCTIDLiteral(const Value &val);
};

} // namespace duckdb
