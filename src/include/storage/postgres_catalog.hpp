//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/postgres_catalog.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "dbconnector/attached.hpp"
#include "dbconnector/connect.hpp"

#include <memory>
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include <mutex>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "postgres_aws.hpp"
#include "postgres_connection.hpp"
#include "storage/postgres_capabilities.hpp"
#include "storage/postgres_schema_set.hpp"
#include "storage/postgres_connection_pool.hpp"
#include "storage/postgres_secret_storage.hpp"

namespace duckdb {
class PostgresCatalog;
class PostgresSchemaEntry;
struct PostgresCacheInvalidation;
struct PostgresDescendants;
struct PostgresIndexedColumns;

class PostgresCatalog : public Catalog {
public:
	explicit PostgresCatalog(ClientContext &ctx, AttachedDatabase &db_p, string attach_path, AccessMode access_mode,
	                         vector<string> schemas_to_load, PostgresIsolationLevel isolation_level,
	                         const string &secret_name, SecretStorageTable secret_storage_table_p,
	                         PostgresTextProtocolMode text_protocol_mode, string connect_display = string());
	~PostgresCatalog();

	string attach_path;
	AccessMode access_mode;
	PostgresIsolationLevel isolation_level;
	PostgresTextProtocolMode text_protocol_mode;

public:
	void Initialize(bool load_builtin) override;
	string GetCatalogType() override {
		return "postgres";
	}
	optional<Identifier> GetDefaultSchema() const override {
		return default_schema.empty() ? Identifier("public") : default_schema;
	}

