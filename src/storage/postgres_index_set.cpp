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
#include "storage/postgres_table_entry.hpp"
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
	auto change = new_name.empty() ? PostgresIndexChange::DROPPED : PostgresIndexChange::CHANGED;
	ChangeIndexes(context, table_name, new_name, [&](vector<string> &) { return change; });
}

vector<string> PostgresIndexSet::GetColumns(ClientContext &context, PostgresTransaction &transaction,
                                            const string &table_name) {
	auto schema_name = schema.name.GetIdentifierName();
	auto result =
	    transaction.Query(context, PostgresTableSet::GetInitializeQueryInformationSchema(schema_name, table_name));
	const idx_t column_name_index = 3;
	vector<string> columns;
	for (idx_t row = 0; row < result->Count(); row++) {
		columns.push_back(result->GetString(row, column_name_index));
	}
	return columns;
}

vector<string> PostgresIndexSet::GetIndexedColumns(ClientContext &context, const string &table_name) {
	if (!PostgresUtils::UseInformationSchemaIntrospection(context)) {
		return vector<string>();
	}
	auto &transaction = PostgresTransaction::Get(context, catalog);
	bool has_indexes = false;
	Scan(context, transaction, [&](CatalogEntry &entry) {
		has_indexes = has_indexes || entry.Cast<PostgresIndexEntry>().table_name == table_name;
	});
	return has_indexes ? GetColumns(context, transaction, table_name) : vector<string>();
}

void PostgresIndexSet::ColumnsChanged(ClientContext &context, const string &table_name,
                                      const vector<string> &columns_before, bool renamed) {
	// the names that the columns have after the statement, none for a column that is gone
	unordered_map<string, string> new_names;
	if (!columns_before.empty()) {
		auto columns_after = GetColumns(context, PostgresTransaction::Get(context, catalog), table_name);
		unordered_set<string> before(columns_before.begin(), columns_before.end());
		unordered_set<string> after(columns_after.begin(), columns_after.end());
		vector<string> gone, added;
		for (auto &column : columns_before) {
			if (after.find(column) == after.end()) {
				gone.push_back(column);
			}
		}
		for (auto &column : columns_after) {
			if (before.find(column) == before.end()) {
				added.push_back(column);
			}
		}
		if (!renamed) {
			for (auto &column : gone) {
				new_names[column] = string();
			}
		} else if (gone.size() == 1 && added.size() == 1) {
			new_names[gone[0]] = added[0];
		}
	}
	ChangeIndexes(context, table_name, table_name, [&](vector<string> &column_names) {
		auto change = PostgresIndexChange::NONE;
		for (auto &column_name : column_names) {
			auto new_name = new_names.find(column_name);
			if (new_name == new_names.end()) {
				continue;
			}
			if (new_name->second.empty()) {
				return PostgresIndexChange::DROPPED;
			}
			column_name = new_name->second;
			change = PostgresIndexChange::CHANGED;
		}
		return change;
	});
}

void PostgresIndexSet::ChangeIndexes(ClientContext &context, const string &table_name, const string &new_table_name,
                                     const std::function<PostgresIndexChange(vector<string> &)> &change) {
	if (!PostgresUtils::UseInformationSchemaIntrospection(context)) {
		ReloadAtNextUse(context);
		return;
	}
	auto &transaction = PostgresTransaction::Get(context, catalog);
	// the changed indexes with the columns that they use now, a dropped one has no definition
	unordered_map<string, pair<unique_ptr<CreateInfo>, vector<string>>> changed;
	Scan(context, transaction, [&](CatalogEntry &entry) {
		auto &index = entry.Cast<PostgresIndexEntry>();
		if (index.table_name != table_name) {
			return;
		}
		auto column_names = index.column_names;
		auto index_change = change(column_names);
		if (index_change == PostgresIndexChange::NONE) {
			return;
		}
		auto &definition = changed[entry.name.GetIdentifierName()];
		if (index_change == PostgresIndexChange::CHANGED) {
			definition = make_pair(index.GetInfo(), std::move(column_names));
		}
	});
	for (auto &index : changed) {
		// the entry comes back when the transaction does not commit
		transaction.ReloadAtEnd(context, *this, index.first);
	}
	RetainEntries([&](CatalogEntry &entry) { return changed.find(entry.name.GetIdentifierName()) == changed.end(); });
	for (auto &index : changed) {
		auto &definition = index.second;
		if (definition.first) {
			CreateIndexEntry(transaction, definition.first->Cast<CreateIndexInfo>(), new_table_name, definition.second);
		}
	}
}

optional_ptr<CatalogEntry> PostgresIndexSet::CreateIndexEntry(PostgresTransaction &transaction, CreateIndexInfo &info,
                                                              const string &table_name,
                                                              const vector<string> &column_names) {
	auto entry = make_shared_ptr<PostgresIndexEntry>(catalog, schema, info, table_name);
	entry->column_names = column_names;
	return CreateEntry(transaction, std::move(entry));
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
	vector<string> column_names;
	for (auto &column_id : info.column_ids) {
		column_names.push_back(table.Cast<PostgresTableEntry>().postgres_names[column_id]);
	}
	return CreateIndexEntry(transaction, info, table.name.GetIdentifierName(), column_names);
}

} // namespace duckdb
