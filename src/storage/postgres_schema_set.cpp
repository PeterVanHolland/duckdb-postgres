#include "storage/postgres_schema_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/database_manager.hpp"

#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/common/shared_ptr.hpp"

#include "postgres_utils.hpp"
#include "storage/postgres_index_set.hpp"
#include "storage/postgres_table_set.hpp"
#include "storage/postgres_type_set.hpp"
#include "storage/postgres_transaction.hpp"
#include "storage/postgres_table_set.hpp"
#include "storage/postgres_catalog.hpp"

namespace duckdb {

PostgresSchemaSet::PostgresSchemaSet(Catalog &catalog, vector<string> schemas_to_load_p)
    : PostgresCatalogSet(catalog, false), schemas_to_load(std::move(schemas_to_load_p)) {
}

vector<unique_ptr<PostgresResultSlice>> SliceResult(PostgresResult &schemas, unique_ptr<PostgresResult> to_slice_ptr) {
	auto shared_result = shared_ptr<PostgresResult>(to_slice_ptr.release());
	auto &to_slice = *shared_result;

	vector<unique_ptr<PostgresResultSlice>> result;
	idx_t current_offset = 0;
	for (idx_t schema_idx = 0; schema_idx < schemas.Count(); schema_idx++) {
		auto oid = schemas.GetInt64(schema_idx, 0);
		idx_t start = current_offset;
		for (; current_offset < to_slice.Count(); current_offset++) {
			auto current_oid = to_slice.GetInt64(current_offset, 0);
			if (current_oid != oid) {
				break;
			}
		}
		result.push_back(make_uniq<PostgresResultSlice>(shared_result, start, current_offset));
	}
	return result;
}

// Variant of SliceResult
// uses field name instead of an integer oid.
// Used by the information_schema introspection path where namespace oids are'nt available.
static vector<unique_ptr<PostgresResultSlice>> SliceResultByName(PostgresResult &schemas,
                                                                 unique_ptr<PostgresResult> to_slice_ptr) {
	auto shared_result = shared_ptr<PostgresResult>(to_slice_ptr.release());
	auto &to_slice = *shared_result;

	vector<unique_ptr<PostgresResultSlice>> result;
	idx_t current_offset = 0;
	for (idx_t schema_idx = 0; schema_idx < schemas.Count(); schema_idx++) {
		auto name = schemas.GetString(schema_idx, 0);
		idx_t start = current_offset;
		for (; current_offset < to_slice.Count(); current_offset++) {
			if (to_slice.GetString(current_offset, 0) != name) {
				break;
			}
		}
		result.push_back(make_uniq<PostgresResultSlice>(shared_result, start, current_offset));
	}
	return result;
}

string PostgresSchemaSet::GetInitializeQuery(const vector<string> &schemas) {
	string base_query = R"(
SELECT oid, nspname
FROM pg_namespace
${CONDITION}
ORDER BY oid;
)";
	string condition;
	if (schemas.size() > 0) {
		condition += "WHERE pg_namespace.nspname IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

string PostgresSchemaSet::GetInitializeQueryInformationSchema(const vector<string> &schemas) {
	string base_query = R"(
SELECT schema_name
FROM information_schema.schemata
WHERE schema_name NOT IN ('information_schema', 'pg_catalog', 'pg_toast')
${CONDITION}
ORDER BY schema_name;
)";
	string condition;
	if (schemas.size() > 0) {
		condition += "AND schema_name IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

bool PostgresSchemaSet::GetOnlyCase(ClientContext &context, PostgresTransaction &transaction, const string &schema_name,
                                    string &only_name) {
	bool information_schema = PostgresUtils::UseInformationSchemaIntrospection(context);
	// also the schemas that are not loaded, a schema that was created through the attachment is one of them
	vector<string> all_schemas;
	auto result = transaction.Query(context, information_schema ? GetInitializeQueryInformationSchema(all_schemas)
	                                                            : GetInitializeQuery(all_schemas));
	return GetOnlyCaseInResult(*result, information_schema ? 0 : 1, schema_name, only_name);
}

bool PostgresSchemaSet::Exists(ClientContext &context, PostgresTransaction &transaction, const string &schema_name) {
	vector<string> schemas {schema_name};
	bool information_schema = PostgresUtils::UseInformationSchemaIntrospection(context);
	auto query = information_schema ? GetInitializeQueryInformationSchema(schemas) : GetInitializeQuery(schemas);
	return transaction.Query(context, query)->Count() > 0;
}

void PostgresSchemaSet::NoteFoundSchema(CatalogEntry &schema) {
	const auto &name = schema.name.GetIdentifierName();
	SetNotLoaded([&]() {
		auto cached = GetCachedEntry(name);
		// another transaction can have put its own schema under the name since
		if (cached.get() == &schema) {
			older_entries[name] = std::move(cached);
		}
	});
}

void PostgresSchemaSet::ReloadList(ClientContext &context, PostgresTransaction &transaction, bool always) {
	auto query_number = PostgresTransaction::GetActiveQuery(context);
	// a read with a current snapshot counts for the statements before it, an older one for its own statement
	LoadEntriesAgain(context, transaction, [&]() {
		return always ||
		       (list_read_before <= query_number && transaction.ReconciledAt(*this, string()) <= query_number);
	});
}

bool PostgresSchemaSet::Loads(const string &schema_name) const {
	return schemas_to_load.empty() ||
	       std::find(schemas_to_load.begin(), schemas_to_load.end(), schema_name) != schemas_to_load.end();
}

bool PostgresSchemaSet::ReloadStaleList(ClientContext &context, PostgresTransaction &transaction) {
	if (!PostgresUtils::StalenessQueryEnabled(context)) {
		return false;
	}
	ReloadList(context, transaction);
	return true;
}

bool PostgresSchemaSet::ChangesEndedBefore(ClientContext &context) {
	auto query_number = PostgresTransaction::GetActiveQuery(context);
	return query_number != MAXIMUM_QUERY_ID && changers == 0 && changed_at <= query_number;
}

void PostgresSchemaSet::NoteChange() {
	auto next_query = DatabaseManager::Get(catalog.GetDatabase()).ActiveQueryNumber();
	idx_t noted = changed_at;
	// two transactions can end at the same time, the number only goes up
	while (noted < next_query && !changed_at.compare_exchange_weak(noted, next_query)) {
	}
}

bool PostgresSchemaSet::LoadEntriesInformationSchema(ClientContext &context, PostgresTransaction &transaction) {
	string schema_query = GetInitializeQueryInformationSchema(schemas_to_load);
	string tables_query = PostgresTableSet::GetInitializeQueryInformationSchema(schemas_to_load);
	// Reading enums, composite types and indexes differs across DBs that emulate PG
	// choice to either return those empty or have vendor specific queries for each.
	// empty for now
	string enum_types_query = "SELECT NULL, NULL, NULL, NULL LIMIT 0;\n";
	string composite_types_query = "SELECT NULL, NULL, NULL, NULL, NULL LIMIT 0;\n";
	string index_query = "SELECT NULL, NULL, NULL LIMIT 0;\n";

	auto full_query = schema_query + tables_query + enum_types_query + composite_types_query + index_query;

	// read before the query, a transaction that changes a schema can end while it runs
	bool changing = changers > 0;
	bool current;
	// the information schema shows what the role of the connection may see
	auto results = transaction.QueryCatalog(context, full_query, current, false);
	if (!current) {
		transaction.ReloadSchemasAtEnd();
	}
	auto result = std::move(results[0]);
	results.erase(results.begin());
	auto rows = result->Count();

	auto tables = SliceResultByName(*result, std::move(results[0]));
	auto enums = SliceResultByName(*result, std::move(results[1]));
	auto composite_types = SliceResultByName(*result, std::move(results[2]));
	auto indexes = SliceResultByName(*result, std::move(results[3]));
	if (!kept_entries.empty()) {
		// a kept schema that Postgres no longer has goes with the ones of an older snapshot
		older_entries.insert(kept_entries.begin(), kept_entries.end());
		unordered_set<string> names;
		for (idx_t row = 0; row < rows; row++) {
			names.insert(result->GetString(row, 0));
		}
		if (current && older_readers == 0) {
			RetainOlderEntries(names, true, changing);
		}
	}
	for (idx_t row = 0; row < rows; row++) {
		auto schema_name = result->GetString(row, 0);
		auto kept = kept_entries.empty() ? nullptr : GetCachedEntry(schema_name);
		if (kept && kept->name.GetIdentifierName() == schema_name) {
			// it stays with its types and indexes and reads its tables itself
			continue;
		}
		CreateSchemaInfo info;
		info.SetSchema(Identifier(schema_name));
		info.internal = PostgresSchemaEntry::SchemaIsInternal(schema_name);
		auto schema = make_shared_ptr<PostgresSchemaEntry>(catalog, info, std::move(tables[row]), std::move(enums[row]),
		                                                   std::move(composite_types[row]), std::move(indexes[row]));
		if (!current) {
			// the older snapshot of the transaction still has what was dropped since, and not what is new
			schema->ReloadContents(context);
		}
		NoteListedSchema(transaction, std::move(schema), !current || changing);
	}
	return current;
}

void PostgresSchemaSet::NoteListedSchema(PostgresTransaction &transaction, shared_ptr<CatalogEntry> schema,
                                         bool older) {
	auto name = schema->name.GetIdentifierName();
	bool own = transaction.HasCreatedSchema(name);
	if (older && !own) {
		older_entries[name] = schema;
	}
	auto entry = CreateEntry(transaction, std::move(schema));
	if (own) {
		transaction.NoteCreatedSchema(*entry);
	}
}

void PostgresSchemaSet::AddListedSchema(ClientContext &context, PostgresTransaction &transaction, const string &name,
                                        bool older) {
	CreateSchemaInfo info;
	info.SetSchema(Identifier(name));
	info.internal = PostgresSchemaEntry::SchemaIsInternal(name);
	auto schema = make_shared_ptr<PostgresSchemaEntry>(catalog, info);
	// the tables are read when the schema is used
	schema->ReloadContents(context);
	NoteListedSchema(transaction, std::move(schema), older);
}

void PostgresSchemaSet::ChangesStarted() {
	changers++;
	NoteChange();
}

void PostgresSchemaSet::ChangesEnded() {
	// noted before the count goes down, a load reads the count first
	NoteChange();
	changers--;
	SetNotLoaded();
}

void PostgresSchemaSet::OlderReadStarted() {
	older_readers++;
}

void PostgresSchemaSet::OlderReadEnded() {
	older_readers--;
	SetNotLoaded();
}

void PostgresSchemaSet::ChangesCommitted(const changed_entries_t &changed) {
	vector<shared_ptr<CatalogEntry>> older;
	// after a load that has read the schemas before the commit
	SetNotLoaded([&]() {
		for (auto &entry : changed) {
			auto noted = older_entries.find(entry.first);
			auto schema = noted == older_entries.end() ? nullptr : noted->second.lock();
			if (schema) {
				older.push_back(std::move(schema));
			}
		}
	});
	// without the load lock, a load of the tables can wait for the list of schemas
	for (auto &schema : older) {
		schema->Cast<PostgresSchemaEntry>().ReloadReplacedContents();
	}
}

void PostgresSchemaSet::UndoChanges(PostgresTransaction &transaction, const changed_entries_t &changed,
                                    const vector<shared_ptr<CatalogEntry>> &created, idx_t clears) {
	lock_guard<mutex> l(undo_lock);
	// the entries from before are older than a clear of the cache
	UndoEntries(transaction, Clears() == clears ? changed : changed_entries_t(), created);
}

void PostgresSchemaSet::ClearSchemas(ClientContext &context) {
	vector<shared_ptr<CatalogEntry>> kept;
	reference_set_t<CatalogEntry> stay;
	for (auto &schema : GetCachedEntries()) {
		if (schema->Cast<PostgresSchemaEntry>().HasUnreadEntries(context)) {
			stay.insert(*schema);
			kept.push_back(std::move(schema));
		}
	}
	ClearEntriesExcept(stay);
	// the sets reload after the clear is counted, a load before that would not check the indexes
	for (auto &schema : kept) {
		schema->Cast<PostgresSchemaEntry>().ClearReadEntries();
	}
}

void PostgresSchemaSet::EntriesCleared() {
	list_loaded = false;
	list_read_before = 0;
	older_entries.clear();
	kept_entries.clear();
}

void PostgresSchemaSet::EntryStays(const shared_ptr<CatalogEntry> &entry) {
	kept_entries[entry->name.GetIdentifierName()] = entry;
}

void PostgresSchemaSet::LoadEntries(ClientContext &context, PostgresTransaction &transaction) {
	bool information_schema = PostgresUtils::UseInformationSchemaIntrospection(context);
	if (!kept_entries.empty() && !information_schema) {
		// a connection that reads the types and indexes loads the schemas that a clear has left with them
		RetainEntries([&](CatalogEntry &entry) {
			auto kept = kept_entries.find(entry.name.GetIdentifierName());
			return kept == kept_entries.end() || kept->second.lock().get() != &entry;
		});
	}
	bool current;
	if (list_loaded) {
		current = ReloadEntries(context, transaction);
	} else if (information_schema) {
		current = LoadEntriesInformationSchema(context, transaction);
	} else {
		current = LoadSchemas(context, transaction, schemas_to_load);
	}
	kept_entries.clear();
	list_loaded = true;
	auto query_number = PostgresTransaction::GetActiveQuery(context);
	if (query_number == MAXIMUM_QUERY_ID) {
		return;
	}
	if (current) {
		// the snapshot of the read is not older than the statement
		list_read_before = MaxValue<idx_t>(list_read_before, query_number + 1);
	} else {
		// the snapshot of the transaction has the same list for the rest of the statement
		transaction.SetReconciled(*this, string(), string(), query_number + 1);
	}
}

bool PostgresSchemaSet::LoadsLostEntry(ClientContext &context, PostgresTransaction &transaction, string &name) {
	if (!PostgresUtils::UseInformationSchemaIntrospection(context)) {
		return PostgresCatalogSet::LoadsLostEntry(context, transaction, name);
	}
	// the information schema has no row versions, the transaction has noted the schemas that it has created
	if (transaction.HasCreatedSchema(name)) {
		return true;
	}
	string only_name;
	if (!transaction.HasCreatedSchema(name, true) || !GetOnlyCase(context, transaction, name, only_name) ||
	    !transaction.HasCreatedSchema(only_name)) {
		return false;
	}
	name = only_name;
	return true;
}

void PostgresSchemaSet::LoadEntry(ClientContext &context, PostgresTransaction &transaction, const string &name) {
	if (PostgresUtils::UseInformationSchemaIntrospection(context)) {
		if (Exists(context, transaction, name)) {
			AddListedSchema(context, transaction, name, true);
		}
		return;
	}
	// only a schema of the transaction, without a type or table of another transaction
	auto own = transaction.Query(
	    context, "SELECT 1 FROM pg_namespace WHERE nspname = " + PostgresUtils::WriteLiteral(name) + " AND " +
	                 PostgresTransaction::OwnRowCondition("pg_namespace") +
	                 " AND NOT EXISTS (SELECT 1 FROM pg_type WHERE typnamespace = pg_namespace.oid AND NOT " +
	                 PostgresTransaction::OwnRowCondition("pg_type") + ")");
	if (own->Count() == 0) {
		return;
	}
	LoadSchemas(context, transaction, {name});
	// the list of schemas is read again after the transaction
	older_entries[name] = GetCachedEntry(name);
	transaction.ReloadSchemasAtEnd();
}

void PostgresSchemaSet::RetainOlderEntries(const unordered_set<string> &names, bool information_schema, bool changing) {
	RetainEntries([&](CatalogEntry &entry) {
		const auto &name = entry.name.GetIdentifierName();
		auto older = older_entries.find(name);
		if (older == older_entries.end() || older->second.lock().get() != &entry) {
			// not from an older snapshot, a transaction may not have committed its schema yet
			return true;
		}
		// the information schema does not list the schemas of the system
		return (information_schema && entry.internal) || names.find(name) != names.end();
	});
	if (!changing) {
		older_entries.clear();
	}
}

bool PostgresSchemaSet::ReloadEntries(ClientContext &context, PostgresTransaction &transaction) {
	bool information_schema = PostgresUtils::UseInformationSchemaIntrospection(context);
	// with the schemas of an older view that the attachment does not load
	auto listed = schemas_to_load;
	for (auto &older : older_entries) {
		if (!Loads(older.first)) {
			listed.push_back(older.first);
		}
	}
	auto query = information_schema ? GetInitializeQueryInformationSchema(listed) : GetInitializeQuery(listed);
	bool changing = changers > 0;
	bool current;
	// the information schema shows what the role of the connection may see
	auto results = transaction.QueryCatalog(context, query, current, !information_schema);
	auto &result = *results[0];
	unordered_set<string> names;
	for (idx_t row = 0; row < result.Count(); row++) {
		names.insert(result.GetString(row, information_schema ? 0 : 1));
	}
	// a transaction that has not ended can have read a schema of its own with its older snapshot
	if (current && older_readers == 0) {
		RetainOlderEntries(names, information_schema, changing);
	} else if (!current) {
		transaction.ReloadSchemasAtEnd();
	}
	// with the staleness check another connection can have created a dropped schema again, a current snapshot
	// has it once the transactions that have dropped it have ended
	bool reads_dropped = current && PostgresUtils::StalenessQueryEnabled(context) && ChangesEndedBefore(context);
	vector<string> missing;
	for (auto &name : names) {
		// the name of a schema that is not cached can find one in another case
		auto entry = GetCachedEntry(name);
		bool cached = entry && entry->name.GetIdentifierName() == name;
		// a schema that a statement has dropped stays out, its transaction may not have committed yet
		bool dropped = IsDropped(name) && !reads_dropped;
		if (!cached && !dropped) {
			missing.push_back(name);
		}
	}
	if (missing.empty()) {
		return current;
	}
	if (!information_schema) {
		// without a free connection in the pool the schemas are read with the snapshot of the transaction
		return LoadSchemas(context, transaction, missing) && current;
	}
	for (auto &name : missing) {
		AddListedSchema(context, transaction, name, !current || changing);
	}
	return current;
}

bool PostgresSchemaSet::LoadSchemas(ClientContext &context, PostgresTransaction &transaction,
                                    const vector<string> &schemas) {
	auto &pg_catalog = catalog.Cast<PostgresCatalog>();
	auto pg_version = pg_catalog.GetPostgresVersion();
	string schema_query = PostgresSchemaSet::GetInitializeQuery(schemas);
	string tables_query = PostgresTableSet::GetInitializeQuery(pg_version, schemas);
	string enum_types_query = PostgresTypeSet::GetInitializeEnumsQuery(pg_version, schemas);
	string composite_types_query = PostgresTypeSet::GetInitializeCompositesQuery(schemas);
	string index_query = PostgresIndexSet::GetInitializeQuery(schemas);

	// when the tables are checked for changes that are made in Postgres: the snapshot at which they are read here.
	// Each schema turns its tables into catalog entries later, when it is used the first time
	string snapshot_query = PostgresTableSet::GetSnapshotQuery(context, pg_version);

	auto full_query =
	    snapshot_query + schema_query + tables_query + enum_types_query + composite_types_query + index_query;

	bool changing = changers > 0;
	bool current;
	auto results = transaction.QueryCatalog(context, full_query, current, true, true);
	if (!current) {
		transaction.ReloadSchemasAtEnd();
	}
	string snapshot;
	if (!snapshot_query.empty()) {
		snapshot = results[0]->GetString(0, 0);
		results.erase(results.begin());
	}
	auto result = std::move(results[0]);
	results.erase(results.begin());
	auto rows = result->Count();

	auto tables = SliceResult(*result, std::move(results[0]));
	for (auto &slice : tables) {
		slice->snapshot = snapshot;
	}
	auto enums = SliceResult(*result, std::move(results[1]));
	auto composite_types = SliceResult(*result, std::move(results[2]));
	auto indexes = SliceResult(*result, std::move(results[3]));
	for (idx_t row = 0; row < rows; row++) {
		auto oid = result->GetInt64(row, 0);
		auto schema_name = result->GetString(row, 1);
		CreateSchemaInfo info;
		info.SetQualifiedName(
		    QualifiedName(info.GetQualifiedName().Catalog(), Identifier(schema_name), info.GetQualifiedName().Name()));
		info.internal = PostgresSchemaEntry::SchemaIsInternal(schema_name);
		auto schema = make_shared_ptr<PostgresSchemaEntry>(catalog, info, std::move(tables[row]), std::move(enums[row]),
		                                                   std::move(composite_types[row]), std::move(indexes[row]));
		if (!current) {
			// the older snapshot of the transaction still has what was dropped since, and not what is new
			schema->ReloadContents(context);
		}
		NoteListedSchema(transaction, std::move(schema), !current || changing);
	}
	return current;
}

optional_ptr<CatalogEntry> PostgresSchemaSet::CreateEntry(PostgresTransaction &transaction,
                                                          shared_ptr<CatalogEntry> entry) {
	{
		lock_guard<mutex> l(dropped_names_lock);
		entry->Cast<PostgresSchemaEntry>().ShareDroppedNames(dropped_names[entry->name.GetIdentifierName()]);
	}
	return PostgresCatalogSet::CreateEntry(transaction, std::move(entry));
}

optional_ptr<CatalogEntry> PostgresSchemaSet::CreateSchema(ClientContext &context, PostgresTransaction &transaction,
                                                           CreateSchemaInfo &info) {
	string create_sql = "CREATE SCHEMA ";
	if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		create_sql += " IF NOT EXISTS";
	}
	create_sql += PostgresUtils::WriteIdentifier(info.GetQualifiedName().Schema().GetIdentifierName());
	transaction.Query(context, create_sql);
	auto info_copy = info.Copy();
	info_copy->internal =
	    PostgresSchemaEntry::SchemaIsInternal(info_copy->GetQualifiedName().Schema().GetIdentifierName());
	auto schema_entry = make_shared_ptr<PostgresSchemaEntry>(catalog, info_copy->Cast<CreateSchemaInfo>());
	return CreateEntry(transaction, std::move(schema_entry));
}

} // namespace duckdb
