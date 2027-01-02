#include "storage/postgres_index_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "storage/postgres_schema_entry.hpp"
#include "storage/postgres_table_entry.hpp"

namespace duckdb {

PostgresIndexEntry::PostgresIndexEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateIndexInfo &info,
                                       string table_name_p)
    : IndexCatalogEntry(catalog, schema, info), table_name(std::move(table_name_p)) {
}

Identifier PostgresIndexEntry::GetSchemaName() const {
	return schema.name;
}

Identifier PostgresIndexEntry::GetTableName() const {
	return Identifier(table_name);
}

unique_ptr<CreateInfo> PostgresIndexEntry::GetInfo() const {
	auto info = IndexCatalogEntry::GetInfo();
	auto &index_info = info->Cast<CreateIndexInfo>();
	if (index_info.constraint_type == IndexConstraintType::PRIMARY) {
		// DuckDB has no statement for the index of a primary key, it is written as a unique index
		index_info.constraint_type = IndexConstraintType::UNIQUE;
	}
	auto &expressions = index_info.parsed_expressions;
	for (auto &key : keys) {
		if (key.is_column) {
			expressions.push_back(make_uniq<ColumnRefExpression>(Identifier(key.text)));
			continue;
		}
		try {
			expressions.push_back(Parser::GetBuiltinParser().ParseSingleExpression(key.text));
		} catch (std::exception &) {
			// an expression of Postgres that DuckDB cannot read leaves the index without keys
			expressions.clear();
			break;
		}
	}
	if (!expressions.empty() && !keys.empty()) {
		SetDuckDBIndex(index_info);
	}
	return info;
}

void PostgresIndexEntry::SetDuckDBIndex(CreateIndexInfo &info) const {
	if (info.index_type != "btree") {
		// DuckDB has no index for the other access methods
		return;
	}
	auto cached_table = schema.Cast<PostgresSchemaEntry>().GetCachedTable(table_name);
	if (!cached_table) {
		return;
	}
	auto &table = cached_table->Cast<PostgresTableEntry>();
	vector<LogicalIndex> key_columns;
	for (auto &key : keys) {
		auto column = std::find(table.postgres_names.begin(), table.postgres_names.end(), key.text);
		if (!key.is_column || column == table.postgres_names.end()) {
			// DuckDB would bind and compute an expression of Postgres in its own way
			return;
		}
		key_columns.emplace_back(NumericCast<idx_t>(column - table.postgres_names.begin()));
		if (table.GetColumn(key_columns.back()).Generated()) {
			return;
		}
	}
	bool exact_values = true;
	for (idx_t i = 0; i < keys.size(); i++) {
		auto column_id = table.GetColumns().LogicalToPhysical(key_columns[i]).index;
		// DuckDB numbers the columns of an index in the order of their first use
		if (std::find(info.column_ids.begin(), info.column_ids.end(), column_id) == info.column_ids.end()) {
			info.column_ids.push_back(column_id);
		}
		// DuckDB gives the second of two columns that differ only in case another name
		auto &colref = info.parsed_expressions[i]->Cast<ColumnRefExpression>();
		colref.ColumnNamesMutable().back() = table.GetColumn(key_columns[i]).Name();
		auto &type = table.postgres_types[key_columns[i].index];
		exact_values = exact_values && type.info != PostgresTypeAnnotation::NUMERIC_AS_DOUBLE;
	}
	info.index_type = ART::TYPE_NAME;
	if (!predicate.empty() || !exact_values || !covers_table) {
		// the rows that DuckDB gets, or their rounded values, can break what is unique in Postgres
		info.constraint_type = IndexConstraintType::NONE;
	}
}

string PostgresIndexEntry::ToSQL() const {
	auto info = GetInfo();
	auto &index_info = info->Cast<CreateIndexInfo>();
	if (index_info.parsed_expressions.empty()) {
		return string();
	}
	if (index_info.index_type == "btree") {
		// the default access method of Postgres is left out as DuckDB leaves out its own
		index_info.index_type = ART::TYPE_NAME;
	}
	if (IsUnique()) {
		// the statement shows what is unique in Postgres
		index_info.constraint_type = IndexConstraintType::UNIQUE;
	}
	info->StripCatalogQualification();
	auto sql = info->ToString();
	if (!predicate.empty()) {
		// DuckDB has no partial indexes, the predicate stands where Postgres has it
		sql.insert(sql.size() - 1, " WHERE " + predicate);
	}
	return sql;
}

} // namespace duckdb
