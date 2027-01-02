#include "storage/postgres_type_set.hpp"
#include "duckdb/main/client_context.hpp"

#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"

#include "postgres_utils.hpp"
#include "storage/postgres_catalog.hpp"
#include "storage/postgres_schema_entry.hpp"
#include "storage/postgres_type_entry.hpp"
#include "storage/postgres_transaction.hpp"

namespace duckdb {

struct PGTypeInfo {
	idx_t oid;
	idx_t typrelid;
	string name;
};

PostgresTypeSet::PostgresTypeSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> enum_result_p,
                                 unique_ptr<PostgresResultSlice> composite_type_result_p)
    : PostgresInSchemaSet(schema, !enum_result_p), enum_result(std::move(enum_result_p)),
      composite_type_result(std::move(composite_type_result_p)), reload(false), changed(false) {
}

string PostgresTypeSet::GetInitializeEnumsQuery(PostgresVersion version, const vector<string> &schemas) {
	if (version.major_v < 8 || (version.major_v == 8 && version.minor_v < 3)) {
		// pg_enum support has been present since v8.3 - https://www.postgresql.org/docs/8.3/catalog-pg-enum.html
		// for older postgres versions we don't support enums instead
		return R"(
SELECT 0 AS oid, 0 AS enumtypid, '' AS typname, '' AS enumlabel
LIMIT 0;
)";
	}
	string base_query = R"(
