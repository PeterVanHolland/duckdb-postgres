#include "storage/postgres_index_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"

#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

#include "postgres_utils.hpp"
#include "storage/postgres_index_entry.hpp"
#include "storage/postgres_schema_entry.hpp"
#include "storage/postgres_transaction.hpp"

namespace duckdb {

PostgresIndexSet::PostgresIndexSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> index_result_p)
    : PostgresInSchemaSet(schema, !index_result_p), index_result(std::move(index_result_p)) {
}

string PostgresIndexSet::GetInitializeQuery(const vector<string> &schemas) {
	string base_query = R"(
SELECT pg_namespace.oid, tablename, indexname
FROM pg_indexes
JOIN pg_namespace ON (schemaname=nspname)
${CONDITION}
ORDER BY pg_namespace.oid;
)";
	string condition;
	if (schemas.size() > 0) {
		condition += "WHERE pg_namespace.nspname IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

void PostgresIndexSet::TableChanged(ClientContext &context, const string &table_name, const string &new_name) {
	if (!PostgresUtils::UseInformationSchemaIntrospection(context)) {
		ReloadAtNextUse(context);
		return;
	}
	auto &transaction = PostgresTransaction::Get(context, catalog);
	auto of_table = [&](CatalogEntry &entry) {
		return entry.Cast<PostgresIndexEntry>().table_name == table_name;
	};
	vector<string> index_names;
	Scan(context, transaction, [&](CatalogEntry &entry) {
		if (of_table(entry)) {
			index_names.push_back(entry.name.GetIdentifierName());
		}
	});
	for (auto &index_name : index_names) {
		// the entry comes back when the transaction does not commit
		transaction.ReloadAtEnd(context, *this, index_name);
	}
	auto removed = RetainEntries([&](CatalogEntry &entry) { return !of_table(entry); });
	if (new_name.empty()) {
		return;
	}
	for (auto &entry : removed) {
		auto info = entry->Cast<PostgresIndexEntry>().GetInfo();
		CreateIndexEntry(transaction, info->Cast<CreateIndexInfo>(), new_name);
	}
}

optional_ptr<CatalogEntry> PostgresIndexSet::CreateIndexEntry(PostgresTransaction &transaction, CreateIndexInfo &info,
                                                              const string &table_name) {
	return CreateEntry(transaction, make_shared_ptr<PostgresIndexEntry>(catalog, schema, info, table_name));
}

void PostgresIndexSet::LoadEntries(ClientContext &context, PostgresTransaction &transaction) {
	loads_started++;
	if (reload && PostgresUtils::UseInformationSchemaIntrospection(context)) {
		// nothing is read in this mode, the indexes from before a transaction that did not commit come back
		ReconcileEntries(transaction, true, [](CatalogEntry &) { return true; });
		reload = false;
		loads_ended = loads_started.load();
		return;
	}
	unordered_set<string> retained;
	unordered_map<string, unique_ptr<CreateInfo>> renamed;
	if (index_result && !reload) {
		// read together with the schemas
		CreateEntries(transaction, index_result->GetResult(), index_result->start, index_result->end, retained,
		              renamed);
	} else if (!PostgresUtils::UseInformationSchemaIntrospection(context)) {
		// The indexes were removed from the cache (ClearEntries) or the tables have changed: they are read again
		// for this schema. A transaction with an older snapshot does not see the change of the tables
		bool current;
		auto results =
		    transaction.QueryCatalog(context, GetInitializeQuery({schema.name.GetIdentifierName()}), current);
		if (results.size() != 1) {
			throw InternalException("PostgresIndexSet: expected one result for the query that loads indexes");
		}
		shared_ptr<PostgresResult> indexes = std::move(results[0]);
		if (!current) {
			transaction.ReloadAtEnd(context, *this);
		}
		// the cached indexes that Postgres still has stay as they are, on a renamed table as they were defined
		unordered_map<string, string> index_tables;
		for (idx_t row = 0; row < indexes->Count(); row++) {
			index_tables[indexes->GetString(row, 2)] = indexes->GetString(row, 1);
		}
		auto stays = [&](CatalogEntry &entry) {
			const auto &index_name = entry.name.GetIdentifierName();
			auto index_table = index_tables.find(index_name);
			if (index_table == index_tables.end()) {
				return false;
			}
			auto &index = entry.Cast<PostgresIndexEntry>();
			if (index_table->second != index.table_name) {
				renamed[index_name] = index.GetInfo();
				return false;
			}
			retained.insert(index_name);
			return true;
		};
		ReconcileEntries(transaction, current, stays);
		reload = false;
		CreateEntries(transaction, *indexes, 0, indexes->Count(), retained, renamed);
	}
	index_result.reset();
	loads_ended = loads_started.load();
}

void PostgresIndexSet::EntriesCleared() {
	index_result.reset();
}

void PostgresIndexSet::CreateEntries(PostgresTransaction &transaction, PostgresResult &result, idx_t start, idx_t end,
                                     const unordered_set<string> &retained,
                                     unordered_map<string, unique_ptr<CreateInfo>> &renamed) {
	for (idx_t row = start; row < end; row++) {
		auto table_name = result.GetString(row, 1);
		auto index_name = result.GetString(row, 2);
		if (retained.find(index_name) != retained.end()) {
			continue;
		}
		CreateIndexInfo info;
		info.constraint_type = IndexConstraintType::NONE;
		info.SetQualifiedName(
		    QualifiedName(info.GetQualifiedName().Catalog(), schema.name, info.GetQualifiedName().Name()));
		info.SetIndexName(Identifier(index_name));
		auto renamed_index = renamed.find(index_name);
		auto &index_info = renamed_index == renamed.end() ? info : renamed_index->second->Cast<CreateIndexInfo>();
		CreateIndexEntry(transaction, index_info, table_name);
	}
}

bool PostgresIndexSet::GetOnlyCase(ClientContext &context, PostgresTransaction &transaction, const string &index_name,
                                   string &only_name) {
	// Postgres narrows the names down by their length, they are compared as the cache compares them
	auto query = "SELECT relname, pg_class.oid FROM pg_class JOIN pg_namespace ON relnamespace = pg_namespace.oid "
	             "WHERE relkind IN ('i', 'I') AND nspname = " +
	             PostgresUtils::WriteLiteral(schema.name.GetIdentifierName()) + " AND length(relname) = length(" +
	             PostgresUtils::WriteLiteral(index_name) + ")";
	return GetOnlyCaseOfNames(context, transaction, query, "to_regclass", index_name, only_name);
}

void PGUnqualifyColumnReferences(ParsedExpression &expr) {
	if (expr.GetExpressionType() == ExpressionType::COLUMN_REF) {
		auto &colref = expr.Cast<ColumnRefExpression>();
		auto name = std::move(colref.ColumnNamesMutable().back());
		colref.ColumnNamesMutable() = {std::move(name)};
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, PGUnqualifyColumnReferences);
}

string PGGetCreateIndexSQL(CreateIndexInfo &info, TableCatalogEntry &tbl) {
	string sql;
	sql = "CREATE";
	if (info.constraint_type == IndexConstraintType::UNIQUE) {
		sql += " UNIQUE";
	}
	sql += " INDEX ";
	sql += PostgresUtils::QuotePostgresIdentifier(info.GetIndexName().GetIdentifierName());
	sql += " ON ";
	sql += PostgresUtils::QuotePostgresIdentifier(tbl.schema.name.GetIdentifierName()) + ".";
	sql += PostgresUtils::QuotePostgresIdentifier(tbl.name.GetIdentifierName());
	sql += "(";
	for (idx_t i = 0; i < info.parsed_expressions.size(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		PGUnqualifyColumnReferences(*info.parsed_expressions[i]);
		sql += info.parsed_expressions[i]->ToString();
	}
	sql += ")";
	return sql;
}

optional_ptr<CatalogEntry> PostgresIndexSet::CreateIndex(ClientContext &context, PostgresTransaction &transaction,
                                                         CreateIndexInfo &info, TableCatalogEntry &table) {
	transaction.ReloadAtEnd(context, *this, info.GetIndexName().GetIdentifierName());
	transaction.Query(context, PGGetCreateIndexSQL(info, table));
	return CreateIndexEntry(transaction, info, table.name.GetIdentifierName());
}

} // namespace duckdb
