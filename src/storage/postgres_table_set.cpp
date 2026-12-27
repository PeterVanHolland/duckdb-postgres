#include "duckdb/common/type_visitor.hpp"
#include "storage/postgres_table_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"

#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/catalog/dependency_list.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/constraints/list.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/common/string_util.hpp"

#include "postgres_conversion.hpp"
#include "postgres_utils.hpp"
#include "storage/postgres_catalog.hpp"
#include "storage/postgres_transaction.hpp"
#include "storage/postgres_schema_entry.hpp"

namespace duckdb {

PostgresTableSet::PostgresTableSet(PostgresSchemaEntry &schema, unique_ptr<PostgresResultSlice> table_result_p)
    : PostgresInSchemaSet(schema, !table_result_p), table_result(std::move(table_result_p)), reload(false) {
}

string PostgresTableSet::GetInitializeQuery(PostgresVersion version, const string &schema, const string &table) {
	vector<string> vec;
	vec.push_back(schema);
	return GetInitializeQuery(version, vec, table);
}

//! Expression returning 'g' for generated columns, 'd' for columns that have a default value (including SERIAL and
//! identity columns), and NULL otherwise
static string GetColumnDefaultExpression(PostgresVersion version) {
	string result = "CASE";
	if (version >= PostgresVersion(12, 0)) {
		result += " WHEN pg_attribute.attgenerated <> '' THEN 'g'";
	}
	if (version >= PostgresVersion(10, 0)) {
		result += " WHEN pg_attribute.attidentity <> '' THEN 'd'";
	}
	result += " WHEN pg_attribute.atthasdef THEN 'd' END";
	return result;
}

//! Redshift late-binding views (CREATE VIEW ... WITH NO SCHEMA BINDING) have no pg_attribute entries (relnatts = 0),
//! their columns are only exposed through pg_get_late_binding_view_cols(). The column type is returned formatted
//! (e.g. "numeric(10,2)" or "character varying(100)"), so it is split into the type name and the type modifier here.
static string GetRedshiftLateBindingViewQuery() {
	return R"(
UNION ALL
SELECT pg_namespace.oid AS namespace_id, relname, relpages, lbv.col_name AS attname,
    CASE WHEN lbv.paren > 0 THEN RTRIM(SUBSTRING(lbv.col_type, 1, lbv.paren - 1)) ELSE lbv.col_type END AS type_name,
    CASE
        WHEN lbv.paren = 0 THEN -1
        WHEN lbv.col_type LIKE 'numeric(%' OR lbv.col_type LIKE 'decimal(%'
            THEN SPLIT_PART(lbv.type_args, ',', 1)::INTEGER * 65536
                + COALESCE(NULLIF(TRIM(SPLIT_PART(lbv.type_args, ',', 2)), ''), '0')::INTEGER + 4
        WHEN lbv.col_type LIKE 'character varying(%' OR lbv.col_type LIKE 'character(%'
            THEN lbv.type_args::INTEGER + 4
        ELSE -1
    END AS type_modifier,
    0 AS ndim, lbv.col_num AS attnum, false AS notnull, NULL constraint_id,
    NULL constraint_type, NULL constraint_key, NULL AS type_schema,
    NULL AS column_comment,
    tbl_desc.description AS table_comment,
    NULL AS column_default, false AS has_children, NULL AS type_oid
FROM (
    SELECT view_schema, view_name, col_name, col_type, col_num, STRPOS(col_type, '(') AS paren,
        CASE WHEN STRPOS(col_type, '(') > 0
            THEN SUBSTRING(col_type, STRPOS(col_type, '(') + 1, STRPOS(col_type, ')') - STRPOS(col_type, '(') - 1)
        END AS type_args
    FROM pg_get_late_binding_view_cols()
        cols(view_schema NAME, view_name NAME, col_name NAME, col_type VARCHAR, col_num INTEGER)
) lbv
JOIN pg_namespace ON pg_namespace.nspname = lbv.view_schema
JOIN pg_class ON pg_class.relnamespace = pg_namespace.oid AND pg_class.relname = lbv.view_name
LEFT JOIN pg_description tbl_desc ON tbl_desc.objoid=pg_class.oid AND tbl_desc.objsubid=0
WHERE relkind = 'v' ${CONDITION})";
}

string PostgresTableSet::GetInitializeQuery(PostgresVersion version, const vector<string> &schemas,
                                            const string &table) {
	string base_query = R"(
SELECT pg_namespace.oid AS namespace_id, relname, relpages, attname,
    pg_type.typname type_name, atttypmod type_modifier, pg_attribute.attndims ndim,
    attnum, pg_attribute.attnotnull AS notnull, NULL constraint_id,
    NULL constraint_type, NULL constraint_key, type_ns.nspname AS type_schema,
    col_desc.description AS column_comment,
    tbl_desc.description AS table_comment,
    ${COLUMN_DEFAULT} AS column_default,
    (relkind = 'p' OR relhassubclass) AS has_children, atttypid AS type_oid
FROM pg_class
JOIN pg_namespace ON relnamespace = pg_namespace.oid
JOIN pg_attribute ON pg_class.oid=pg_attribute.attrelid
JOIN pg_type ON atttypid=pg_type.oid
JOIN pg_namespace type_ns ON pg_type.typnamespace = type_ns.oid
LEFT JOIN pg_description col_desc ON col_desc.objoid=pg_class.oid AND col_desc.objsubid=pg_attribute.attnum
LEFT JOIN pg_description tbl_desc ON tbl_desc.objoid=pg_class.oid AND tbl_desc.objsubid=0
WHERE attnum > 0 AND relkind IN ('r', 'v', 'm', 'f', 'p') ${CONDITION}${LATE_BINDING_VIEWS}
UNION ALL
SELECT pg_namespace.oid AS namespace_id, relname, NULL relpages, NULL attname, NULL type_name,
    NULL type_modifier, NULL ndim, NULL attnum, NULL AS notnull,
    pg_constraint.oid AS constraint_id, contype AS constraint_type,
    conkey AS constraint_key, NULL AS type_schema,
    NULL AS column_comment, NULL AS table_comment, NULL AS column_default, NULL AS has_children,
    NULL AS type_oid
FROM pg_class
JOIN pg_namespace ON relnamespace = pg_namespace.oid
JOIN pg_constraint ON (pg_class.oid=pg_constraint.conrelid)
WHERE relkind IN ('r', 'v', 'm', 'f', 'p') AND contype IN ('p', 'u') ${CONDITION}
ORDER BY namespace_id, relname, attnum, constraint_id;
)";
	string condition;
	if (schemas.size() > 0) {
		condition += "AND pg_namespace.nspname IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	if (!table.empty()) {
		condition += "AND relname=" + PostgresUtils::WriteLiteral(table);
	}
	base_query = StringUtil::Replace(base_query, "${COLUMN_DEFAULT}", GetColumnDefaultExpression(version));
	base_query = StringUtil::Replace(
	    base_query, "${LATE_BINDING_VIEWS}",
	    version.type_v == PostgresInstanceType::REDSHIFT ? GetRedshiftLateBindingViewQuery() : string());
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

