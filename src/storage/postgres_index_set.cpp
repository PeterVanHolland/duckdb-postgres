#include "storage/postgres_index_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"

#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

#include "postgres_sql_writer.hpp"
#include "postgres_utils.hpp"
#include "storage/postgres_catalog.hpp"
#include "storage/postgres_index_entry.hpp"
#include "storage/postgres_schema_entry.hpp"
#include "storage/postgres_table_entry.hpp"
#include "storage/postgres_transaction.hpp"

namespace duckdb {

PostgresIndexSet::PostgresIndexSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> index_result_p)
    : PostgresInSchemaSet(schema, !index_result_p), index_result(std::move(index_result_p)),
      read_from_postgres(index_result && index_result->start < index_result->end) {
}

string PostgresIndexSet::GetInitializeQuery(const vector<string> &schemas, const string &row_condition) {
	// one row per key with its column name or the text of its expression
	string base_query = R"(
SELECT pg_namespace.oid, pg_class.relname, index_class.relname, indisunique, indisprimary, amname,
       table_column.attname,
       CASE WHEN table_column.attname IS NULL THEN pg_get_indexdef(indexrelid, key_column.attnum, true) END,
       pg_get_expr(indpred, indrelid, true),
       indisvalid AND (pg_class.relkind = 'p' OR NOT pg_class.relhassubclass)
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
	string condition;
	if (schemas.size() > 0) {
		condition += "AND pg_namespace.nspname IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	// both conditions in one replacement, a name that is put in is not searched for a placeholder
	return StringUtil::Replace(base_query, "${TABLES}\n${CONDITION}", row_condition + "\n" + condition);
}

struct PostgresIndexRows {
	string table_name;
	string index_name;
	IndexConstraintType constraint_type;
	string index_type;
	vector<PostgresIndexKey> keys;
	string predicate;
	bool covers_table = false;
};

struct PostgresChangedIndex {
	unique_ptr<CreateInfo> info;
	vector<PostgresIndexColumn> columns;
	vector<PostgresIndexKey> keys;
	string predicate;
	bool covers_table = false;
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
			index.covers_table = result.GetBool(row, 9);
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
	ChangeIndexes(context, table_name, new_name,
	              [&](CreateIndexInfo &, vector<PostgresIndexColumn> &) { return change; });
}

//! The names that DuckDB gives columns of Postgres, the second of two that differ only in case gets another one
static vector<string> GetDuckDBColumnNames(const vector<string> &postgres_names) {
	ColumnList columns(/*allow_duplicate_names=*/true);
	for (auto &name : postgres_names) {
		columns.AddColumn(ColumnDefinition(Identifier(name), LogicalType::BOOLEAN));
	}
	return columns.GetColumnNames();
}

static void AddIndexedTables(const string &schema_name, const set<string> &table_names,
                             vector<PostgresIndexedColumns> &result) {
	for (auto &table_name : table_names) {
		PostgresIndexedColumns table;
		table.schema = schema_name;
		table.table = table_name;
		result.push_back(std::move(table));
	}
}

void PostgresIndexSet::GetIndexedTables(ClientContext &context, vector<PostgresIndexedColumns> &result) {
	// only an index of the session has a definition, the cache tells without a load whether there is one
	bool has_definition = false;
	RetainEntries([&](CatalogEntry &entry) {
		has_definition = has_definition || entry.Cast<PostgresIndexEntry>().keys.empty();
		return true;
	});
	if (!has_definition && !HasKeptEntries()) {
		return;
	}
	set<string> table_names;
	Scan(context, PostgresTransaction::Get(context, catalog), [&](CatalogEntry &entry) {
		auto &index = entry.Cast<PostgresIndexEntry>();
		if (index.keys.empty()) {
			table_names.insert(index.table_name);
		}
	});
	AddIndexedTables(schema.name.GetIdentifierName(), table_names, result);
}

bool PostgresIndexSet::ReadsFromPostgres(ClientContext &context) {
	return read_from_postgres || PostgresInSchemaSet::ReadsFromPostgres(context);
}

bool PostgresIndexSet::ReloadFromPostgres(ClientContext &context) {
	if (!ReadsFromPostgres(context)) {
		return false;
	}
	ReloadAtNextUse(context);
	return true;
}

void PostgresIndexSet::ColumnsChanged(ClientContext &context, const string &table_name,
                                      const vector<string> &columns_before, const vector<string> &columns_after,
                                      bool renamed) {
	unordered_map<string, idx_t> positions_before, positions_after;
	for (idx_t i = 0; i < columns_before.size(); i++) {
		positions_before[columns_before[i]] = i;
	}
	for (idx_t i = 0; i < columns_after.size(); i++) {
		positions_after[columns_after[i]] = i;
	}
	// the names that the columns have after the statement, none for a column that is gone
	unordered_map<string, string> new_names;
	if (!columns_before.empty()) {
		vector<string> gone, added;
		for (auto &column : columns_before) {
			if (positions_after.count(column) == 0) {
				gone.push_back(column);
			}
		}
		for (auto &column : columns_after) {
			if (positions_before.count(column) == 0) {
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
	// the definition of an index has the names of DuckDB, which depend on the other columns of the table
	auto names_after = GetDuckDBColumnNames(columns_after);
	vector<string> definition_names;
	for (auto &column_before : columns_before) {
		auto new_name = new_names.find(column_before);
		auto column = positions_after.find(new_name == new_names.end() ? column_before : new_name->second);
		definition_names.push_back(column == positions_after.end() ? string() : names_after[column->second]);
	}
	ChangeIndexes(context, table_name, table_name, [&](CreateIndexInfo &info, vector<PostgresIndexColumn> &columns) {
		auto change = PostgresIndexChange::NONE;
		unordered_map<string, string> index_names;
		for (auto &column : columns) {
			// a name that Postgres does not have is one that it has cut
			auto server_name =
			    positions_before.count(column.name) > 0 ? column.name : PostgresUtils::CutIdentifier(column.name);
			auto &index_name = index_names[column.definition_name];
			auto new_name = new_names.find(server_name);
			auto position = positions_before.find(server_name);
			if (position != positions_before.end()) {
				auto &definition_name = definition_names[position->second];
				// the definition can spell a column that is not renamed in another case
				bool spelled =
				    new_name == new_names.end() && StringUtil::CIEquals(column.definition_name, definition_name);
				if (!definition_name.empty() && !spelled && column.definition_name != definition_name) {
					index_name = definition_name;
					column.definition_name = definition_name;
				}
			}
			if (new_name == new_names.end()) {
				continue;
			}
			if (new_name->second.empty()) {
				return PostgresIndexChange::DROPPED;
			}
			column.name = new_name->second;
			change = PostgresIndexChange::CHANGED;
		}
		for (auto &expression : info.parsed_expressions) {
			ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(
			    *expression, [&](ColumnRefExpression &colref) {
				    // the references have no table in front of the column
				    auto &name = colref.ColumnNames().back().GetIdentifierName();
				    auto new_name = index_names.find(name);
				    if (new_name != index_names.end() && !new_name->second.empty()) {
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
    const std::function<PostgresIndexChange(CreateIndexInfo &, vector<PostgresIndexColumn> &)> &change) {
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
		auto columns = index.columns;
		auto index_change = change(info->Cast<CreateIndexInfo>(), columns);
		if (index_change == PostgresIndexChange::NONE) {
			return;
		}
		auto &definition = changed[entry.name.GetIdentifierName()];
		if (index_change == PostgresIndexChange::CHANGED) {
			definition.info = std::move(info);
			definition.columns = std::move(columns);
			definition.keys = index.keys;
			definition.predicate = index.predicate;
			definition.covers_table = index.covers_table;
		}
	});
	for (auto &index : changed) {
		// the entry comes back when the transaction does not commit
		transaction.ReloadAtEnd(context, *this, index.first, /*removed=*/true);
	}
	RetainEntries([&](CatalogEntry &entry) { return changed.find(entry.name.GetIdentifierName()) == changed.end(); });
	for (auto &index : changed) {
		auto &definition = index.second;
		if (definition.info) {
			CreateIndexEntry(transaction, definition.info->Cast<CreateIndexInfo>(), new_table_name, definition.columns,
			                 definition.keys, definition.predicate, definition.covers_table);
		}
	}
}

optional_ptr<CatalogEntry> PostgresIndexSet::CreateIndexEntry(PostgresTransaction &transaction, CreateIndexInfo &info,
                                                              const string &table_name,
                                                              const vector<PostgresIndexColumn> &columns,
                                                              const vector<PostgresIndexKey> &keys,
                                                              const string &predicate, bool covers_table) {
	auto entry = make_shared_ptr<PostgresIndexEntry>(catalog, schema, info, table_name);
	entry->columns = columns;
	entry->keys = keys;
	entry->predicate = predicate;
	entry->covers_table = covers_table;
	return CreateEntry(transaction, std::move(entry));
}

void PostgresIndexSet::LoadEntries(ClientContext &context, PostgresTransaction &transaction) {
	loads_started++;
	// after a clear of the cache an index goes with a table or a column that Postgres no longer has
	auto &postgres_catalog = catalog.Cast<PostgresCatalog>();
	auto clears = postgres_catalog.CacheClears();
	bool cleared = clears != cache_clears;
	bool checks = cleared && !ReadsFromPostgres(context);
	// an older snapshot lacks the tables that are new, the load after the transaction checks again
	bool older = checks && transaction.ReloadAfterOlderRead(context, *this);
	vector<shared_ptr<CatalogEntry>> indexes;
	reference_set_t<CatalogEntry> gone;
	if (checks) {
		indexes = GetCachedEntries();
		auto kept = GetKeptEntries();
		indexes.insert(indexes.end(), kept.begin(), kept.end());
		set<string> table_names;
		for (auto &entry : indexes) {
			table_names.insert(entry->Cast<PostgresIndexEntry>().table_name);
		}
		vector<PostgresIndexedColumns> tables;
		AddIndexedTables(schema.name.GetIdentifierName(), table_names, tables);
		postgres_catalog.ReadIndexedColumns(context, tables);
		unordered_map<string, reference<PostgresIndexedColumns>> read_tables;
		for (auto &table : tables) {
			read_tables.emplace(table.table, table);
		}
		for (auto &entry : indexes) {
			auto &index = entry->Cast<PostgresIndexEntry>();
			auto &table = read_tables.at(index.table_name).get();
			auto names = GetDuckDBColumnNames(table.columns);
			bool stays = table.exists && index.column_ids.size() <= index.columns.size();
			for (idx_t i = 0; stays && i < index.column_ids.size(); i++) {
				auto column_id = index.column_ids[i];
				stays = column_id < names.size() && table.columns[column_id] == index.columns[i].name &&
				        names[column_id] == index.columns[i].definition_name;
			}
			// a column that the index only names has the name that Postgres has read, wherever it stands
			for (idx_t i = index.column_ids.size(); stays && i < index.columns.size(); i++) {
				stays =
				    std::find(table.columns.begin(), table.columns.end(), index.columns[i].name) != table.columns.end();
			}
			if (!stays) {
				gone.insert(*entry);
			}
		}
		if (!older) {
			cache_clears = clears;
		}
	}
	auto stays = [&](CatalogEntry &entry) {
		return gone.find(entry) == gone.end();
	};
	if (RestoreWithInformationSchema(context, transaction, stays, !older)) {
		return;
	}
	unordered_set<string> retained;
	unordered_map<string, PostgresChangedIndex> renamed;
	if (index_result && !reload) {
		// read together with the schemas
		auto indexes = ReadIndexes(index_result->GetResult(), index_result->start, index_result->end);
		CreateEntries(transaction, indexes, retained, renamed);
	} else if (ReadsFromPostgres(context)) {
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
		read_from_postgres = true;
		if (!current) {
			transaction.ReloadAtEnd(context, *this);
		} else {
			cache_clears = clears;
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
			// after a clear of the cache all indexes are as they were read
			if (cleared || read_index == read_indexes.end()) {
				return false;
			}
			auto &index = entry.Cast<PostgresIndexEntry>();
			auto &read = read_index->second.get();
			if (!index.keys.empty()) {
				if (read.table_name != index.table_name || read.constraint_type != index.index_constraint_type ||
				    read.index_type != index.index_type || read.keys != index.keys ||
				    read.predicate != index.predicate || read.covers_table != index.covers_table) {
					return false;
				}
			} else if (read.table_name != index.table_name) {
				renamed[index_name].info = index.GetInfo();
				renamed[index_name].columns = index.columns;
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
	unordered_map<string, PostgresChangedIndex> renamed;
	CreateEntries(transaction, indexes, retained, renamed);
}

void PostgresIndexSet::EntriesCleared() {
	index_result.reset();
}

void PostgresIndexSet::CreateEntries(PostgresTransaction &transaction, const vector<PostgresIndexRows> &indexes,
                                     const unordered_set<string> &retained,
                                     unordered_map<string, PostgresChangedIndex> &renamed) {
	for (auto &index : indexes) {
		if (retained.find(index.index_name) != retained.end()) {
			continue;
		}
		auto renamed_index = renamed.find(index.index_name);
		if (renamed_index != renamed.end()) {
			auto &definition = renamed_index->second;
			CreateIndexEntry(transaction, definition.info->Cast<CreateIndexInfo>(), index.table_name,
			                 definition.columns);
			continue;
		}
		CreateIndexInfo info;
		info.constraint_type = index.constraint_type;
		info.index_type = index.index_type;
		info.SetQualifiedName(
		    QualifiedName(info.GetQualifiedName().Catalog(), schema.name, info.GetQualifiedName().Name()));
		info.SetIndexName(Identifier(index.index_name));
		CreateIndexEntry(transaction, info, index.table_name, {}, index.keys, index.predicate, index.covers_table);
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

//! The name of a column as Postgres reads it in a definition, folded without quotes and cut
static string GetServerColumnName(const string &definition_name) {
	bool quoted = SQLIdentifier::ToString(definition_name) != definition_name;
	return PostgresUtils::CutIdentifier(quoted ? definition_name : StringUtil::Lower(definition_name));
}

bool PostgresIndexSet::ReadsTableRow(ClientContext &context, const string &table_name, const string &server_name) {
	if (server_name != PostgresUtils::CutIdentifier(table_name)) {
		return false;
	}
	// the cache can lack a column that another connection has added
	vector<PostgresIndexedColumns> tables;
	AddIndexedTables(schema.name.GetIdentifierName(), {table_name}, tables);
	catalog.Cast<PostgresCatalog>().ReadIndexedColumns(context, tables);
	auto &columns = tables[0].columns;
	return std::find(columns.begin(), columns.end(), server_name) == columns.end();
}

optional_ptr<CatalogEntry> PostgresIndexSet::CreateIndex(ClientContext &context, PostgresTransaction &transaction,
                                                         CreateIndexInfo &info, TableCatalogEntry &table) {
	transaction.ReloadAtEnd(context, *this, info.GetIndexName().GetIdentifierName());
	transaction.Query(context, PGGetCreateIndexSQL(info, table));
	vector<PostgresIndexColumn> columns;
	unordered_set<string> named;
	for (auto &column_id : info.column_ids) {
		PostgresIndexColumn column;
		column.name = table.Cast<PostgresTableEntry>().postgres_names[column_id];
		column.definition_name = table.GetColumn(LogicalIndex(column_id)).Name().GetIdentifierName();
		named.insert(column.definition_name);
		columns.push_back(std::move(column));
	}
	// the columns of an argument that a macro of DuckDB does not read
	for (auto &expression : info.parsed_expressions) {
		ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(
		    *expression, [&](const ColumnRefExpression &colref) {
			    auto &name = colref.ColumnNames().back().GetIdentifierName();
			    auto server_name = GetServerColumnName(name);
			    if (named.insert(name).second && !ReadsTableRow(context, table.name.GetIdentifierName(), server_name)) {
				    columns.push_back({std::move(server_name), name});
			    }
		    });
	}
	return CreateIndexEntry(transaction, info, table.name.GetIdentifierName(), columns);
}

} // namespace duckdb