SELECT n.oid, enumtypid, typname, enumlabel
FROM pg_enum e
JOIN pg_type t ON e.enumtypid = t.oid
JOIN pg_namespace AS n ON (typnamespace=n.oid)
${CONDITION}
ORDER BY n.oid, enumtypid, enumsortorder;
)";
	string condition;
	if (schemas.size() > 0) {
		condition += "WHERE n.nspname IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

void PostgresTypeSet::CreateEnum(PostgresTransaction &transaction, PostgresResult &result, idx_t start_row,
                                 idx_t end_row) {
	PostgresType postgres_type;
	CreateTypeInfo info;
	postgres_type.oid = result.GetInt64(start_row, 1);
	info.SetTypeName(Identifier(result.GetString(start_row, 2)));
	// construct the enum
	idx_t enum_count = end_row - start_row;
	Vector duckdb_levels(LogicalType::VARCHAR, enum_count);
	for (idx_t enum_idx = 0; enum_idx < enum_count; enum_idx++) {
		duckdb_levels.SetValue(enum_idx, result.GetString(start_row + enum_idx, 3));
	}
	info.type = LogicalType::ENUM(duckdb_levels, enum_count).WithAlias(info.GetTypeName().GetIdentifierName());
	auto type_entry = make_shared_ptr<PostgresTypeEntry>(catalog, schema, info, postgres_type);
	CreateEntry(transaction, std::move(type_entry));
}

void PostgresTypeSet::InitializeEnums(PostgresTransaction &transaction, PostgresResultSlice &enums) {
	auto &result = enums.GetResult();
	idx_t start = enums.start;
	idx_t end = enums.end;
	idx_t current_oid = idx_t(-1);
	for (idx_t row = start; row < end; row++) {
		auto oid = result.GetInt64(row, 1);
		if (oid != current_oid) {
			if (row > start) {
				CreateEnum(transaction, result, start, row);
			}
			start = row;
			current_oid = oid;
		}
	}
	if (end > start) {
		CreateEnum(transaction, result, start, end);
	}
}

string PostgresTypeSet::GetInitializeCompositesQuery(const vector<string> &schemas) {
	string base_query = R"(
SELECT n.oid, t.typrelid AS id, t.typname as type, pg_attribute.attname, sub_type.typname,
       sub_type_ns.nspname AS sub_type_schema
FROM pg_type t
JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace
JOIN pg_class ON pg_class.oid = t.typrelid
JOIN pg_attribute ON attrelid=t.typrelid
JOIN pg_type sub_type ON (pg_attribute.atttypid=sub_type.oid)
JOIN pg_catalog.pg_namespace sub_type_ns ON sub_type_ns.oid = sub_type.typnamespace
WHERE pg_class.relkind IN ('c', 'r', 'v', 'm', 'f', 'p')
AND t.typtype='c'
AND pg_attribute.attnum > 0
AND NOT pg_attribute.attisdropped
${CONDITION}
ORDER BY n.oid, t.oid, attrelid, attnum;
)";
	string condition;
	if (schemas.size() > 0) {
		condition += "AND n.nspname IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

void PostgresTypeSet::CreateCompositeType(ClientContext &context, PostgresTransaction &transaction,
                                          PostgresResult &result, idx_t start_row, idx_t end_row) {
	PostgresType postgres_type;
	CreateTypeInfo info;
	postgres_type.oid = result.GetInt64(start_row, 1);
	info.SetTypeName(Identifier(result.GetString(start_row, 2)));

	child_list_t<LogicalType> child_types;
	auto type_config = PostgresTypeConfig::FromContext(context);
	for (idx_t row = start_row; row < end_row; row++) {
		auto type_name = result.GetString(row, 3);
		PostgresTypeData type_data;
		type_data.type_name = result.GetString(row, 4);
		type_data.type_schema = result.GetString(row, 5);
		PostgresType child_type;
		child_types.push_back(
		    make_pair(Identifier(type_name),
		              PostgresUtils::TypeToLogicalType(&context, &schema, type_config, type_data, child_type)));
		postgres_type.children.push_back(std::move(child_type));
	}
	info.type = LogicalType::STRUCT(std::move(child_types)).WithAlias(info.GetTypeName().GetIdentifierName());
	auto type_entry = make_shared_ptr<PostgresTypeEntry>(catalog, schema, info, postgres_type);
	CreateEntry(transaction, std::move(type_entry));
}

void PostgresTypeSet::InitializeCompositeTypes(ClientContext &context, PostgresTransaction &transaction,
                                               PostgresResultSlice &composite_types) {
	auto &result = composite_types.GetResult();
	idx_t start = composite_types.start;
	idx_t end = composite_types.end;
	idx_t current_oid = idx_t(-1);
	pending_composite_types.clear();
	for (idx_t row = start; row <= end; row++) {
		auto oid = row < end ? idx_t(result.GetInt64(row, 1)) : idx_t(-1);
		if (row < end && oid == current_oid) {
			continue;
		}
		if (row > start) {
			pending_composite_types[result.GetString(start, 2)] = make_pair(start, row);
		}
		start = row;
		current_oid = oid;
	}
	auto &load = catalog.Cast<PostgresCatalog>().GetTypeLoad();
	if (load.running) {
		// a type of the running load looks its fields up here, a type of this set can need that type in turn
		load.deferred.push_back(*this);
		return;
	}
	load.running = true;
	try {
		CreatePendingCompositeTypes(context, transaction);
		for (idx_t i = 0; i < load.deferred.size(); i++) {
			load.deferred[i].get().CreatePendingCompositeTypes(context, transaction);
		}
	} catch (...) {
		// the sets that are not complete still have their rows and are read again
		for (auto &type_set : load.deferred) {
			if (type_set.get().composite_type_result) {
				type_set.get().pending_composite_types.clear();
				type_set.get().changed = true;
			}
		}
		load = PostgresTypeLoad();
		throw;
	}
	load = PostgresTypeLoad();
}

void PostgresTypeSet::CreatePendingCompositeTypes(ClientContext &context, PostgresTransaction &transaction) {
	// in the order of the load
	vector<pair<idx_t, string>> names;
	for (auto &pending : pending_composite_types) {
		names.emplace_back(pending.second.first, pending.first);
	}
	std::sort(names.begin(), names.end());
	for (auto &name : names) {
		CreatePendingCompositeType(context, transaction, name.second);
	}
	composite_type_result.reset();
}

bool PostgresTypeSet::CreatePendingCompositeType(ClientContext &context, PostgresTransaction &transaction,
                                                 const string &name) {
	auto pending = pending_composite_types.find(name);
	if (pending == pending_composite_types.end()) {
		return false;
	}
	auto rows = pending->second;
	pending_composite_types.erase(pending);
	CreateCompositeType(context, transaction, composite_type_result->GetResult(), rows.first, rows.second);
	return true;
}

optional_ptr<CatalogEntry> PostgresTypeSet::FindType(ClientContext &context, PostgresTransaction &transaction,
                                                     const string &name, bool &found) {
	auto entry = GetEntry(context, transaction, name);
	// a type of that name in another case is not the type that a statement has changed or that the load creates
	found = entry && entry->name.GetIdentifierName() == name;
	if (!found && CreatePendingCompositeType(context, transaction, name)) {
		found = true;
		return GetEntry(context, transaction, name);
	}
	return entry;
}

optional_ptr<CatalogEntry> PostgresTypeSet::GetType(ClientContext &context, PostgresTransaction &transaction,
                                                    const string &name) {
	lock_guard<std::recursive_mutex> l(catalog.Cast<PostgresCatalog>().GetTypesLock());
	bool found;
	auto entry = FindType(context, transaction, name, found);
	if (found || !changed) {
		return entry;
	}
	changed = false;
	ClearEntries();
	return FindType(context, transaction, name, found);
}

void PostgresTypeSet::InvalidateTypes(const std::function<bool(CatalogEntry &)> &match) {
	lock_guard<std::recursive_mutex> l(catalog.Cast<PostgresCatalog>().GetTypesLock());
	InvalidateEntries(match);
	changed = true;
	reload = true;
}

void PostgresTypeSet::ScanTypes(ClientContext &context, PostgresTransaction &transaction,
                                const std::function<void(CatalogEntry &)> &callback) {
	lock_guard<std::recursive_mutex> l(catalog.Cast<PostgresCatalog>().GetTypesLock());
	if (changed) {
		changed = false;
		ClearEntries();
	}
	Scan(context, transaction, callback);
}

void PostgresTypeSet::LoadEntries(ClientContext &context, PostgresTransaction &transaction) {
	if (reload.exchange(false)) {
		enum_result.reset();
		composite_type_result.reset();
	}
	if (!enum_result || !composite_type_result) {
		if (PostgresUtils::UseInformationSchemaIntrospection(context)) {
			// this introspection reads no types
			return;
		}
		// a lookup of this load does not read the types again
		changed = false;
		vector<string> schemas {schema.name.GetIdentifierName()};
		auto version = catalog.Cast<PostgresCatalog>().GetPostgresVersion();
		auto query = GetInitializeEnumsQuery(version, schemas) + GetInitializeCompositesQuery(schemas);
		// on the connection of the load of the tables, a table and the types of its columns come from one catalog
		auto results = PostgresUtils::StalenessQueryEnabled(context) ? transaction.ExecuteCatalogQueries(context, query)
		                                                             : transaction.ExecuteQueries(context, query);
		if (results.size() != 2) {
			throw InternalException("PostgresTypeSet: expected two results for the queries that load types");
		}
		auto enum_count = results[0]->Count();
		enum_result = make_uniq<PostgresResultSlice>(std::move(results[0]), 0, enum_count);
		auto composite_type_count = results[1]->Count();
		composite_type_result = make_uniq<PostgresResultSlice>(std::move(results[1]), 0, composite_type_count);
	}
	InitializeEnums(transaction, *enum_result);
	enum_result.reset();
	InitializeCompositeTypes(context, transaction, *composite_type_result);
}

string GetCreateTypeSQL(CreateTypeInfo &info) {
	string sql = "CREATE TYPE ";
	sql += PostgresUtils::WriteIdentifier(info.GetTypeName().GetIdentifierName());
	sql += " AS ";
	switch (info.type.id()) {
	case LogicalTypeId::ENUM: {
		sql += "ENUM(";
		auto enum_size = EnumType::GetSize(info.type);
		for (idx_t i = 0; i < enum_size; i++) {
			if (i > 0) {
				sql += ", ";
			}
			auto enum_value = EnumType::GetString(info.type, i).GetString();
			sql += PostgresUtils::WriteLiteral(enum_value);
		}
		sql += ")";
		break;
	}
	case LogicalTypeId::STRUCT: {
		auto child_count = StructType::GetChildCount(info.type);
		sql += "(";
		for (idx_t c = 0; c < child_count; c++) {
			if (c > 0) {
				sql += ", ";
			}
			sql += PostgresUtils::WriteIdentifier(StructType::GetChildName(info.type, c).GetIdentifierName());
			sql += " ";
			sql += PostgresUtils::TypeToString(StructType::GetChildType(info.type, c));
		}
		sql += ")";
		break;
	}
	default:
		throw BinderException("Unsupported type for CREATE TYPE in Postgres");
	}
	return sql;
}

optional_ptr<CatalogEntry> PostgresTypeSet::CreateType(ClientContext &context, PostgresTransaction &transaction,
                                                       CreateTypeInfo &info) {
	auto &conn = transaction.GetConnection(context);

	auto create_sql = GetCreateTypeSQL(info);
	conn.Execute(context, create_sql);
	info.type = info.type.WithAlias(info.GetTypeName().GetIdentifierName());
	auto pg_type = PostgresUtils::CreateEmptyPostgresType(info.type);
	auto type_entry = make_shared_ptr<PostgresTypeEntry>(catalog, schema, info, pg_type);
	return CreateEntry(transaction, std::move(type_entry));
}

} // namespace duckdb