string PostgresTableSet::GetInitializeQueryInformationSchema(const string &schema, const string &table) {
	vector<string> vec;
	vec.push_back(schema);
	return GetInitializeQueryInformationSchema(vec, table);
}

string PostgresTableSet::GetInitializeQueryInformationSchema(const vector<string> &schemas, const string &table) {
	string base_query = R"(
SELECT table_schema AS namespace_id, table_name AS relname, 0 AS relpages, column_name AS attname,
    data_type AS type_name, -1 AS type_modifier, 0 AS ndim, ordinal_position AS attnum,
    CASE WHEN is_nullable = 'NO' THEN 't' ELSE 'f' END AS notnull,
    NULL AS constraint_id, NULL AS constraint_type, NULL AS constraint_key,
    NULL AS type_schema, NULL AS column_comment, NULL AS table_comment,
    CASE WHEN column_default IS NOT NULL THEN 'd' END AS column_default, NULL AS has_children,
    NULL AS type_oid
FROM information_schema.columns
WHERE table_schema NOT IN ('information_schema', 'pg_catalog', 'pg_toast') ${CONDITION}
ORDER BY table_schema, table_name, ordinal_position;
)";
	string condition;
	if (schemas.size() > 0) {
		condition += "AND table_schema IN (" + PostgresUtils::WriteLiteralsCommaSeparated(schemas) + ")";
	}
	if (!table.empty()) {
		condition += " AND table_name=" + PostgresUtils::WriteLiteral(table);
	}
	return StringUtil::Replace(base_query, "${CONDITION}", condition);
}

//! Whether the rows of the table can be stored in other tables: a partitioned table, or a table that has (or had)
//! inheritance children. Read from the first row of the table (a column of it)
static bool ReadHasChildren(PostgresResult &result, idx_t row) {
	if (result.IsNull(row, 16)) {
		// not known (information_schema): the row id of the table has the table OID then, that is correct for both
		return true;
	}
	return result.GetBool(row, 16);
}

void PostgresTableSet::AddColumn(optional_ptr<ClientContext> context, optional_ptr<PostgresSchemaEntry> schema,
                                 const PostgresTypeConfig &type_config, PostgresResult &result, idx_t row,
                                 PostgresTableInfo &table_info) {
	PostgresTypeData type_info;
	idx_t column_index = 3;
	auto column_name = result.GetString(row, column_index);
	type_info.type_name = PostgresUtils::DataTypeToTypeName(result.GetString(row, column_index + 1));
	type_info.type_modifier = result.GetInt64(row, column_index + 2);
	type_info.array_dimensions = result.GetInt64(row, column_index + 3);
	bool is_not_null = result.GetBool(row, column_index + 5);
	string column_comment = result.IsNull(row, 13) ? "" : result.GetString(row, 13);
	idx_t type_schema_index = column_index + 9;
	if (!result.IsNull(row, type_schema_index)) {
		type_info.type_schema = result.GetString(row, type_schema_index);
	}
	if (schema) {
		type_info.instance_type = schema->catalog.Cast<PostgresCatalog>().GetPostgresVersion().type_v;
	}
	string default_value;

	PostgresType postgres_type;
	auto column_type = PostgresUtils::TypeToLogicalType(context, schema, type_config, type_info, postgres_type);
	table_info.postgres_types.push_back(std::move(postgres_type));
	table_info.postgres_names.push_back(column_name);
	string type_name =
	    type_info.type_schema.empty() ? string() : PostgresUtils::WriteIdentifier(type_info.type_schema) + ".";
	table_info.postgres_type_names.push_back(type_name + PostgresUtils::WriteIdentifier(type_info.type_name));
	PostgresColumnType postgres_column_type;
	if (!result.IsNull(row, 17)) {
		postgres_column_type.oid = NumericCast<idx_t>(result.GetInt64(row, 17));
	}
	postgres_column_type.type_modifier = type_info.type_modifier;
	table_info.postgres_column_types.push_back(postgres_column_type);
	auto column_default = PostgresColumnDefault::NONE;
	if (!result.IsNull(row, 15)) {
		column_default =
		    result.GetString(row, 15) == "g" ? PostgresColumnDefault::GENERATED : PostgresColumnDefault::DEFAULT_VALUE;
	}
	table_info.column_defaults.push_back(column_default);
	ColumnDefinition column(Identifier(std::move(column_name)), std::move(column_type));
	if (!column_comment.empty()) {
		column.SetComment(Value(column_comment));
	}
	if (!default_value.empty()) {
		auto expressions = Parser::GetBuiltinParser().ParseExpressionList(default_value);
		if (expressions.empty()) {
			throw InternalException("Expression list is empty");
		}
		column.SetDefaultValue(std::move(expressions[0]));
	}
	auto &create_info = *table_info.create_info;
	if (!result.IsNull(row, 7)) {
		auto attnum = result.GetInt64(row, 7);
		table_info.attnum_to_logical[attnum] = create_info.columns.LogicalColumnCount();
	}
	if (is_not_null) {
		create_info.constraints.push_back(
		    make_uniq<NotNullConstraint>(LogicalIndex(create_info.columns.PhysicalColumnCount())));
	}
	create_info.columns.AddColumn(std::move(column));
}

