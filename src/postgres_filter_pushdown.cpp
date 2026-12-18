#include "postgres_filter_pushdown.hpp"
#include "postgres_utils.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "postgres_scanner.hpp"
#include "postgres_type_oids.hpp"

#include "dbconnector/table_scan/filter_pushdown.hpp"
#include "dbconnector/table_scan/filter_util.hpp"

namespace duckdb {

static string WriteDistinctFrom(ExpressionType distinct_type, const string &column_name,
                                const string &constant_string) {
	switch (distinct_type) {
	case ExpressionType::COMPARE_DISTINCT_FROM:
		return StringUtil::Format("%s %s %s", column_name, "IS DISTINCT FROM", constant_string);
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		return StringUtil::Format("%s %s %s", column_name, "IS NOT DISTINCT FROM", constant_string);
	default:
		throw InvalidInputException("Unsupported DISTINCT FROM comparion type: %s", EnumUtil::ToString(distinct_type));
	}
}

static dbconnector::table_scan::FilterPushdown::Config
CreatePostgresConfig(PostgresInstanceType instance_type = PostgresInstanceType::POSTGRES) {
	using namespace dbconnector;

	if (instance_type == PostgresInstanceType::REDSHIFT) {
		// Redshift does not understand the '\x...' bytea hex format, '\x41'::BYTEA is read as the bytes "x41"
		return table_scan::FilterPushdown::CreateConfig('"', '\'', query::QuoteEscapeStyle::DOUBLE_QUOTE, "FROM_HEX('",
		                                                "')", "C", WriteDistinctFrom);
	}
	return table_scan::FilterPushdown::CreateConfig('"', '\'', query::QuoteEscapeStyle::DOUBLE_QUOTE, "'\\x",
	                                                "'::BYTEA", "C", WriteDistinctFrom);
}

//! The type of the value that DuckDB gets when the scan converts a column, empty when it is read as it is stored
static string GetReadType(const PostgresType &type) {
	if (type.oid == JSONOID) {
		return "TEXT";
	}
	switch (type.info) {
	case PostgresTypeAnnotation::NUMERIC_AS_DOUBLE:
		return "DOUBLE PRECISION";
	case PostgresTypeAnnotation::CAST_TO_VARCHAR:
		return "VARCHAR";
	case PostgresTypeAnnotation::JSONB:
		return "TEXT";
	default:
		return string();
	}
}

//! Whether NULL checks can omit the cast
static bool NullCheckAsStored(const PostgresType &type) {
	return type.info == PostgresTypeAnnotation::NUMERIC_AS_DOUBLE || type.oid == JSONOID;
}

//! Whether Postgres can compare the fields of a STRUCT column as DuckDB reads them
static bool HasFieldsAsRead(const PostgresType &type) {
	if (!GetReadType(type).empty()) {
		return false;
	}
	// also not a CHAR(n) field: Postgres compares it without the spaces at the end of a constant
	if (type.info != PostgresTypeAnnotation::STANDARD) {
		return false;
	}
	for (auto &child : type.children) {
		if (!HasFieldsAsRead(child)) {
			return false;
		}
	}
	return true;
}

//! Whether the filter that is written for a column only tests the column for NULL
static bool OnlyChecksNull(const string &filter_text, const string &column) {
	idx_t position = filter_text.find(column);
	if (position == string::npos) {
		return false;
	}
	while (position != string::npos) {
		position += column.size();
		if (filter_text.compare(position, 8, " IS NULL") != 0 &&
		    filter_text.compare(position, 12, " IS NOT NULL") != 0) {
			return false;
		}
		position = filter_text.find(column, position);
	}
	return true;
}

//! Whether a filter compares with a string that ends in a space
static bool HasConstantEndingInSpace(const Expression &filter) {
	if (filter.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		auto &value = filter.Cast<BoundConstantExpression>().GetValue();
		return value.type().id() == LogicalTypeId::VARCHAR && !value.IsNull() &&
		       StringUtil::EndsWith(StringValue::Get(value), " ");
	}
	// an optional filter keeps its filter in the bind data
	auto child_filter = ExpressionFilter::GetOptionalFilterChild(filter);
	if (child_filter && HasConstantEndingInSpace(*child_filter)) {
		return true;
	}
	bool result = false;
	ExpressionIterator::EnumerateChildren(
	    filter, [&](const Expression &child) { result = result || HasConstantEndingInSpace(child); });
	return result;
}

bool PostgresFilterPushdown::CanPushExpressionDown(ClientContext &, const LogicalGet &, Expression &expr) {
	using dbconnector::table_scan::FilterPushdown;

	auto config = CreatePostgresConfig();
	string filter = FilterPushdown::TransformFilterExpression(config, "dummy", expr);
	return !filter.empty();
}

bool PostgresFilterPushdown::SupportsPushdownType(const FunctionData &bind_data_p, idx_t col_idx) {
	auto &bind_data = bind_data_p.Cast<PostgresBindData>();
	if (col_idx >= bind_data.postgres_types.size() || bind_data.types[col_idx].id() != LogicalTypeId::STRUCT) {
		return true;
	}
	// the filter writer addresses a field as a composite stores it, DuckDB filters a struct that is read otherwise
	return HasFieldsAsRead(bind_data.postgres_types[col_idx]);
}

string PostgresFilterPushdown::TransformFilters(const vector<column_t> &column_ids,
                                                optional_ptr<TableFilterSet> filters, const vector<string> &names,
                                                const vector<PostgresType> &postgres_types,
                                                PostgresInstanceType instance_type, bool use_text_protocol) {
	using namespace dbconnector;
	if (!filters || !filters->HasFilters()) {
		// no filters
		return string();
	}
	string result;
	for (auto &entry : *filters) {
		auto column_id = column_ids[entry.GetIndex()];
		auto &filter = entry.Filter();
		auto config = CreatePostgresConfig(instance_type);
		string filter_text;
		if (column_id == POSTGRES_COLUMN_IDENTIFIER_TABLE_OID) {
			// a system column of Postgres: unlike rowid (that is NULL in a scan with filters) it has a value
			auto &expr = table_scan::FilterUtil::GetExpression(filter, "PostgresFilterPushdown::TransformFilters");
			// compared as the BIGINT that the scan reads, an oid has another range
			filter_text = table_scan::FilterPushdown::TransformFilterExpression(config, "tableoid::BIGINT", expr);
		} else if (IsVirtualColumn(column_id)) {
			filter_text = table_scan::FilterPushdown::TransformFilter(config, "ctid", filter, column_id);
		} else {
			auto column = PostgresUtils::WriteIdentifier(names[column_id]);
			auto &expr = table_scan::FilterUtil::GetExpression(filter, "PostgresFilterPushdown::TransformFilters");
			filter_text = table_scan::FilterPushdown::TransformFilterExpression(config, column, expr);
			auto read_type = column_id < postgres_types.size() ? GetReadType(postgres_types[column_id]) : string();
			if (read_type.empty() && !use_text_protocol && column_id < postgres_types.size() &&
			    postgres_types[column_id].info == PostgresTypeAnnotation::FIXED_LENGTH_CHAR &&
			    HasConstantEndingInSpace(expr)) {
				// Postgres compares a CHAR(n) without the spaces at the end of both sides, a binary read returns the
				// value without them and DuckDB keeps the ones of the constant
				read_type = "TEXT";
			}
			// a number is NULL with and without the cast to DOUBLE PRECISION, which fails outside of the range
			bool only_checks_null = !read_type.empty() && NullCheckAsStored(postgres_types[column_id]) &&
			                        OnlyChecksNull(filter_text, column);
			if (!read_type.empty() && !only_checks_null) {
				// the filter compares the values that DuckDB reads
				column = "CAST(" + column + " AS " + read_type + ")";
				filter_text = table_scan::FilterPushdown::TransformFilterExpression(config, column, expr);
			}
		}

		if (filter_text.empty()) {
			if (table_scan::FilterUtil::IsInternalFilter(filter)) {
				continue;
			}
			throw NotImplementedException(
			    "Unsupported filter pushdown, use 'pg_enable_filter_pushdown=FALSE' to disable pushdowns."
			    " Problematic filter: \"%s\"",
			    table_scan::FilterUtil::ToString(filter));
		}
		if (!result.empty()) {
			result += " AND ";
		}
		result += filter_text;
	}
	return result;
}

} // namespace duckdb
