//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_table_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "storage/postgres_catalog_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "storage/postgres_table_entry.hpp"

namespace duckdb {
struct CreateTableInfo;
class PostgresConnection;
class PostgresResult;
class PostgresSchemaEntry;

//! The CREATE TABLE statement for a (bound) table definition
string GetPostgresCreateTable(CreateTableInfo &info);

class PostgresTableSet : public PostgresInSchemaSet {
public:
	explicit PostgresTableSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> tables = nullptr);

public:
	optional_ptr<CatalogEntry> CreateTable(ClientContext &context, PostgresTransaction &transaction,
	                                       BoundCreateTableInfo &info);

	static unique_ptr<PostgresTableInfo> GetTableInfo(ClientContext &context, PostgresTransaction &transaction,
	                                                  PostgresSchemaEntry &schema, const string &table_name);
	static unique_ptr<PostgresTableInfo> GetTableInfo(ClientContext &context, PostgresConnection &connection,
	                                                  const string &schema_name, const string &table_name);
	optional_ptr<CatalogEntry> ReloadEntry(ClientContext &context, PostgresTransaction &transaction,
	                                       const string &table_name) override;

	void AlterTable(ClientContext &context, PostgresTransaction &transaction, AlterTableInfo &info);
	//! A table was altered, the tables with a struct column are read again
	void InvalidateCompositeHolders();

	static string GetInitializeQuery(PostgresVersion version, const string &schema, const string &table = string());
	static string GetInitializeQuery(PostgresVersion version, const vector<string> &schemas,
	                                 const string &table = string());
	static string GetInitializeQueryInformationSchema(const string &schema = string(), const string &table = string());
	static string GetInitializeQueryInformationSchema(const vector<string> &schemas, const string &table = string());
	//! Query that returns the snapshot of the server (it changes when a transaction that has written something
	//! completes), empty if the staleness check of the tables cannot use it
	static string GetSnapshotQuery(ClientContext &context, PostgresVersion version);

protected:
	void LoadEntries(ClientContext &context, PostgresTransaction &transaction) override;
	bool SupportReload() const override {
		return true;
	}
	PostgresStalenessMode StalenessMode(ClientContext &context) const override;
	string GetStalenessQuery(ClientContext &context, const string &table_name) const override;
	string GetSnapshotQuery(ClientContext &context) const override;
	void VerifyPreloadedEntries(const PostgresStalenessCheck &check) override;
	void VerifyLoadedEntries(PostgresStalenessCheck &check) override;
	void VerifyCheckedEntry(const string &table_name, const PostgresStalenessCheck &check) override;

	void AlterTable(ClientContext &context, PostgresTransaction &transaction, RenameTableInfo &info);
	void AlterTable(ClientContext &context, PostgresTransaction &transaction, RenameColumnInfo &info);
	void AlterTable(ClientContext &context, PostgresTransaction &transaction, AddColumnInfo &info);
	void AlterTable(ClientContext &context, PostgresTransaction &transaction, RemoveColumnInfo &info);

	static void AddColumn(optional_ptr<ClientContext> context, optional_ptr<PostgresSchemaEntry> schema,
	                      const PostgresTypeConfig &type_config, PostgresResult &result, idx_t row,
	                      PostgresTableInfo &table_info);
	static void AddConstraint(PostgresResult &result, idx_t row, PostgresTableInfo &table_info);
	static void AddColumnOrConstraint(optional_ptr<ClientContext> context, optional_ptr<PostgresSchemaEntry> schema,
	                                  const PostgresTypeConfig &type_config, PostgresResult &result, idx_t row,
	                                  PostgresTableInfo &table_info);

	void CreateEntries(ClientContext &context, PostgresTransaction &transaction, PostgresResult &result, idx_t start,
	                   idx_t end);
	//! Runs the query that loads tables (GetInitializeQuery)
	unique_ptr<PostgresResult> RunLoadQuery(ClientContext &context, PostgresTransaction &transaction,
	                                        const string &query);
	//! The table that the result of GetInitializeQuery describes, nullptr if the result is empty
	static unique_ptr<PostgresTableInfo> GetTableInfo(ClientContext &context, PostgresSchemaEntry &schema,
	                                                  const string &table_name, PostgresResult &result);

private:
	string GetAlterTablePrefix(ClientContext &context, PostgresTransaction &transaction, const string &name);
	string GetAlterTablePrefix(const string &name, optional_ptr<CatalogEntry> entry);
	string GetAlterTableColumnName(const string &name, optional_ptr<CatalogEntry> entry);

	//! Whether the marker of a table covers the types of its columns for this session
	bool ComparesColumnTypes(ClientContext &context) const;
	//! Stores the part of the marker of a table that covers the types of its columns and adds the revisions of
	//! these types to type_rows, by OID
	void SetColumnTypeMarker(const string &table_name, const PostgresStalenessCheck &check,
	                         unordered_map<string, string> &type_rows);
	//! Reads the types again when these revisions are not the ones of the cached types. Until the returned lock is
	//! released nobody else reads types, so that the columns are created with the types that were compared.
	//! verified: whether they are the compared ones (not for a transaction that reads an older catalog)
	unique_lock<std::recursive_mutex> VerifyColumnTypes(ClientContext &context, PostgresTransaction &transaction,
	                                                    unordered_map<string, string> &type_rows, bool &verified);
	//! Whether the cached types still have the revisions after the columns were created: a lookup can have read
	//! the types of a schema meanwhile
	bool ColumnTypesStayVerified(ClientContext &context, unordered_map<string, string> &type_rows, bool verified);
	//! The markers of tables whose columns have types that are not verified are not kept as they were read, and
	//! not with the snapshot of the server: the next check loads the tables again
	void SetColumnTypesUnverified(PostgresStalenessCheck &check);

protected:
	//! Follows the rows of the table in its revision marker
	static constexpr const char COLUMN_TYPE_MARKER_SEPARATOR = '|';

	unique_ptr<PostgresResultSlice> table_result;
	//! The part of the revision marker for the types of the columns, by table
	unordered_map<string, string> column_type_markers;
	//! The tables for which a check has searched for such types and found none: their check does not search
	unordered_set<string> tables_without_column_types;
	//! The tables that were loaded with types that are not verified: no check of the set reads the snapshot of the
	//! server, with which it could be accepted without a comparison of the markers
	unordered_set<string> tables_with_unverified_types;
	//! Guards the three, a check reads them without the lock of the load
	mutable mutex column_type_lock;
	//! The revisions of the types of the columns of the tables that are loaded next, by OID
	unordered_map<string, string> column_type_rows;
	//! Whether the tables that were just loaded have types that are not verified
	bool column_types_unverified = false;
	//! Whether the result of the schema load is older than a change of the types of its columns
	atomic<bool> reload;
};

} // namespace duckdb