void PostgresTableSet::AddConstraint(PostgresResult &result, idx_t row, PostgresTableInfo &table_info) {
	idx_t column_index = 9;
	auto constraint_type = result.GetString(row, column_index + 1);
	auto constraint_key = result.GetString(row, column_index + 2);
	if (constraint_key.empty() || constraint_key.front() != '{' || constraint_key.back() != '}') {
		// invalid constraint key
		D_ASSERT(0);
		return;
	}

	auto &create_info = *table_info.create_info;
	auto splits = StringUtil::Split(constraint_key.substr(1, constraint_key.size() - 2), ",");
	vector<Identifier> columns;
	for (auto &split : splits) {
		auto attnum = std::stoll(split);
		auto entry = table_info.attnum_to_logical.find(attnum);
		if (entry == table_info.attnum_to_logical.end()) {
			return;
		}
		columns.push_back(create_info.columns.GetColumn(LogicalIndex(entry->second)).Name());
	}

	create_info.constraints.push_back(make_uniq<UniqueConstraint>(std::move(columns), constraint_type == "p"));
}

void PostgresTableSet::AddColumnOrConstraint(optional_ptr<ClientContext> context,
                                             optional_ptr<PostgresSchemaEntry> schema,
                                             const PostgresTypeConfig &type_config, PostgresResult &result, idx_t row,
                                             PostgresTableInfo &table_info) {
	if (result.IsNull(row, 3)) {
		// constraint
		AddConstraint(result, row, table_info);
	} else {
		AddColumn(context, schema, type_config, result, row, table_info);
	}
}

void PostgresTableSet::CreateEntries(ClientContext &context, PostgresTransaction &transaction, PostgresResult &result,
                                     idx_t start, idx_t end) {
	vector<unique_ptr<PostgresTableInfo>> tables;
	unique_ptr<PostgresTableInfo> info;

	auto type_config = PostgresTypeConfig::FromContext(context);
	for (idx_t row = start; row < end; row++) {
		auto table_name = result.GetString(row, 1);
		if (!info || info->GetTableName() != table_name) {
			if (info) {
				tables.push_back(std::move(info));
			}
			info = make_uniq<PostgresTableInfo>(schema, table_name);
			info->approx_num_pages = result.IsNull(row, 2) ? 0 : result.GetInt64(row, 2);
			info->has_children = ReadHasChildren(result, row);
			// Read table-level comment from column 14
			if (!result.IsNull(row, 14)) {
				info->create_info->comment = Value(result.GetString(row, 14));
			}
		}
		AddColumnOrConstraint(&context, &schema, type_config, result, row, *info);
	}
	if (info) {
		tables.push_back(std::move(info));
	}
	for (auto &tbl_info : tables) {
		auto table_entry = make_shared_ptr<PostgresTableEntry>(catalog, schema, *tbl_info);
		CreateEntry(transaction, std::move(table_entry));
	}
}

void PostgresTableSet::InvalidateCompositeHolders() {
	// the columns of the schema load can name a type that the table statement has renamed
	reload = true;
	InvalidateEntries([](CatalogEntry &entry) {
		for (auto &column : entry.Cast<TableCatalogEntry>().GetColumns().Logical()) {
			if (TypeVisitor::Contains(column.Type(), LogicalTypeId::STRUCT)) {
				return true;
			}
		}
		return false;
	});
}

//! The oids of the types that the type part of a marker names, as a list for SQL
static string GetColumnTypeOids(const string &marker) {
	string result;
	for (auto &type_rows : StringUtil::Split(marker, ';')) {
		auto oid = type_rows.substr(0, type_rows.find('.'));
		if (oid.empty() || !std::all_of(oid.begin(), oid.end(), StringUtil::CharacterIsDigit)) {
			throw InternalException("Unexpected type in the revision marker of a table: %s", type_rows);
		}
		result += (result.empty() ? "" : ", ") + oid;
	}
	return result;
}

//! Whether this part of a marker stands for a type of a schema that is not attached
static bool IsOutsideColumnType(const string &rows) {
	return rows.substr(rows.find('.') + 1) == PostgresTypeSet::OUTSIDE_TYPE_ROWS;
}

bool PostgresTableSet::ComparesColumnTypes(ClientContext &context) const {
	auto &postgres_catalog = catalog.Cast<PostgresCatalog>();
	auto version = postgres_catalog.GetPostgresVersion();
	if (PostgresTypeSet::ChecksColumnTypes(context, version)) {
		postgres_catalog.SetFollowsColumnTypes();
		return true;
	}
	// A session with the information schema reads no types. Its check must not load the tables of a session that
	// does again, so it compares the same markers once such a session has checked tables of the attachment
	return postgres_catalog.FollowsColumnTypes() &&
	       PostgresTypeSet::ChecksColumnTypes(context, version, /*reads_types=*/false);
}

void PostgresTableSet::SetColumnTypeMarker(const string &table_name, const PostgresStalenessCheck &check,
                                           unordered_map<string, string> &type_rows) {
	lock_guard<mutex> l(column_type_lock);
	column_type_markers.erase(table_name);
	tables_without_column_types.erase(table_name);
	tables_with_unverified_types.erase(table_name);
	auto signature = check.signatures.find(table_name);
	if (signature == check.signatures.end()) {
		return;
	}
	auto position = signature->second.rfind(COLUMN_TYPE_MARKER_SEPARATOR);
	auto detail = check.details.find(table_name);
	if (position == string::npos) {
		// only a check that has searched for such types knows that the table has none
		if (detail != check.details.end()) {
			tables_without_column_types.insert(table_name);
		}
		return;
	}
	auto marker = signature->second.substr(position + 1);
	// the row of a type itself is no part of the marker: a table is not read again for a type with a new name
	auto names = StringUtil::Split(detail == check.details.end() ? string() : detail->second, ';');
	idx_t type_index = 0;
	for (auto &rows : StringUtil::Split(marker, ';')) {
		auto oid = rows.substr(0, rows.find('.'));
		if (IsOutsideColumnType(rows)) {
			type_rows[oid] = PostgresTypeSet::OUTSIDE_TYPE_ROWS;
		} else {
			type_rows[oid] = type_index < names.size() ? rows + " " + names[type_index] : rows;
		}
		type_index++;
	}
	column_type_markers[table_name] = std::move(marker);
}