	string GetConnectionString();

	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) override;

	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &schema_lookup,
	                                              OnEntryNotFound if_not_found) override;

	PhysicalOperator &PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner, LogicalCreateTable &op,
	                                    PhysicalOperator &plan) override;
	PhysicalOperator &PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
	                             optional_ptr<PhysicalOperator> plan) override;
	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
	                             PhysicalOperator &plan) override;
	PhysicalOperator &PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
	                             PhysicalOperator &plan) override;
	PhysicalOperator &PlanMergeInto(ClientContext &context, PhysicalPlanGenerator &planner, LogicalMergeInto &op,
	                                PhysicalOperator &plan) override;

	unique_ptr<LogicalOperator> BindCreateIndex(Binder &binder, CreateStatement &stmt, TableCatalogEntry &table,
	                                            unique_ptr<LogicalOperator> plan) override;

	DatabaseSize GetDatabaseSize(ClientContext &context) override;

	//! Whether the database default collation orders strings byte-wise, like DuckDB
	bool HasBinaryCollation() const {
		return capabilities.GetInfo().binary_collation;
	}
	PostgresVersion GetPostgresVersion() const {
		return version;
	}
	//! What can be written in the SQL of Postgres with the same semantics, also if the remote pushdown is disabled
	PostgresCapabilities GetCapabilities(ClientContext &context, PostgresConnection &connection);
	//! Whether the database is attached with all of its schemas, or with a list of schemas that has this one
	bool IncludesSchema(const string &name) const {
		return schemas.IncludesSchema(name);
	}

	//! How scans of this database read their results, given the query mode of the scan and the value of the
	//! pg_use_text_protocol setting. This is the single place where that decision is made for an attached
	//! database, so every scan path (table scans, postgres_query/CONNECT, ...) agrees.
	PostgresReadProtocol GetReadProtocol(PostgresQueryMode query_mode, bool use_text_protocol_setting) const;
	//! Whether writes to this database use plain INSERT statements with text values instead of the binary
	//! COPY FROM protocol
	bool UseTextProtocol(PostgresQueryMode query_mode, bool use_text_protocol_setting) const;

	//! Label all postgres scans in the sub-tree as requiring materialization
	//! This is used for e.g. insert queries that have both (1) a scan from a postgres table, and (2) a sink into one
	static void MaterializePostgresScans(PhysicalOperator &op);
	static bool IsPostgresScan(const string &name);
	//! Whether the sub-tree initializes scans of this database again while it runs - a recursive CTE initializes the
	//! scans of every iteration, on its own thread, so they can use the connection of the transaction at any time
	bool ReinitializesPostgresScans(const PhysicalOperator &op) const;

	//! Whether or not this is an in-memory Postgres database
	bool InMemory() override;
	string GetDBPath() override;

	bool Supports(RemoteCapability capability) const override {
		if (!remote_pushdown_enabled) {
			return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::CONNECT;
		}
		return capabilities.Supports(capability);
	}
	bool SupportsPushdown(const ParsedExpression &expression) override;
	bool SupportsPushdown(const TableRef &ref) override;
	bool SupportsPushdown(const QueryNode &node) override;
	bool SupportsPushdown(const SQLStatement &statement) override;
	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override;
	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<SQLStatement> statement) override;
	unique_ptr<TableRef> RemoteExecute(ClientContext &context, const string &sql) override;
	string GetConnectDisplay() override;

	//! Returns the ID of the pinned connection that runs the statements the client issues while CONNECT-ed to this
	//! database, pinning a connection first if there is none yet. All the statements of the CONNECT session run on
	//! this connection, so that the transactions the client issues (BEGIN / COMMIT / ROLLBACK) and the Postgres
	//! session state span them
	uint64_t GetConnectSessionConnection(ClientContext &context);

	PostgresConnectionPool &GetConnectionPool() {
		return *connection_pool;
	}

	shared_ptr<PostgresConnectionPool> GetConnectionPoolPtr() {
		return connection_pool;
	}

	static dbconnector::attached::AttachedCatalog Lookup(ClientContext &ctx, const Identifier &name);

	void ClearCache(ClientContext &context);
	//! Whether the scans of the tables check that the types of the columns are still the ones in the catalog
	bool CheckColumnTypes(ClientContext &context) const;
	//! The number of times that the cache was cleared
	idx_t CacheClears() const;
	//! Reads whether Postgres has the tables, and their columns
	void ReadIndexedColumns(ClientContext &context, vector<PostgresIndexedColumns> &tables);
	//! The start and the end of a transaction's read of the list of schemas with an older snapshot
	void OlderSchemaReadStarted();
	void OlderSchemaReadEnded();
	//! See PostgresSchemaSet::ChangesStarted
	void SchemaChangesStarted();
	void SchemaChangesEnded();
	//! The schema with exactly the name that Postgres has given for a column type. A list of schemas without it is
	//! read again, with or without the staleness check
	optional_ptr<SchemaCatalogEntry> GetTypeSchema(ClientContext &context, const string &schema_name);
	//! The schemas that a transaction has dropped or created and committed, see PostgresSchemaSet::ChangesCommitted
	void SchemaChangesCommitted(const changed_entries_t &changed);
	//! The schemas that a transaction has dropped or created and not committed, see PostgresSchemaSet::UndoChanges
	void UndoSchemaChanges(PostgresTransaction &transaction, const changed_entries_t &changed,
	                       const vector<shared_ptr<CatalogEntry>> &created, idx_t clears);
	//! Loads the tables, types and indexes of all schemas again, after a statement with CASCADE
	void InvalidateDependents(ClientContext &context);
	//! The same for the cached schemas without a query, after a statement that has failed in Postgres
	void InvalidateCachedDependents(ClientContext &context);
	//! The tables with cached indexes in all schemas as Postgres has them, read before a statement that drops or
	//! renames. Partitions and children follow their table, a CASCADE reaches columns of other tables. Without the
	//! information schema only a statement that changes columns needs them, for the definitions of the indexes
	vector<PostgresIndexedColumns> GetIndexedColumns(ClientContext &context, bool changes_columns = false);
	void IndexedColumnsChanged(ClientContext &context, const vector<PostgresIndexedColumns> &columns_before,
	                           bool renamed);
	//! Reads the indexes of the descendants of a table again after a column of the table is renamed
	void ReloadIndexesOfChildren(ClientContext &context, const string &schema_name, const string &table_name);
	//! The partitions and children of a cached table, read before a statement drops it
	PostgresDescendants GetDescendants(ClientContext &context, const string &schema_name, const string &table_name);
	//! Takes the tables that Postgres has dropped with their parent out of the cache
	void InvalidateDescendants(ClientContext &context, const PostgresDescendants &descendants);
	//! Notes what the cache needs from before the statement of an invalidation runs
	void PrepareInvalidation(ClientContext &context, PostgresCacheInvalidation &invalidation);
	void InvalidateEntry(ClientContext &context, const PostgresCacheInvalidation &invalidation);
	void InvalidateCacheEntry(ClientContext &context, const PostgresCacheInvalidation &invalidation);

	//! Staleness checks: the snapshot of the server that a check has read outside of a transaction, with
	//! PostgresStalenessCheck::checked_at of that check. Only the latest one is kept
	void SetStalenessSnapshot(idx_t checked_at, const string &snapshot);
	//! The snapshot that was read after the statement with this query number has started, if any
	bool GetStalenessSnapshot(idx_t query_number, string &snapshot, idx_t &checked_at);

	//! Whether or not this catalog should search a specific type with the standard priority
	CatalogLookupBehavior CatalogTypeLookupRule(CatalogType type) const override {
		switch (type) {
		case CatalogType::INDEX_ENTRY:
		case CatalogType::TABLE_ENTRY:
		case CatalogType::TYPE_ENTRY:
		case CatalogType::VIEW_ENTRY:
			return CatalogLookupBehavior::STANDARD;
		default:
			// unsupported type (e.g. scalar functions, aggregates, ...)
			return CatalogLookupBehavior::NEVER_LOOKUP;
		}
	}

