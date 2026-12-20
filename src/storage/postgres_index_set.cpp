#include "storage/postgres_index_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"

#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

#include "postgres_sql_writer.hpp"
#include "postgres_utils.hpp"
#include "storage/postgres_index_entry.hpp"
#include "storage/postgres_schema_entry.hpp"
#include "storage/postgres_table_entry.hpp"
#include "storage/postgres_transaction.hpp"

namespace duckdb {

PostgresIndexSet::PostgresIndexSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> index_result_p)
    : PostgresInSchemaSet(schema, !index_result_p), index_result(std::move(index_result_p)) {
}

string PostgresIndexSet::GetInitializeQuery(const vector<string> &schemas, const string &row_condition) {
	// one row per key with its column name or the text of its expression
	string base_query = R"(
SELECT pg_namespace.oid, pg_class.relname, index_class.relname, indisunique, indisprimary, amname,
       table_column.attname,
       CASE WHEN table_column.attname IS NULL THEN pg_get_indexdef(indexrelid, key_column.attnum, true) END,
       pg_get_expr(indpred, indrelid, true)
FROM pg_index
JOIN pg_class AS index_class ON index_class.oid = indexrelid
JOIN pg_class ON pg_class.oid = indrelid
JOIN pg_namespace ON pg_namespace.oid = pg_class.relnamespace
JOIN pg_am ON pg_am.oid = index_class.relam
JOIN pg_attribute AS key_column ON key_column.attrelid = indexrelid AND indclass[key_column.attnum - 1] <> 0
LEFT JOIN pg_attribute AS table_column
    ON table_column.attrelid = indrelid AND table_column.attnum = indkey[key_column.attnum - 1]
WHERE pg_class.relkind IN ('r', 'm', 'p') AND index_class.relkind IN ('i', 'I')${TABLES}
${CONDITION}
ORDER BY pg_namespace.oid, index_class.relname, key_column.attnum;
)";
	base_query = StringUtil::Replace(base_query, "${TABLES}", row_condition);
	string condition;
	if (schemas.size() > 0) {
		condition += "AND pg_namespace.nspname IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

struct PostgresIndexRows {
	string table_name;
	string index_name;
	IndexConstraintType constraint_type;
	string index_type;
	vector<PostgresIndexKey> keys;
	string predicate;
};

struct PostgresChangedIndex {
	unique_ptr<CreateInfo> info;
	vector<string> column_names;
	vector<PostgresIndexKey> keys;
	string predicate;
};

static vector<PostgresIndexRows> ReadIndexes(PostgresResult &result, idx_t start, idx_t end) {
	vector<PostgresIndexRows> indexes;
	for (idx_t row = start; row < end; row++) {
		auto index_name = result.GetString(row, 2);
		if (indexes.empty() || indexes.back().index_name != index_name) {
			PostgresIndexRows index;
			index.table_name = result.GetString(row, 1);
			index.index_name = std::move(index_name);
			if (result.GetBool(row, 4)) {
				index.constraint_type = IndexConstraintType::PRIMARY;
			} else if (result.GetBool(row, 3)) {
				index.constraint_type = IndexConstraintType::UNIQUE;
			} else {
				index.constraint_type = IndexConstraintType::NONE;
			}
			index.index_type = result.GetString(row, 5);
			if (!result.IsNull(row, 8)) {
				index.predicate = result.GetString(row, 8);
			}
			indexes.push_back(std::move(index));
		}
		PostgresIndexKey key;
		key.is_column = !result.IsNull(row, 6);
		key.text = result.GetString(row, key.is_column ? 6 : 7);
		indexes.back().keys.push_back(std::move(key));
	}
	return indexes;
}

void PostgresIndexSet::TableChanged(ClientContext &context, const string &table_name, const string &new_name) {
	if (ReloadFromPostgres(context)) {
		return;
	}
	auto change = new_name.empty() ? PostgresIndexChange::DROPPED : PostgresIndexChange::CHANGED;
	ChangeIndexes(context, table_name, new_name, [&](CreateIndexInfo &, vector<string> &) { return change; });
}

//! The names that DuckDB gives columns of Postgres, the second of two that differ only in case gets another one
static vector<string> GetDuckDBColumnNames(const vector<string> &postgres_names) {
	ColumnList columns(/*allow_duplicate_names=*/true);
	for (auto &name : postgres_names) {
		columns.AddColumn(ColumnDefinition(Identifier(name), LogicalType::BOOLEAN));
	}
	return columns.GetColumnNames();
}

void PostgresIndexSet::GetIndexedTables(ClientContext &context, vector<PostgresIndexedColumns> &result) {
	set<string> table_names;
	Scan(context, PostgresTransaction::Get(context, catalog), [&](CatalogEntry &entry) {
		auto &index = entry.Cast<PostgresIndexEntry>();
		if (index.keys.empty()) {
			table_names.insert(index.table_name);
		}
	});
	for (auto &table_name : table_names) {
		PostgresIndexedColumns table;
		table.schema = schema.name.GetIdentifierName();
		table.table = table_name;
		result.push_back(std::move(table));
	}
}

bool PostgresIndexSet::ReloadFromPostgres(ClientContext &context) {
	if (PostgresUtils::UseInformationSchemaIntrospection(context)) {
		return false;
	}
	ReloadAtNextUse(context);
	return true;
}

void PostgresIndexSet::ColumnsChanged(ClientContext &context, const string &table_name,
                                      const vector<string> &columns_before, const vector<string> &columns_after,
                                      bool renamed) {
	// the names that the columns have after the statement, none for a column that is gone
	unordered_map<string, string> new_names;
	if (!columns_before.empty()) {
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
	// the definition of an index has the names of DuckDB, a rename keeps the columns where they are
	case_insensitive_map_t<string> new_definition_names;
	if (columns_before.size() == columns_after.size()) {
		auto names_before = GetDuckDBColumnNames(columns_before);
		auto names_after = GetDuckDBColumnNames(columns_after);
		for (idx_t i = 0; i < names_before.size(); i++) {
			if (names_before[i] != names_after[i]) {
				new_definition_names[names_before[i]] = names_after[i];
			}
		}
	}
	ChangeIndexes(context, table_name, table_name, [&](CreateIndexInfo &info, vector<string> &column_names) {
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
		for (auto &expression : info.parsed_expressions) {
			ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(
			    *expression, [&](ColumnRefExpression &colref) {
				    // the references have no table in front of the column
				    auto new_name = new_definition_names.find(colref.ColumnNames().back().GetIdentifierName());
				    if (new_name != new_definition_names.end()) {
					    colref.ColumnNamesMutable().back() = Identifier(new_name->second);
					    change = PostgresIndexChange::CHANGED;
				    }
			    });
		}
		return change;
	});
}

void PostgresIndexSet::ChangeIndexes(
    ClientContext &context, const string &table_name, const string &new_table_name,
    const std::function<PostgresIndexChange(CreateIndexInfo &, vector<string> &)> &change) {
	auto &transaction = PostgresTransaction::Get(context, catalog);
	// the changed indexes with the columns that they use now, a dropped one has no definition
	unordered_map<string, PostgresChangedIndex> changed;
	Scan(context, transaction, [&](CatalogEntry &entry) {
		auto &index = entry.Cast<PostgresIndexEntry>();
		if (index.table_name != table_name) {
			return;
		}
		// an index that was read from Postgres keeps its keys, they are read again
		auto info = index.keys.empty() ? index.GetInfo() : index.IndexCatalogEntry::GetInfo();
		auto column_names = index.column_names;
		auto index_change = change(info->Cast<CreateIndexInfo>(), column_names);
		if (index_change == PostgresIndexChange::NONE) {
			return;
		}
		auto &definition = changed[entry.name.GetIdentifierName()];
		if (index_change == PostgresIndexChange::CHANGED) {
			definition.info = std::move(info);
			definition.column_names = std::move(column_names);
			definition.keys = index.keys;
			definition.predicate = index.predicate;
		}
	});
	for (auto &index : changed) {
		// the entry comes back when the transaction does not commit
		transaction.ReloadAtEnd(context, *this, index.first);
	}
	RetainEntries([&](CatalogEntry &entry) { return changed.find(entry.name.GetIdentifierName()) == changed.end(); });
	for (auto &index : changed) {
		auto &definition = index.second;
		if (definition.info) {
			CreateIndexEntry(transaction, definition.info->Cast<CreateIndexInfo>(), new_table_name,
			                 definition.column_names, definition.keys, definition.predicate);
		}
	}
}

optional_ptr<CatalogEntry> PostgresIndexSet::CreateIndexEntry(PostgresTransaction &transaction, CreateIndexInfo &info,
                                                              const string &table_name,
                                                              const vector<string> &column_names,
                                                              const vector<PostgresIndexKey> &keys,
                                                              const string &predicate) {
	auto entry = make_shared_ptr<PostgresIndexEntry>(catalog, schema, info, table_name);
	entry->column_names = column_names;
	entry->keys = keys;
	entry->predicate = predicate;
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
		auto indexes = ReadIndexes(index_result->GetResult(), index_result->start, index_result->end);
		CreateEntries(transaction, indexes, retained, renamed);
	} else if (!PostgresUtils::UseInformationSchemaIntrospection(context)) {
		// The indexes were removed from the cache (ClearEntries) or the tables have changed: they are read again
		// for this schema. A transaction with an older snapshot does not see the change of the tables
		bool current;
		// the indexes of a table whose name is gone are left out
		auto query = GetInitializeQuery({schema.name.GetIdentifierName()},
		                                PostgresTableSet::GetCurrentNameCondition(context, transaction, schema));
		auto results = transaction.QueryCatalog(context, query, current);
		if (results.size() != 1) {
			throw InternalException("PostgresIndexSet: expected one result for the query that loads indexes");
		}
		if (!current) {
			transaction.ReloadAtEnd(context, *this);
		}
		auto indexes = ReadIndexes(*results[0], 0, results[0]->Count());
		// the definitions of the session stay, and the ones that Postgres has as they were read
		unordered_map<string, reference<PostgresIndexRows>> read_indexes;
		for (auto &index : indexes) {
			read_indexes.emplace(index.index_name, index);
		}
		auto stays = [&](CatalogEntry &entry) {
			const auto &index_name = entry.name.GetIdentifierName();
			auto read_index = read_indexes.find(index_name);
			if (read_index == read_indexes.end()) {
				return false;
			}
			auto &index = entry.Cast<PostgresIndexEntry>();
			auto &read = read_index->second.get();
			if (!index.keys.empty()) {
				if (read.table_name != index.table_name || read.constraint_type != index.index_constraint_type ||
				    read.index_type != index.index_type || read.keys != index.keys ||
				    read.predicate != index.predicate) {
					return false;
				}
			} else if (read.table_name != index.table_name) {
				renamed[index_name] = index.GetInfo();
				return false;
			}
			retained.insert(index_name);
			return true;
		};
		ReconcileEntries(transaction, current, stays);
		reload = false;
		CreateEntries(transaction, indexes, retained, renamed);
	}
	index_result.reset();
	loads_ended = loads_started.load();
}

void PostgresIndexSet::LoadEntry(ClientContext &context, PostgresTransaction &transaction, const string &name) {
	// the indexes of a table whose name is gone are left out
	auto condition = PostgresTableSet::GetCurrentNameCondition(context, transaction, schema) +
	                 " AND index_class.relname = " + PostgresUtils::WriteLiteral(name) + " AND " +
	                 PostgresTransaction::OwnRowCondition("index_class");
	auto result = transaction.Query(context, GetInitializeQuery({schema.name.GetIdentifierName()}, condition));
	auto indexes = ReadIndexes(*result, 0, result->Count());
	for (auto &index : indexes) {
		// the index goes when the transaction does not commit
		transaction.ReloadAtEnd(context, *this, index.index_name);
	}
	unordered_set<string> retained;
	unordered_map<string, unique_ptr<CreateInfo>> renamed;
	CreateEntries(transaction, indexes, retained, renamed);
}

void PostgresIndexSet::EntriesCleared() {
	index_result.reset();
}

void PostgresIndexSet::CreateEntries(PostgresTransaction &transaction, const vector<PostgresIndexRows> &indexes,
                                     const unordered_set<string> &retained,
                                     unordered_map<string, unique_ptr<CreateInfo>> &renamed) {
	for (auto &index : indexes) {
		if (retained.find(index.index_name) != retained.end()) {
			continue;
		}
		auto renamed_index = renamed.find(index.index_name);
		if (renamed_index != renamed.end()) {
			CreateIndexEntry(transaction, renamed_index->second->Cast<CreateIndexInfo>(), index.table_name);
			continue;
		}
		CreateIndexInfo info;
		info.constraint_type = index.constraint_type;
		info.index_type = index.index_type;
		info.SetQualifiedName(
		    QualifiedName(info.GetQualifiedName().Catalog(), schema.name, info.GetQualifiedName().Name()));
		info.SetIndexName(Identifier(index.index_name));
		CreateIndexEntry(transaction, info, index.table_name, vector<string>(), index.keys, index.predicate);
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