unique_lock<std::recursive_mutex> PostgresTableSet::VerifyColumnTypes(ClientContext &context,
                                                                      PostgresTransaction &transaction,
                                                                      unordered_map<string, string> &type_rows,
                                                                      bool &verified) {
	auto &postgres_catalog = catalog.Cast<PostgresCatalog>();
	unique_lock<std::recursive_mutex> types_guard(postgres_catalog.GetTypesLock(), std::defer_lock);
	verified = true;
	// not in a session that reads such columns as VARCHAR (the information schema)
	if (!type_rows.empty() && PostgresTypeSet::ChecksColumnTypes(context, postgres_catalog.GetPostgresVersion())) {
		types_guard.lock();
		verified = postgres_catalog.VerifyTypes(context, transaction, type_rows);
	}
	return types_guard;
}

bool PostgresTableSet::ColumnTypesStayVerified(ClientContext &context, unordered_map<string, string> &type_rows,
                                               bool verified) {
	auto &postgres_catalog = catalog.Cast<PostgresCatalog>();
	if (verified && !type_rows.empty() &&
	    PostgresTypeSet::ChecksColumnTypes(context, postgres_catalog.GetPostgresVersion())) {
		verified = postgres_catalog.TypeRowsAreCurrent(type_rows);
	}
	type_rows.clear();
	return verified;
}

void PostgresTableSet::SetColumnTypesUnverified(PostgresStalenessCheck &check) {
	lock_guard<mutex> l(column_type_lock);
	for (auto &signature : check.signatures) {
		// no check returns a marker that ends with the separator
		if (signature.second.find(COLUMN_TYPE_MARKER_SEPARATOR) != string::npos) {
			signature.second += COLUMN_TYPE_MARKER_SEPARATOR;
			tables_with_unverified_types.insert(signature.first);
		}
	}
	check.snapshot.clear();
}

void PostgresTableSet::VerifyLoadedEntries(PostgresStalenessCheck &check) {
	if (column_types_unverified) {
		column_types_unverified = false;
		SetColumnTypesUnverified(check);
	}
}

void PostgresTableSet::VerifyCheckedEntry(const string &table_name, const PostgresStalenessCheck &check) {
	auto signature = check.signatures.find(table_name);
	if (signature == check.signatures.end() || check.details.find(table_name) == check.details.end()) {
		return;
	}
	// a search that has found no such types: the next check of the table does not search
	lock_guard<mutex> l(column_type_lock);
	if (signature->second.find(COLUMN_TYPE_MARKER_SEPARATOR) == string::npos &&
	    column_type_markers.find(table_name) == column_type_markers.end()) {
		tables_without_column_types.insert(table_name);
	}
}

void PostgresTableSet::LoadEntries(ClientContext &context, PostgresTransaction &transaction) {
	if (reload.exchange(false)) {
		table_result.reset();
	}
	if (table_result) {
		bool verified;
		auto types_guard = VerifyColumnTypes(context, transaction, column_type_rows, verified);
		CreateEntries(context, transaction, table_result->GetResult(), table_result->start, table_result->end);
		column_types_unverified = !ColumnTypesStayVerified(context, column_type_rows, verified);
		table_result.reset();
	} else {
		auto query = PostgresUtils::UseInformationSchemaIntrospection(context)
		                 ? GetInitializeQueryInformationSchema(schema.name.GetIdentifierName())
		                 : GetInitializeQuery(catalog.Cast<PostgresCatalog>().GetPostgresVersion(),
		                                      schema.name.GetIdentifierName());

		auto result = RunLoadQuery(context, transaction, query);
		auto rows = result->Count();

		bool verified;
		auto types_guard = VerifyColumnTypes(context, transaction, column_type_rows, verified);
		CreateEntries(context, transaction, *result, 0, rows);
		column_types_unverified = !ColumnTypesStayVerified(context, column_type_rows, verified);
	}
}

unique_ptr<PostgresResult> PostgresTableSet::RunLoadQuery(ClientContext &context, PostgresTransaction &transaction,
                                                          const string &query) {
	if (StalenessMode(context) == PostgresStalenessMode::NONE) {
		return transaction.Query(context, query);
	}
	// on the connection that reads the markers of the tables
	auto results = transaction.ExecuteCatalogQueries(context, query);
	if (results.size() != 1) {
		throw InternalException("PostgresTableSet: expected one result for the query that loads tables");
	}
	return std::move(results[0]);
}

PostgresStalenessMode PostgresTableSet::StalenessMode(ClientContext &context) const {
	if (!PostgresUtils::StalenessQueryEnabled(context)) {
		return PostgresStalenessMode::NONE;
	}
	// the rows of a custom query do not have to be tables
	return PostgresUtils::GetCustomStalenessQuery(context).empty() ? PostgresStalenessMode::PER_ENTRY
	                                                               : PostgresStalenessMode::WHOLE_SET;
}