private:
	void DropSchema(ClientContext &context, DropInfo &info) override;

	void RegisterSecretStorage();
	void InitializeRemotePushdown(ClientContext &context, PostgresConnection &connection);
	//! Reads the properties of the server, sets the time zone of the session if it is not NULL
	PostgresPushdownInfo ReadPushdownInfo(ClientContext &context, PostgresConnection &connection,
	                                      optional_ptr<string> time_zone);
	//! Statements to run before a pushed down query (e.g. aligning the session time zone with DuckDB's)
	vector<string> GetRemotePushdownPreliminaryQueries(ClientContext &context, bool requires_time_zone);
	//! The schemas as a list, a load of one of their sets must not run inside a scan of the schemas
	vector<reference<PostgresSchemaEntry>> GetSchemaEntries(ClientContext &context);
	//! The cached schema of this name, the transaction keeps it until its end
	optional_ptr<PostgresSchemaEntry> GetCachedSchema(ClientContext &context, const string &schema_name);

	static unique_ptr<SecretEntry> GetSecretEntry(ClientContext &ctx, const std::string &secret_name);
	static string CreateConnectionString(optional_ptr<SecretEntry> secret_entry, const string &attach_path);

private:
	PostgresVersion version;
	PostgresCapabilities capabilities;
	bool remote_pushdown_enabled = false;
	//! Whether table scans can be parallelized with ctid ranges (pg_use_ctid_scan, the protocol and the version at
	//! attach time) - otherwise plain table scans are pushed down as well
	bool parallel_scans_supported = false;
	//! The Postgres session time zone at attach time
	string remote_time_zone;
	PostgresSchemaSet schemas;
	shared_ptr<PostgresConnectionPool> connection_pool;
	Identifier default_schema;
	SecretStorageTable secret_storage_table;
	//! Overrides what the shell prompt displays for this catalog - see GetConnectDisplay
	string connect_display;
	//! The CONNECT sessions of the clients
	std::shared_ptr<dbconnector::connect::ConnectSessions<PostgresConnection>> connect_sessions;

	//! See SetStalenessSnapshot
	mutex staleness_snapshot_lock;
	string staleness_snapshot;
	idx_t staleness_snapshot_checked_at = 0;

	PostgresAwsRdsTokenConfig rds_token_config;
	std::mutex rds_token_mutex;
	std::string rds_token;
	std::chrono::steady_clock::time_point rds_token_last_refreshed;
	std::string connection_string;
};

} // namespace duckdb
