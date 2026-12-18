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
#include "postgres_utils.hpp"
#include "postgres_version.hpp"

namespace duckdb {

class PostgresFilterPushdown {
public:
	static bool CanPushExpressionDown(ClientContext &, const LogicalGet &, Expression &expr);
	//! Whether the filters on a column can be evaluated by Postgres
	static bool SupportsPushdownType(const FunctionData &bind_data, idx_t col_idx);

	//! use_text_protocol: whether the scan reads its rows with the text protocol
	static string TransformFilters(const vector<column_t> &column_ids, optional_ptr<TableFilterSet> filters,
	                               const vector<string> &names, const vector<PostgresType> &postgres_types,
	                               PostgresInstanceType instance_type, bool use_text_protocol);

private:
	// TODO
	// static string TransformCTIDLiteral(const Value &val);
};

} // namespace duckdb