string PostgresTableSet::GetStalenessQuery(ClientContext &context, const string &table_name) const {
	auto custom_query = PostgresUtils::GetCustomStalenessQuery(context);
	if (!custom_query.empty()) {
		if (custom_query.find("${SCHEMA}") == string::npos) {
			throw InvalidInputException("pg_staleness_query must contain a ${SCHEMA} placeholder");
		}
		return StringUtil::Replace(custom_query, "${SCHEMA}",
		                           PostgresUtils::WriteLiteral(schema.name.GetIdentifierName()));
	}
	// The revision marker of a table is made of the xmin of the catalog rows that the table entry is loaded from.
	// pg_class alone is not enough: e.g. DROP COLUMN and RENAME COLUMN only update pg_attribute
	string base_query = R"(
SELECT pg_class.oid, relname, pg_class.xmin::text
    || ':' || COALESCE((SELECT string_agg(attnum::text || '.' || pg_attribute.xmin::text, ',' ORDER BY attnum)
        FROM pg_attribute WHERE attrelid = pg_class.oid AND attnum > 0), '')
    || ':' || COALESCE((SELECT string_agg(pg_constraint.oid::text || '.' || pg_constraint.xmin::text, ','
        ORDER BY pg_constraint.oid) FROM pg_constraint WHERE conrelid = pg_class.oid AND contype IN ('p', 'u')), '')
    || ':' || COALESCE((SELECT string_agg(objsubid::text || '.' || pg_description.xmin::text, ',' ORDER BY objsubid)
        FROM pg_description WHERE objoid = pg_class.oid AND classoid = 'pg_class'::regclass), '')${TYPE_MARKER}${TYPE_NAMES}
FROM pg_class
JOIN pg_namespace ON relnamespace = pg_namespace.oid${TYPE_MARKER_JOIN}
WHERE relkind IN ('r', 'v', 'm', 'f', 'p') AND pg_namespace.nspname = ${SCHEMA}${CONDITION}
ORDER BY pg_class.oid;
)";
	// The enum and composite types of the columns are not rows of the table: their rows follow the marker, for the
	// types of the columns and the types below them (elements of arrays, fields). A domain is read as VARCHAR
	string type_query = R"(
WITH RECURSIVE used(relid, typid) AS (
    SELECT attrelid, atttypid
    FROM pg_class
    JOIN pg_namespace ON relnamespace = pg_namespace.oid
    JOIN pg_attribute ON attrelid = pg_class.oid AND attnum > 0 AND NOT attisdropped
    JOIN pg_type ON pg_type.oid = atttypid AND (pg_type.typtype <> 'b' OR pg_type.typelem <> 0)
    WHERE relkind IN ('r', 'v', 'm', 'f', 'p') AND pg_namespace.nspname = ${SCHEMA}${CONDITION}
    UNION
    SELECT used.relid, dep.typid
    FROM used JOIN pg_type ON pg_type.oid = used.typid, LATERAL (
        SELECT pg_type.typelem AS typid WHERE pg_type.typelem <> 0
        UNION ALL
        SELECT atttypid FROM pg_attribute
        WHERE pg_type.typrelid <> 0 AND attrelid = pg_type.typrelid AND attnum > 0 AND NOT attisdropped) dep
), type_markers AS (
    SELECT used.relid, ${TYPE_ROWS} AS marker,
        string_agg(${TYPE_NAME_ROWS}, ';' ORDER BY pg_type.oid) AS names
    FROM used
    JOIN pg_type ON pg_type.oid = used.typid
    JOIN pg_namespace ON pg_namespace.oid = pg_type.typnamespace
    WHERE pg_type.typtype IN ('c', 'e')
    GROUP BY used.relid
))";
	bool search_types = ComparesColumnTypes(context);
	string type_oids;
	if (search_types && !table_name.empty()) {
		// The check of a cached table does not search: a table without such types gets them with a change of its
		// own rows, and the types below a column change with the rows of the types that the stored marker names
		lock_guard<mutex> l(column_type_lock);
		auto known = column_type_markers.find(table_name);
		if (known != column_type_markers.end()) {
			type_oids = GetColumnTypeOids(known->second);
			search_types = false;
		} else if (tables_without_column_types.find(table_name) != tables_without_column_types.end()) {
			search_types = false;
		}
	}
	string separator = string("'") + COLUMN_TYPE_MARKER_SEPARATOR + "'";
	if (search_types) {
		base_query = type_query + base_query;
		base_query = StringUtil::Replace(base_query, "${TYPE_MARKER}",
		                                 "\n    || COALESCE(" + separator + " || type_markers.marker, '')");
		base_query = StringUtil::Replace(base_query, "${TYPE_MARKER_JOIN}",
		                                 "\nLEFT JOIN type_markers ON type_markers.relid = pg_class.oid");
	} else if (!type_oids.empty()) {
		base_query = StringUtil::Replace(base_query, "${TYPE_MARKER}",
		                                 "\n    || COALESCE(" + separator +
		                                     " || (SELECT ${TYPE_ROWS} FROM pg_type${TYPE_SCHEMA_JOIN}"
		                                     " WHERE pg_type.oid IN (" +
		                                     type_oids + ") AND pg_type.typtype IN ('c', 'e')), '')");
		base_query = StringUtil::Replace(base_query, "${TYPE_MARKER_JOIN}", string());
	} else {
		base_query = StringUtil::Replace(base_query, "${TYPE_MARKER}", string());
		base_query = StringUtil::Replace(base_query, "${TYPE_MARKER_JOIN}", string());
	}
	// The revisions of the types, in the order of their oids. A type of a schema that is not attached is read as
	// VARCHAR: the marker says no more than that, and a table follows a type that enters or leaves these schemas
	string type_rows = PostgresTypeSet::GetTypeRows();
	auto type_schemas = catalog.Cast<PostgresCatalog>().GetTypeSchemas(context);
	string type_schema_join;
	if (!type_schemas.empty()) {
		// chr(36) for a dollar sign: a name must not be read as a placeholder of this query
		auto schema_names = PostgresUtils::WriteLiteralsCommaSeparated(type_schemas);
		type_schema_join = " JOIN pg_namespace ON pg_namespace.oid = pg_type.typnamespace";
		type_rows = "CASE WHEN pg_namespace.nspname IN (" +
		            StringUtil::Replace(schema_names, "$", "' || chr(36) || '") + ") THEN " + type_rows +
		            " ELSE pg_type.oid::text || '." + PostgresTypeSet::OUTSIDE_TYPE_ROWS + "' END";
	}
	base_query =
	    StringUtil::Replace(base_query, "${TYPE_ROWS}", "string_agg(" + type_rows + ", ';' ORDER BY pg_type.oid)");
	base_query = StringUtil::Replace(base_query, "${TYPE_NAME_ROWS}", PostgresTypeSet::GetTypeNameRows());
	base_query = StringUtil::Replace(base_query, "${TYPE_SCHEMA_JOIN}", type_schema_join);
	// what gives the types their names is no part of the marker: a table is not loaded again for a renamed type
	base_query = StringUtil::Replace(base_query, "${TYPE_NAMES}",
	                                 search_types ? ",\n    COALESCE(type_markers.names, '')" : string());
	string condition;
	if (!table_name.empty()) {
		condition = " AND relname = " + PostgresUtils::WriteLiteral(table_name);
	}
	base_query = StringUtil::Replace(base_query, "${CONDITION}", condition);
	return StringUtil::Replace(base_query, "${SCHEMA}", PostgresUtils::WriteLiteral(schema.name.GetIdentifierName()));
}

