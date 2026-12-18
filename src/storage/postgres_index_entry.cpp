#include "storage/postgres_index_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parser.hpp"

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
	return info;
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
	info->StripCatalogQualification();
	auto sql = info->ToString();
	if (!predicate.empty()) {
		// DuckDB has no partial indexes, the predicate stands where Postgres has it
		sql.insert(sql.size() - 1, " WHERE " + predicate);
	}
	return sql;
}

} // namespace duckdb
