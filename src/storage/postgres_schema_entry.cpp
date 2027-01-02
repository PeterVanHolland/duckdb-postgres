#include "storage/postgres_schema_entry.hpp"
#include "postgres_sql_writer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "storage/postgres_catalog.hpp"
#include "storage/postgres_index_entry.hpp"
#include "storage/postgres_table_entry.hpp"
#include "storage/postgres_transaction.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/constraints/list.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {

PostgresSchemaEntry::PostgresSchemaEntry(Catalog &catalog, CreateSchemaInfo &info)
    : SchemaCatalogEntry(catalog, info), tables(*this), indexes(*this), types(*this) {
}

PostgresSchemaEntry::PostgresSchemaEntry(Catalog &catalog, CreateSchemaInfo &info,
                                         unique_ptr<PostgresResultSlice> tables, unique_ptr<PostgresResultSlice> enums,
                                         unique_ptr<PostgresResultSlice> composite_types,
                                         unique_ptr<PostgresResultSlice> indexes)
    : SchemaCatalogEntry(catalog, info), tables(*this, std::move(tables)), indexes(*this, std::move(indexes)),
      types(*this, std::move(enums), std::move(composite_types)) {
}

bool PostgresSchemaEntry::SchemaIsInternal(const string &name) {
	if (name == "information_schema" || StringUtil::StartsWith(name, "pg_")) {
		return true;
	}
	return false;
}

void PostgresSchemaEntry::ReloadReplacedContents() {
	// types before tables, the column types are current then
	types.ReloadAsCleared();
	indexes.ReloadAtNextUse();
	tables.ReloadAtNextUse();
}

void PostgresSchemaEntry::ReloadContents(ClientContext &context) {
	vector<reference<PostgresInSchemaSet>> sets {tables, types, indexes};
	for (auto &set : sets) {
		set.get().ReloadAtNextUse(context);
	}
}

PostgresTransaction &GetPostgresTransaction(CatalogTransaction transaction) {
	if (!transaction.transaction) {
		throw InternalException("No transaction!?");
	}
	return transaction.transaction->Cast<PostgresTransaction>();
}

void PostgresSchemaEntry::TryDropEntry(ClientContext &context, CatalogType catalog_type, const string &entry_name) {
	DropInfo info;
	info.type = catalog_type;
	info.SetQualifiedName(Identifier(), name, Identifier(entry_name));
	info.cascade = false;
	info.if_not_found = OnEntryNotFound::RETURN_NULL;
	// a CREATE statement replaces the entry of its own name only
	DropWithIndexes(context, info, entry_name);
}