string PostgresTableSet::GetSnapshotQuery(ClientContext &context, PostgresVersion version) {
	if (!PostgresUtils::StalenessQueryEnabled(context) || !PostgresUtils::GetCustomStalenessQuery(context).empty()) {
		// a custom query can return something that changes without a transaction
		return string();
	}
	if (version.type_v != PostgresInstanceType::POSTGRES && version.type_v != PostgresInstanceType::AURORA) {
		return string();
	}
	if (version >= PostgresVersion(13, 0)) {
		return "SELECT pg_current_snapshot();\n";
	}
	return "SELECT txid_current_snapshot();\n";
}

string PostgresTableSet::GetSnapshotQuery(ClientContext &context) const {
	{
		// a table with unverified types must not be accepted because the snapshot is still the same
		lock_guard<mutex> l(column_type_lock);
		if (!tables_with_unverified_types.empty()) {
			return string();
		}
	}
	return GetSnapshotQuery(context, catalog.Cast<PostgresCatalog>().GetPostgresVersion());
}

void PostgresTableSet::VerifyPreloadedEntries(const PostgresStalenessCheck &check) {
	// The tables were read together with the schemas, before the markers. They can only be used when nothing was
	// committed in Postgres in between, or when that is not known (no snapshot - custom staleness query)
	if (table_result && table_result->snapshot != check.snapshot) {
		table_result.reset();
	}
	// the types of the columns are compared with the cached types when the tables are loaded
	column_type_rows.clear();
	for (auto &signature : check.signatures) {
		SetColumnTypeMarker(signature.first, check, column_type_rows);
	}
	// all tables are loaded: what is kept for a table that is gone retires
	lock_guard<mutex> l(column_type_lock);
	for (auto kept = column_type_markers.begin(); kept != column_type_markers.end();) {
		kept = check.signatures.count(kept->first) ? std::next(kept) : column_type_markers.erase(kept);
	}
	for (auto kept = tables_without_column_types.begin(); kept != tables_without_column_types.end();) {
		kept = check.signatures.count(*kept) ? std::next(kept) : tables_without_column_types.erase(kept);
	}
	for (auto kept = tables_with_unverified_types.begin(); kept != tables_with_unverified_types.end();) {
		kept = check.signatures.count(*kept) ? std::next(kept) : tables_with_unverified_types.erase(kept);
	}
}

unique_ptr<PostgresTableInfo> PostgresTableSet::GetTableInfo(ClientContext &context, PostgresSchemaEntry &schema,
                                                             const string &table_name, PostgresResult &result) {
	auto rows = result.Count();
	if (rows == 0) {
		return nullptr;
	}
	auto table_info = make_uniq<PostgresTableInfo>(schema, table_name);
	auto type_config = PostgresTypeConfig::FromContext(context);
	for (idx_t row = 0; row < rows; row++) {
		AddColumnOrConstraint(&context, &schema, type_config, result, row, *table_info);
	}
	table_info->approx_num_pages = result.IsNull(0, 2) ? 0 : result.GetInt64(0, 2);
	table_info->has_children = ReadHasChildren(result, 0);
	// Read table-level comment from 14
	if (!result.IsNull(0, 14)) {
		table_info->create_info->comment = Value(result.GetString(0, 14));
	}
	return table_info;
}

static string GetTableInfoQuery(ClientContext &context, PostgresSchemaEntry &schema, const string &table_name) {
	return PostgresUtils::UseInformationSchemaIntrospection(context)
	           ? PostgresTableSet::GetInitializeQueryInformationSchema(schema.name.GetIdentifierName(), table_name)
	           : PostgresTableSet::GetInitializeQuery(schema.catalog.Cast<PostgresCatalog>().GetPostgresVersion(),
	                                                  schema.name.GetIdentifierName(), table_name);
}

unique_ptr<PostgresTableInfo> PostgresTableSet::GetTableInfo(ClientContext &context, PostgresTransaction &transaction,
                                                             PostgresSchemaEntry &schema, const string &table_name) {
	auto result = transaction.Query(context, GetTableInfoQuery(context, schema, table_name));
	return GetTableInfo(context, schema, table_name, *result);
}

unique_ptr<PostgresTableInfo> PostgresTableSet::GetTableInfo(ClientContext &context, PostgresConnection &connection,
                                                             const string &schema_name, const string &table_name) {
	auto query = PostgresUtils::UseInformationSchemaIntrospection(context)
	                 ? GetInitializeQueryInformationSchema(schema_name, table_name)
	                 : GetInitializeQuery(connection.GetPostgresVersion(context), schema_name, table_name);
	auto result = connection.Query(context, query);
	auto rows = result->Count();
	if (rows == 0) {
		throw InvalidInputException("Table %s does not contain any columns.", table_name);
	}
	auto table_info = make_uniq<PostgresTableInfo>(schema_name, table_name);
	auto type_config = PostgresTypeConfig::FromContext(context);
	for (idx_t row = 0; row < rows; row++) {
		AddColumnOrConstraint(nullptr, nullptr, type_config, *result, row, *table_info);
	}
	table_info->approx_num_pages = result->IsNull(0, 2) ? 0 : result->GetInt64(0, 2);
	table_info->has_children = ReadHasChildren(*result, 0);
	// Read table-level comment
	if (!result->IsNull(0, 14)) {
		table_info->create_info->comment = Value(result->GetString(0, 14));
	}
	return table_info;
}

