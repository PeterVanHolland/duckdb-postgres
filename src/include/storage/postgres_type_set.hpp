//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_type_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "storage/postgres_catalog_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "storage/postgres_type_entry.hpp"

namespace duckdb {
struct CreateTableInfo;
class PostgresResult;
class PostgresSchemaEntry;
struct PGTypeInfo;

class PostgresTypeSet;

//! The load of the type sets of a catalog, guarded by the lock of its types
struct PostgresTypeLoad {
	//! Whether a type set is creating its composite types
	bool running = false;
	//! The type sets that were read meanwhile, the running load creates their composite types
	vector<reference<PostgresTypeSet>> deferred;
};

//! The revision of an enum or composite type, as it was read together with the types of its schema
struct PostgresTypeRows {
	string schema;
	string revision;
};

class PostgresTypeSet : public PostgresInSchemaSet {
public:
	explicit PostgresTypeSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> enum_result = nullptr,
	                         unique_ptr<PostgresResultSlice> composite_type_result = nullptr);

public:
	optional_ptr<CatalogEntry> CreateType(ClientContext &context, PostgresTransaction &transaction,
	                                      CreateTypeInfo &info);
	//! GetEntry and Scan that read the types again when a statement has changed them
	optional_ptr<CatalogEntry> GetType(ClientContext &context, PostgresTransaction &transaction, const string &name);
	void ScanTypes(ClientContext &context, PostgresTransaction &transaction,
	               const std::function<void(CatalogEntry &)> &callback);
	//! A statement has changed the types that match in Postgres
	void InvalidateTypes(const std::function<bool(CatalogEntry &)> &match);
	//! The types are created again from these results, which were read for every schema at once
	void SetResults(unique_ptr<PostgresResultSlice> enum_result, unique_ptr<PostgresResultSlice> composite_type_result);

	static string GetInitializeEnumsQuery(PostgresVersion version, const vector<string> &schemas);
	static string GetInitializeCompositesQuery(const vector<string> &schemas);
	//! Whether the staleness check of a table covers the enum and composite types of its columns. reads_types: only
	//! for a session that reads these types, which a session with the information schema does not
	static bool ChecksColumnTypes(ClientContext &context, PostgresVersion version, bool reads_types = true);
	//! Stands in a marker for the revision of a type outside of the attached schemas, which is read as VARCHAR
	static constexpr const char *OUTSIDE_TYPE_ROWS = "-";
	//! SQL for the revision of the fields and labels of a row of pg_type, a part of the revision marker of a table
	static string GetTypeRows();
	//! SQL for the revision of what gives the type its name: its own row and the row of its schema
	static string GetTypeNameRows();
	//! Reads the schema, the oid and both revisions of every enum and composite type, empty without that check
	static string GetTypeRowsQuery(ClientContext &context, PostgresVersion version, const vector<string> &schemas);

protected:
	bool HasInternalDependencies() const override {
		// composite types can refer to other types
		return true;
	}
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;

	void CreateEnum(PostgresTransaction &transaction, PostgresResult &result, idx_t start_row, idx_t end_row);
	void CreateCompositeType(ClientContext &context, PostgresTransaction &transaction, PostgresResult &result,
	                         idx_t start_row, idx_t end_row);

	void InitializeEnums(PostgresTransaction &transaction, PostgresResultSlice &enums);
	void InitializeCompositeTypes(ClientContext &context, PostgresTransaction &transaction,
	                              PostgresResultSlice &composite_types);
	//! GetEntry that creates a composite type before its turn, found is whether the entry has exactly that name
	optional_ptr<CatalogEntry> FindType(ClientContext &context, PostgresTransaction &transaction, const string &name,
	                                    bool &found);
	bool CreatePendingCompositeType(ClientContext &context, PostgresTransaction &transaction, const string &name);
	void CreatePendingCompositeTypes(ClientContext &context, PostgresTransaction &transaction);

protected:
	unique_ptr<PostgresResultSlice> enum_result;
	unique_ptr<PostgresResultSlice> composite_type_result;
	//! Whether the results of the schema load are older than a change of the types
	atomic<bool> reload;
	//! Whether a statement has changed the types since they were read
	atomic<bool> changed;
	//! The rows of the composite types that are read and not created yet, by the name of the type
	unordered_map<string, pair<idx_t, idx_t>> pending_composite_types;
};

} // namespace duckdb