void PostgresSchemaEntry::DropWithIndexes(ClientContext &context, DropInfo &info, const string &entry_name) {
	auto &postgres_catalog = ParentCatalog().Cast<PostgresCatalog>();
	bool drops_table = info.type == CatalogType::TABLE_ENTRY;
	PostgresDescendants descendants;
	if (drops_table) {
		descendants = postgres_catalog.GetDescendants(context, name.GetIdentifierName(), entry_name);
	}
	InvalidateDependentEntries(context, info.type, entry_name);
	vector<PostgresIndexedColumns> columns_before;
	if (drops_table || info.cascade) {
		// a CASCADE can drop columns
		columns_before = postgres_catalog.GetIndexedColumns(context, info.cascade);
	}
	auto &transaction = PostgresTransaction::Get(context, catalog);
	auto dropped = GetCatalogSet(info.type).DropEntry(context, transaction, info);
	if (info.type == CatalogType::INDEX_ENTRY) {
		transaction.NoteRemoved(indexes, entry_name, std::move(dropped));
	} else if (info.type == CatalogType::TYPE_ENTRY) {
		transaction.NoteRemoved(types, entry_name, std::move(dropped));
	}
	if (drops_table) {
		indexes.TableChanged(context, entry_name);
	}
	postgres_catalog.IndexedColumnsChanged(context, columns_before, false);
	postgres_catalog.InvalidateDescendants(context, descendants);
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateTable(CatalogTransaction transaction,
                                                            BoundCreateTableInfo &info) {
	auto &postgres_transaction = GetPostgresTransaction(transaction);
	auto &base_info = info.Base();
	string table_name = base_info.GetTableName().GetIdentifierName();
	if (base_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		// CREATE OR REPLACE - drop any existing entries first (if any)
		TryDropEntry(transaction.GetContext(), CatalogType::TABLE_ENTRY, table_name);
	}
	return tables.CreateTable(transaction.GetContext(), postgres_transaction, info);
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateFunction(CatalogTransaction transaction,
                                                               CreateFunctionInfo &info) {
	throw BinderException("Postgres databases do not support creating functions");
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
                                                            TableCatalogEntry &table) {
	auto &postgres_transaction = GetPostgresTransaction(transaction);
	postgres_transaction.NoteCatalogChange();
	auto result = indexes.CreateIndex(transaction.GetContext(), postgres_transaction, info, table);
	// Postgres has created an index on every partition of a partitioned table: the indexes are loaded again
	InvalidateDependentEntries(transaction.GetContext(), CatalogType::INDEX_ENTRY,
	                           info.GetIndexName().GetIdentifierName());
	return result;
}

string PGGetCreateViewSQL(PostgresSchemaEntry &schema, CreateViewInfo &info) {
	string sql;
	sql = "CREATE VIEW ";
	sql += PostgresUtils::QuotePostgresIdentifier(schema.name.GetIdentifierName()) + ".";
	sql += PostgresUtils::QuotePostgresIdentifier(info.GetViewName().GetIdentifierName());
	sql += " ";
	if (!info.aliases.empty()) {
		sql += "(";
		for (idx_t i = 0; i < info.aliases.size(); i++) {
			if (i > 0) {
				sql += ", ";
			}
			auto &alias = info.aliases[i];
			sql += PostgresUtils::QuotePostgresIdentifier(alias.GetIdentifierName());
		}
		sql += ") ";
	}
	sql += "AS ";
	sql += info.query->ToString();
	return sql;
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateView(CatalogTransaction transaction, CreateViewInfo &info) {
	if (info.sql.empty()) {
		throw BinderException("Cannot create view in Postgres that originated from an empty SQL statement");
	}
	if (info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT ||
	    info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		auto current_entry = GetEntry(transaction, CatalogType::VIEW_ENTRY, info.GetViewName());
		if (current_entry) {
			if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
				return current_entry;
			}
			// CREATE OR REPLACE - drop any existing entries first (if any)
			TryDropEntry(transaction.GetContext(), CatalogType::VIEW_ENTRY, info.GetViewName().GetIdentifierName());
		}
	}
	auto &postgres_transaction = GetPostgresTransaction(transaction);
	postgres_transaction.Query(transaction.GetContext(), PGGetCreateViewSQL(*this, info));
	return tables.ReloadEntry(transaction.GetContext(), postgres_transaction, info.GetViewName().GetIdentifierName());
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateType(CatalogTransaction transaction, CreateTypeInfo &info) {
	auto &postgres_transaction = GetPostgresTransaction(transaction);
	NoteChange(transaction.GetContext(), postgres_transaction, CatalogType::TYPE_ENTRY,
	           info.GetTypeName().GetIdentifierName());
	auto type_name = info.GetTypeName();
	if (info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		// CREATE OR REPLACE - drop any existing entries first (if any)
		TryDropEntry(transaction.GetContext(), CatalogType::TYPE_ENTRY, info.GetTypeName().GetIdentifierName());
	}
	return types.CreateType(transaction.GetContext(), postgres_transaction, info);
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateSequence(CatalogTransaction transaction,
                                                               CreateSequenceInfo &info) {
	throw BinderException("Postgres databases do not support creating sequences");
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateTableFunction(CatalogTransaction transaction,
                                                                    CreateTableFunctionInfo &info) {
	throw BinderException("Postgres databases do not support creating table functions");
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreateCopyFunction(CatalogTransaction transaction,
                                                                   CreateCopyFunctionInfo &info) {
	throw BinderException("Postgres databases do not support creating copy functions");
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::CreatePragmaFunction(CatalogTransaction transaction,
                                                                     CreatePragmaFunctionInfo &info) {
	throw BinderException("Postgres databases do not support creating pragma functions");
}

void PostgresSchemaEntry::Alter(CatalogTransaction transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_TABLE) {
		throw BinderException("Only altering tables is supported for now");
	}
	auto &postgres_transaction = GetPostgresTransaction(transaction);
	auto &alter = info.Cast<AlterTableInfo>();
	auto &context = transaction.GetContext();
	auto alter_type = alter.alter_table_type;
	bool renames_column = alter_type == AlterTableType::RENAME_COLUMN;
	bool changes_columns = alter_type == AlterTableType::REMOVE_COLUMN || renames_column;
	string table_name, new_name;
	vector<PostgresIndexedColumns> columns_before;
	auto &postgres_catalog = ParentCatalog().Cast<PostgresCatalog>();
	if (alter_type == AlterTableType::RENAME_TABLE || changes_columns) {
		auto table =
		    tables.GetEntry(context, postgres_transaction, alter.GetQualifiedName().Name().GetIdentifierName());
		table_name = table ? table->name.GetIdentifierName() : string();
	}
	if (alter_type == AlterTableType::RENAME_TABLE) {
		new_name = alter.Cast<RenameTableInfo>().new_table_name.GetIdentifierName();
	} else if (changes_columns) {
		columns_before = postgres_catalog.GetIndexedColumns(context, /*changes_columns=*/true);
	}
	tables.AlterTable(context, postgres_transaction, alter);
	if (changes_columns) {
		indexes.ReloadFromPostgres(context);
		postgres_catalog.IndexedColumnsChanged(context, columns_before, renames_column);
		postgres_catalog.ReloadIndexesOfChildren(context, name.GetIdentifierName(), table_name);
	} else {
		indexes.TableChanged(context, table_name, new_name);
	}
}

bool CatalogTypeIsSupported(CatalogType type) {
	switch (type) {
	case CatalogType::INDEX_ENTRY:
	case CatalogType::TABLE_ENTRY:
	case CatalogType::TYPE_ENTRY:
	case CatalogType::VIEW_ENTRY:
		return true;
	default:
		return false;
	}
}

void PostgresSchemaEntry::Scan(ClientContext &context, CatalogType type,
                               const std::function<void(CatalogEntry &)> &callback) {
	if (!CatalogTypeIsSupported(type)) {
		return;
	}
	auto &postgres_transaction = PostgresTransaction::Get(context, catalog);
	GetCatalogSet(type).Scan(context, postgres_transaction, callback);
}
void PostgresSchemaEntry::Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) {
	throw NotImplementedException("Scan without context not supported");
}

void PostgresSchemaEntry::DropEntry(ClientContext &context, DropInfo &info) {
	// the statement finds its entry without regard to case, Postgres needs the name of the entry
	auto entry_name = GetEntryName(context, info.type, info.GetQualifiedName().Name().GetIdentifierName());
	info.SetQualifiedName(QualifiedName(info.GetQualifiedName().Catalog(), name, Identifier(entry_name)));
	auto &transaction = PostgresTransaction::Get(context, catalog);
	NoteChange(context, transaction, info.type, entry_name);
	if (info.type == CatalogType::TABLE_ENTRY && TableHasChildren(entry_name)) {
		transaction.NoteDroppedParent(context);
	}
	DropWithIndexes(context, info, entry_name);
	if (info.cascade) {
		ParentCatalog().Cast<PostgresCatalog>().InvalidateDependents(context);
	}
}

string PostgresSchemaEntry::GetEntryName(ClientContext &context, CatalogType type, const string &name) {
	if (!CatalogTypeIsSupported(type)) {
		return name;
	}
	return GetCatalogSet(type).GetEntryName(context, PostgresTransaction::Get(context, catalog), name);
}

optional_ptr<CatalogEntry> PostgresSchemaEntry::LookupEntry(CatalogTransaction transaction,
                                                            const EntryLookupInfo &lookup_info) {
	auto catalog_type = lookup_info.GetCatalogType();
	if (!CatalogTypeIsSupported(catalog_type)) {
		return nullptr;
	}
	auto &postgres_transaction = GetPostgresTransaction(transaction);
	return GetCatalogSet(catalog_type)
	    .GetEntry(transaction.GetContext(), postgres_transaction, lookup_info.GetEntryName());
}

void PostgresSchemaEntry::InvalidateEntry(ClientContext &context, CatalogType type, const string &name, bool dropped) {
	NoteChange(context, PostgresTransaction::Get(context, catalog), type, name, /*removed=*/true);
	GetCatalogSet(type).InvalidateEntry(name, dropped);
}

void PostgresSchemaEntry::NoteChange(ClientContext &context, PostgresTransaction &transaction, CatalogType type,
                                     const string &name, bool removed) {
	if (type == CatalogType::INDEX_ENTRY) {
		transaction.ReloadAtEnd(context, indexes, name, removed);
	} else if (type == CatalogType::TYPE_ENTRY) {
		transaction.ReloadAtEnd(context, types, name, removed);
	}
}

void PostgresSchemaEntry::InvalidateDroppedTables(ClientContext &context, const unordered_set<string> &table_names) {
	for (auto &table_name : table_names) {
		InvalidateEntry(context, CatalogType::TABLE_ENTRY, table_name, /*dropped=*/true);
	}
	// the tables are read again, also after a rollback and when another transaction loads them before the commit
	tables.ReloadAtNextUse(context);
	indexes.ReloadAtNextUse(context);
}

void PostgresSchemaEntry::InvalidateTables() {
	tables.ClearEntries();
}

bool PostgresSchemaEntry::HasUnreadEntries(ClientContext &context) {
	vector<reference<PostgresInSchemaSet>> sets {types, indexes};
	for (auto &set : sets) {
		// a rollback brings back what a transaction has dropped
		bool restores = set.get().HasChangers() || set.get().HasKeptEntries();
		if (!set.get().ReadsFromPostgres(context) && (restores || set.get().HasCachedEntries())) {
			return true;
		}
	}
	return false;
}

void PostgresSchemaEntry::ClearReadEntries() {
	tables.ClearEntries();
	types.ReloadAtNextUse();
	indexes.ReloadAtNextUse();
}

void PostgresSchemaEntry::InvalidateDependents(ClientContext &context) {
	vector<reference<PostgresInSchemaSet>> sets {tables, types, indexes};
	for (auto &set : sets) {
		// a set without entries has nothing that Postgres can have dropped
		if (!set.get().IsEmpty()) {
			set.get().ReloadAtNextUse(context);
		}
	}
}

void PostgresSchemaEntry::GetIndexedTables(ClientContext &context, vector<PostgresIndexedColumns> &result) {
	indexes.GetIndexedTables(context, result);
}

void PostgresSchemaEntry::IndexedColumnsChanged(ClientContext &context, const PostgresIndexedColumns &before,
                                                const PostgresIndexedColumns &after, bool renamed) {
	if (after.exists) {
		indexes.ColumnsChanged(context, before.table, before.columns, after.columns, renamed);
	} else {
		indexes.TableChanged(context, before.table);
	}
}

void PostgresSchemaEntry::ReloadIndexes(ClientContext &context, const PostgresCacheInvalidation &invalidation) {
	if (invalidation.drops_columns || invalidation.renames_column) {
		indexes.ReloadFromPostgres(context);
		// Postgres changes the column in the children of the table as well
		auto &postgres_catalog = ParentCatalog().Cast<PostgresCatalog>();
		postgres_catalog.ReloadIndexesOfChildren(context, name.GetIdentifierName(), invalidation.name);
	} else {
		indexes.TableChanged(context, invalidation.name, invalidation.renamed_to);
	}
}

void PostgresSchemaEntry::ReloadIndexes(ClientContext &context) {
	indexes.ReloadFromPostgres(context);
}

shared_ptr<CatalogEntry> PostgresSchemaEntry::GetCachedTable(const string &table_name) {
	auto table = tables.GetCachedEntry(table_name);
	if (!table || table->name.GetIdentifierName() != table_name) {
		// the name can find a table that differs in case
		return nullptr;
	}
	return table;
}

bool PostgresSchemaEntry::TableHasChildren(const string &table_name) {
	auto table = tables.GetCachedEntry(table_name);
	return table && table->type == CatalogType::TABLE_ENTRY && table->Cast<PostgresTableEntry>().has_children;
}

void PostgresSchemaEntry::InvalidateDependentEntries(ClientContext &context, CatalogType type, const string &name) {
	if (PostgresUtils::UseInformationSchemaIntrospection(context)) {
		// information_schema does not tell which tables have partitions, and the indexes are not read from it
		return;
	}
	switch (type) {
	case CatalogType::TABLE_ENTRY:
		if (!tables.GetCachedEntry(name)) {
			// a new table
			break;
		}
		if (TableHasChildren(name)) {
			// a rollback brings the partitions back, another transaction can load them before the commit
			PostgresTransaction::Get(context, catalog).ReloadAtEnd(context, tables);
			// the partitions (inheritance children) are dropped with the table
			tables.ClearEntries();
		}
		// the indexes of the table (and of its partitions) are dropped with it
		indexes.ReloadAtNextUse(context);
		break;
	case CatalogType::INDEX_ENTRY: {
		auto index = indexes.GetCachedEntry(name);
		if (!index) {
			break;
		}
		const auto &table_name = index->Cast<PostgresIndexEntry>().table_name;
		// a table that is not cached under its name can have partitions
		if (!GetCachedTable(table_name) || TableHasChildren(table_name)) {
			// the index of a partitioned table: the partitions have indexes that are created and dropped with it
			indexes.ReloadAtNextUse(context);
			// a partition of another schema has its index in the set of that schema
			auto &postgres_catalog = ParentCatalog().Cast<PostgresCatalog>();
			postgres_catalog.ReloadIndexesOfChildren(context, this->name.GetIdentifierName(), table_name);
		}
		break;
	}
	default:
		break;
	}
}

PostgresCatalogSet &PostgresSchemaEntry::GetCatalogSet(CatalogType type) {
	switch (type) {
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
		return tables;
	case CatalogType::INDEX_ENTRY:
		return indexes;
	case CatalogType::TYPE_ENTRY:
		return types;
	default:
		throw InternalException("Type not supported for GetCatalogSet");
	}
}

void PostgresSchemaEntry::ShareDroppedNames(const PostgresSchemaDroppedNames &names) {
	tables.ShareDroppedNames(names.tables);
	indexes.ShareDroppedNames(names.indexes);
	types.ShareDroppedNames(names.types);
}

} // namespace duckdb