optional_ptr<CatalogEntry> PostgresTableSet::ReloadEntry(ClientContext &context, PostgresTransaction &transaction,
                                                         const string &table_name) {
	auto mode = StalenessMode(context);
	auto query = GetTableInfoQuery(context, schema, table_name);
	unique_ptr<PostgresTableInfo> table_info;
	PostgresStalenessCheck check;
	if (mode == PostgresStalenessMode::PER_ENTRY) {
		// the marker of the table is read right before the table, in the same round trip
		unordered_map<string, string> type_rows;
		{
			// the check searches for the types of the columns, the table can have got others
			lock_guard<mutex> l(column_type_lock);
			column_type_markers.erase(table_name);
			tables_without_column_types.erase(table_name);
		}
		unique_ptr<PostgresResult> result;
		check =
		    RunStalenessCheck(context, transaction, table_name, /*use_transaction_connection=*/true, query, &result);
		SetColumnTypeMarker(table_name, check, type_rows);
		bool verified;
		auto types_guard = VerifyColumnTypes(context, transaction, type_rows, verified);
		table_info = GetTableInfo(context, schema, table_name, *result);
		if (!ColumnTypesStayVerified(context, type_rows, verified)) {
			SetColumnTypesUnverified(check);
			ResetSnapshot();
		}
	} else {
		auto result = RunLoadQuery(context, transaction, query);
		table_info = GetTableInfo(context, schema, table_name, *result);
	}
	EraseEntry(table_name);
	if (!table_info) {
		if (check.signatures.find(table_name) != check.signatures.end()) {
			// The table exists and cannot be loaded (it has no columns). Its marker is kept, so that the check of
			// all the tables does not try to load it again until it changes
			SetEntryLoaded(context, table_name, check);
		}
		return nullptr;
	}
	auto table_entry = make_shared_ptr<PostgresTableEntry>(catalog, schema, *table_info);
	auto result = CreateEntry(transaction, std::move(table_entry));
	SetEntryLoaded(context, table_name, check);
	if (mode == PostgresStalenessMode::WHOLE_SET) {
		// the table was created by this transaction, or by someone else: the marker of the set has changed
		SetEntryModified(context, transaction, table_name, /*dropped=*/false);
	}
	return result;
}

// FIXME - this is almost entirely copied from TableCatalogEntry::ColumnsToSQL - should be unified
string PostgresColumnsToSQL(const ColumnList &columns, const vector<unique_ptr<Constraint>> &constraints) {
	std::stringstream ss;

	ss << "(";

	// find all columns that have NOT NULL specified, but are NOT primary key
	// columns
	logical_index_set_t not_null_columns;
	logical_index_set_t unique_columns;
	logical_index_set_t pk_columns;
	unordered_set<string> multi_key_pks;
	vector<string> extra_constraints;
	for (auto &constraint : constraints) {
		if (constraint->type == ConstraintType::NOT_NULL) {
			auto &not_null = constraint->Cast<NotNullConstraint>();
			not_null_columns.insert(not_null.index);
		} else if (constraint->type == ConstraintType::UNIQUE) {
			auto &pk = constraint->Cast<UniqueConstraint>();
			vector<Identifier> constraint_columns = pk.columns;
			if (pk.index.index != DConstants::INVALID_INDEX) {
				// no columns specified: single column constraint
				if (pk.is_primary_key) {
					pk_columns.insert(pk.index);
				} else {
					unique_columns.insert(pk.index);
				}
			} else {
				// multi-column constraint, this constraint needs to go at the end after
				// all columns
				if (pk.is_primary_key) {
					// multi key pk column: insert set of columns into multi_key_pks
					for (auto &col : pk.columns) {
						multi_key_pks.insert(col.GetIdentifierName());
					}
				}
				string base = pk.is_primary_key ? "PRIMARY KEY(" : "UNIQUE(";
				for (idx_t i = 0; i < pk.columns.size(); i++) {
					if (i > 0) {
						base += ", ";
					}
					base += PostgresUtils::WriteIdentifier(pk.columns[i].GetIdentifierName());
				}
				extra_constraints.push_back(base + ")");
			}
		} else if (constraint->type == ConstraintType::FOREIGN_KEY) {
			auto &fk = constraint->Cast<ForeignKeyConstraint>();
			if (fk.info.type == ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE ||
			    fk.info.type == ForeignKeyType::FK_TYPE_SELF_REFERENCE_TABLE) {
				extra_constraints.push_back(constraint->ToString());
			}
		} else {
			extra_constraints.push_back(constraint->ToString());
		}
	}

	for (auto &column : columns.Logical()) {
		if (column.Oid() > 0) {
			ss << ", ";
		}
		ss << PostgresUtils::WriteIdentifier(column.Name().GetIdentifierName()) << " ";
		ss << PostgresUtils::TypeToString(column.Type());
		bool not_null = not_null_columns.find(column.Logical()) != not_null_columns.end();
		bool is_single_key_pk = pk_columns.find(column.Logical()) != pk_columns.end();
		bool is_multi_key_pk = multi_key_pks.find(column.Name().GetIdentifierName()) != multi_key_pks.end();
		bool is_unique = unique_columns.find(column.Logical()) != unique_columns.end();
		if (not_null && !is_single_key_pk && !is_multi_key_pk) {
			// NOT NULL but not a primary key column
			ss << " NOT NULL";
		}
		if (is_single_key_pk) {
			// single column pk: insert constraint here
			ss << " PRIMARY KEY";
		}
		if (is_unique) {
			// single column unique: insert constraint here
			ss << " UNIQUE";
		}
		if (column.Generated()) {
			ss << " GENERATED ALWAYS AS(" << column.GeneratedExpression().ToString() << ")";
		} else if (column.HasDefaultValue()) {
			ss << " DEFAULT(" << column.DefaultValue().ToString() << ")";
		}
	}
	// print any extra constraints that still need to be printed
	for (auto &extra_constraint : extra_constraints) {
		ss << ", ";
		ss << extra_constraint;
	}

	ss << ")";
	return ss.str();
}

string GetPostgresCreateTable(CreateTableInfo &info) {
	for (idx_t i = 0; i < info.columns.LogicalColumnCount(); i++) {
		auto &col = info.columns.GetColumnMutable(LogicalIndex(i));
		col.SetType(PostgresUtils::ToPostgresType(col.GetType()));
	}

	std::stringstream ss;
	ss << "CREATE TABLE ";
	if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		ss << "IF NOT EXISTS ";
	}
	if (!info.GetQualifiedName().Schema().empty()) {
		ss << PostgresUtils::WriteIdentifier(info.GetQualifiedName().Schema().GetIdentifierName());
		ss << ".";
	}
	ss << PostgresUtils::WriteIdentifier(info.GetTableName().GetIdentifierName());
	ss << PostgresColumnsToSQL(info.columns, info.constraints);
	ss << ";";
	return ss.str();
}

optional_ptr<CatalogEntry> PostgresTableSet::CreateTable(ClientContext &context, PostgresTransaction &transaction,
                                                         BoundCreateTableInfo &info) {
	auto create_sql = GetPostgresCreateTable(info.Base());
	transaction.Query(context, create_sql);
	auto tbl_entry = make_shared_ptr<PostgresTableEntry>(catalog, schema, info.Base());
	auto result = CreateEntry(transaction, std::move(tbl_entry));
	SetEntryModified(context, transaction, result->name.GetIdentifierName(), /*dropped=*/false);
	return result;
}

string PostgresTableSet::GetAlterTablePrefix(const string &name, optional_ptr<CatalogEntry> entry) {
	string sql = "ALTER TABLE ";
	sql += PostgresUtils::WriteIdentifier(schema.name.GetIdentifierName()) + ".";
	sql += PostgresUtils::WriteIdentifier(entry ? entry->name.GetIdentifierName() : name);
	return sql;
}

string PostgresTableSet::GetAlterTableColumnName(const string &name, optional_ptr<CatalogEntry> entry) {
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		return name;
	}
	auto &table = entry->Cast<PostgresTableEntry>();
	Identifier column_name = Identifier(name);
	auto column_index = table.GetColumnIndex(column_name, true);
	if (!column_index.IsValid()) {
		return name;
	}
	return table.postgres_names[column_index.index];
}

string PostgresTableSet::GetAlterTablePrefix(ClientContext &context, PostgresTransaction &transaction,
                                             const string &name) {
	auto entry = GetEntry(context, transaction, name);
	return GetAlterTablePrefix(name, entry);
}

void PostgresTableSet::AlterTable(ClientContext &context, PostgresTransaction &transaction, RenameTableInfo &info) {
	string sql = GetAlterTablePrefix(context, transaction, info.GetQualifiedName().Name().GetIdentifierName());
	sql += " RENAME TO ";
	sql += PostgresUtils::WriteIdentifier(info.new_table_name.GetIdentifierName());
	transaction.Query(context, sql);
}

void PostgresTableSet::AlterTable(ClientContext &context, PostgresTransaction &transaction, RenameColumnInfo &info) {
	auto entry = GetEntry(context, transaction, info.GetQualifiedName().Name().GetIdentifierName());
	string sql = GetAlterTablePrefix(info.GetQualifiedName().Name().GetIdentifierName(), entry);
	sql += " RENAME COLUMN  ";
	string column_name = GetAlterTableColumnName(info.old_name.GetIdentifierName(), entry);
	sql += PostgresUtils::WriteIdentifier(column_name);
	sql += " TO ";
	sql += PostgresUtils::WriteIdentifier(info.new_name.GetIdentifierName());

	transaction.Query(context, sql);
}

void PostgresTableSet::AlterTable(ClientContext &context, PostgresTransaction &transaction, AddColumnInfo &info) {
	string sql = GetAlterTablePrefix(context, transaction, info.GetQualifiedName().Name().GetIdentifierName());
	sql += " ADD COLUMN  ";
	if (info.if_column_not_exists) {
		sql += "IF NOT EXISTS ";
	}
	sql += PostgresUtils::WriteIdentifier(info.new_column.Name().GetIdentifierName());
	sql += " ";
	sql += info.new_column.Type().ToString();

	if (info.new_column.HasDefaultValue()) {
		const ParsedExpression &default_expr = info.new_column.DefaultValue();
		if (default_expr.GetExpressionType() != ExpressionType::VALUE_CONSTANT) {
			throw BinderException("Unsupported ALTER TABLE DEFAULT expression type - "
			                      "only constant DEFAULT expressions are supported");
		}
		const ConstantExpression &default_const_expr = default_expr.Cast<ConstantExpression>();
		std::string sql_str = default_const_expr.GetLiteral().ToValue().ToSQLString();
		sql += " DEFAULT ";
		sql += sql_str;
	}

	transaction.Query(context, sql);
}

void PostgresTableSet::AlterTable(ClientContext &context, PostgresTransaction &transaction, RemoveColumnInfo &info) {
	auto entry = GetEntry(context, transaction, info.GetQualifiedName().Name().GetIdentifierName());
	string sql = GetAlterTablePrefix(info.GetQualifiedName().Name().GetIdentifierName(), entry);
	sql += " DROP COLUMN  ";
	if (info.if_column_exists) {
		sql += "IF EXISTS ";
	}
	string column_name = GetAlterTableColumnName(info.removed_column.GetIdentifierName(), entry);
	sql += PostgresUtils::WriteIdentifier(column_name);
	transaction.Query(context, sql);
}

void PostgresTableSet::AlterTable(ClientContext &context, PostgresTransaction &transaction, AlterTableInfo &alter) {
	switch (alter.alter_table_type) {
	case AlterTableType::RENAME_TABLE:
		AlterTable(context, transaction, alter.Cast<RenameTableInfo>());
		break;
	case AlterTableType::RENAME_COLUMN:
		AlterTable(context, transaction, alter.Cast<RenameColumnInfo>());
		break;
	case AlterTableType::ADD_COLUMN:
		AlterTable(context, transaction, alter.Cast<AddColumnInfo>());
		break;
	case AlterTableType::REMOVE_COLUMN:
		AlterTable(context, transaction, alter.Cast<RemoveColumnInfo>());
		break;
	default:
		throw BinderException("Unsupported ALTER TABLE type - Postgres tables only "
		                      "support RENAME TABLE, RENAME COLUMN, "
		                      "ADD COLUMN and DROP COLUMN");
	}
	ClearEntries();
}
} // namespace duckdb
